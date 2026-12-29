#include "gfx/backends/sdlgpu/sdlgpu_stream.h"

#include <algorithm>
#include <cstring>

namespace dq8::gfx {

namespace {

constexpr uint32_t kChunkBytes = 4u * 1024u * 1024u;

// What Direct3D 12 wants of texture data on older hardware. SDL makes an
// aligned temporary copy of anything else.
constexpr uint32_t kRowAlignment = 256u;
constexpr uint32_t kOffsetAlignment = 512u;

constexpr uint32_t alignUp(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

std::string sdlError(const char *what) {
    return std::string(what) + ": " + SDL_GetError();
}

} // namespace

// Opens and closes passes as the list needs them, and leaves out state that
// is already set: consecutive draws mostly differ in one thing.
class GsGpuStream::Encoder {
public:
    Encoder(GsGpuStream &stream, Portion &portion)
        : m_stream(stream), m_portion(portion), m_mostPasses(stream.m_device.queue().portion()) {}

    ~Encoder() { end(); }

    void end() {
        if (m_copy)
            SDL_EndGPUCopyPass(m_copy);
        if (m_render)
            SDL_EndGPURenderPass(m_render);
        m_copy = nullptr;
        m_render = nullptr;
    }

    bool copyPass() {
        if (m_copy)
            return true;
        if (!next())
            return false;
        m_copy = SDL_BeginGPUCopyPass(m_portion.commands);
        ++m_stream.m_stats.copyPasses;
        return m_copy != nullptr;
    }

    bool renderPass(SDL_GPUTexture *color, SDL_GPUTexture *depth, SDL_GPULoadOp colorLoad, SDL_FColor clear,
                    SDL_GPULoadOp depthLoad) {
        if (m_render && color == m_color && depth == m_depth && colorLoad != SDL_GPU_LOADOP_CLEAR &&
            depthLoad != SDL_GPU_LOADOP_CLEAR)
            return true;
        if (!next())
            return false;
        SDL_GPUColorTargetInfo colorInfo{};
        colorInfo.texture = color;
        colorInfo.load_op = colorLoad;
        colorInfo.store_op = SDL_GPU_STOREOP_STORE;
        colorInfo.clear_color = clear;
        SDL_GPUDepthStencilTargetInfo depthInfo{};
        depthInfo.texture = depth;
        depthInfo.load_op = depthLoad;
        depthInfo.store_op = SDL_GPU_STOREOP_STORE;
        depthInfo.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        depthInfo.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        m_render = SDL_BeginGPURenderPass(m_portion.commands, &colorInfo, 1u, depth ? &depthInfo : nullptr);
        ++m_stream.m_stats.renderPasses;
        m_color = color;
        m_depth = depth;
        m_depthUnused = true;
        // Bindings and dynamic state do not outlive a render pass; pushed
        // uniforms do.
        m_pipeline = nullptr;
        m_texture = nullptr;
        m_viewport = {};
        m_scissor = {};
        m_vertexBound = false;
        m_constantSet = false;
        return m_render != nullptr;
    }

    // `op` is where the draw is in the list.
    bool draw(const Draw &draw, size_t op, std::string &error) {
        if (!takes(draw)) {
            const Draw *user = m_stream.depthUser(op);
            end();
            if (!renderPass(draw.color, user ? user->depth : nullptr, SDL_GPU_LOADOP_LOAD, {},
                            user && user->clearDepth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD))
                return false;
            m_depthHeight = user ? user->depthHeight : 0u;
        }
        SDL_GPUGraphicsPipeline *pipeline = draw.pipeline;
        if (draw.depth) {
            m_depthUnused = false;
        } else if (m_depth) {
            GsPipelineKey key = draw.key;
            key.hasDepth = 1u;
            pipeline = m_stream.m_device.pipeline(key, error);
            if (!pipeline)
                return false;
        }
        bindPipeline(pipeline);
        setViewport({0, 0, int(draw.targetWidth), int(draw.targetHeight)});
        setScissor(draw.scissor);
        if (draw.usesBlendConstant && (!m_constantSet || m_constant != draw.blendConstant)) {
            SDL_SetGPUBlendConstants(m_render, {draw.blendConstant, draw.blendConstant, draw.blendConstant,
                                                draw.blendConstant});
            m_constant = draw.blendConstant;
            m_constantSet = true;
        }
        if (!m_vertexBound) {
            const SDL_GPUBufferBinding binding{m_stream.m_vertexBuffer, 0u};
            SDL_BindGPUVertexBuffers(m_render, 0u, &binding, 1u);
            m_vertexBound = true;
        }
        if (m_texture != draw.texture) {
            const SDL_GPUTextureSamplerBinding binding{draw.texture, m_stream.m_device.sampler()};
            SDL_BindGPUFragmentSamplers(m_render, 0u, &binding, 1u);
            m_texture = draw.texture;
        }
        if (m_vertexUniforms != int64_t(draw.vertexUniforms)) {
            const auto &uniforms = m_stream.m_vertexUniforms[draw.vertexUniforms];
            SDL_PushGPUVertexUniformData(m_portion.commands, 0u, &uniforms, sizeof(uniforms));
            m_vertexUniforms = draw.vertexUniforms;
        }
        if (m_fragmentUniforms != int64_t(draw.fragmentUniforms)) {
            const auto &uniforms = m_stream.m_fragmentUniforms[draw.fragmentUniforms];
            SDL_PushGPUFragmentUniformData(m_portion.commands, 0u, &uniforms, sizeof(uniforms));
            m_fragmentUniforms = draw.fragmentUniforms;
        }
        SDL_DrawGPUPrimitives(m_render, draw.vertexCount, 1u, draw.firstVertex, 0u);
        return true;
    }

    bool pass(const Pass &pass) {
        if (!renderPass(pass.target, nullptr, pass.replacesTarget ? SDL_GPU_LOADOP_DONT_CARE : SDL_GPU_LOADOP_LOAD,
                        {}, SDL_GPU_LOADOP_DONT_CARE))
            return false;
        bindPipeline(pass.pipeline);
        setViewport(pass.viewport);
        setScissor(pass.scissor);
        std::array<SDL_GPUTextureSamplerBinding, 3> bindings{};
        uint32_t count = 0u;
        while (count < bindings.size() && pass.textures[count]) {
            bindings[count] = {pass.textures[count], m_stream.m_device.sampler()};
            ++count;
        }
        SDL_BindGPUFragmentSamplers(m_render, 0u, bindings.data(), count);
        SDL_PushGPUFragmentUniformData(m_portion.commands, 0u, pass.uniforms.data(), pass.uniformBytes);
        SDL_DrawGPUPrimitives(m_render, 3u, 1u, 0u, 0u);
        m_texture = nullptr;
        m_fragmentUniforms = -1;
        return true;
    }

    void copy(const Copy &copy) {
        SDL_GPUTextureLocation from{};
        from.texture = copy.source;
        from.x = copy.sourceX;
        from.y = copy.sourceY;
        SDL_GPUTextureLocation to{};
        to.texture = copy.destination;
        to.x = copy.x;
        to.y = copy.y;
        SDL_CopyGPUTextureToTexture(m_copy, &from, &to, copy.width, copy.height, 1u, false);
    }

    void upload(const Upload &upload) {
        const SDL_GPUTextureTransferInfo from{upload.buffer, upload.offset, upload.width, upload.height};
        SDL_GPUTextureRegion to{};
        to.texture = upload.texture;
        to.x = upload.x;
        to.y = upload.y;
        to.w = upload.width;
        to.h = upload.height;
        to.d = 1u;
        SDL_UploadToGPUTexture(m_copy, &from, &to, false);
    }

    void download(const DownloadOp &download) {
        SDL_GPUTextureRegion from{};
        from.texture = download.texture;
        from.x = download.x;
        from.y = download.y;
        from.w = download.width;
        from.h = download.height;
        from.d = 1u;
        const SDL_GPUTextureTransferInfo to{m_stream.m_downloadBuffer, download.offset, download.rowPixels,
                                            download.height};
        SDL_DownloadFromGPUTexture(m_copy, &from, &to);
    }

    void vertices(uint32_t bytes) {
        const SDL_GPUTransferBufferLocation from{m_stream.m_vertexStaging, 0u};
        const SDL_GPUBufferRegion to{m_stream.m_vertexBuffer, 0u, bytes};
        SDL_UploadToGPUBuffer(m_copy, &from, &to, true);
    }

private:
    // Makes way for another pass.
    bool next() {
        end();
        if (m_portion.passes >= m_mostPasses) {
            const bool submitted = m_stream.submit(m_portion) != nullptr;
            m_portion = {submitted ? SDL_AcquireGPUCommandBuffer(m_stream.m_device.handle()) : nullptr, 0u};
            m_mostPasses = m_stream.m_device.queue().portion();
            // Pushed uniforms belong to a command buffer.
            m_vertexUniforms = m_fragmentUniforms = -1;
        }
        ++m_portion.passes;
        return m_portion.commands != nullptr;
    }

    // Whether a draw can go into the pass that is open.
    bool takes(const Draw &draw) const {
        if (!m_render || draw.color != m_color)
            return false;
        if (draw.depth)
            return draw.depth == m_depth && (!draw.clearDepth || m_depthUnused);
        // A pass is no larger than its smallest attachment.
        return !m_depth || uint32_t(draw.scissor.y + draw.scissor.h) <= m_depthHeight;
    }

    void bindPipeline(SDL_GPUGraphicsPipeline *pipeline) {
        if (m_pipeline == pipeline)
            return;
        SDL_BindGPUGraphicsPipeline(m_render, pipeline);
        m_pipeline = pipeline;
    }

    void setViewport(const SDL_Rect &rect) {
        if (SDL_RectsEqual(&rect, &m_viewport))
            return;
        const SDL_GPUViewport viewport{float(rect.x), float(rect.y), float(rect.w), float(rect.h), 0.0f, 1.0f};
        SDL_SetGPUViewport(m_render, &viewport);
        m_viewport = rect;
    }

    void setScissor(const SDL_Rect &rect) {
        if (SDL_RectsEqual(&rect, &m_scissor))
            return;
        SDL_SetGPUScissor(m_render, &rect);
        m_scissor = rect;
    }

    GsGpuStream &m_stream;
    Portion &m_portion;
    uint32_t m_mostPasses;
    SDL_GPUCopyPass *m_copy = nullptr;
    SDL_GPURenderPass *m_render = nullptr;
    SDL_GPUTexture *m_color = nullptr;
    SDL_GPUTexture *m_depth = nullptr;
    uint32_t m_depthHeight = 0u;
    // No draw of this pass has tested or written depth.
    bool m_depthUnused = true;
    SDL_GPUGraphicsPipeline *m_pipeline = nullptr;
    SDL_GPUTexture *m_texture = nullptr;
    SDL_Rect m_viewport{};
    SDL_Rect m_scissor{};
    float m_constant = 0.0f;
    bool m_constantSet = false;
    bool m_vertexBound = false;
    // Indices into the stream's uniform lists; -1 when something else is set.
    int64_t m_vertexUniforms = -1;
    int64_t m_fragmentUniforms = -1;
};

GsGpuStream::GsGpuStream(SdlGpuDevice &device, SdlGpuWork work) : m_device(device), m_work(work) {}

GsGpuStream::~GsGpuStream() {
    discard();
    if (!m_device.valid())
        return;
    SDL_GPUDevice *device = m_device.handle();
    for (Chunk &chunk : m_chunks)
        SDL_ReleaseGPUTransferBuffer(device, chunk.buffer);
    if (m_downloaded)
        SDL_UnmapGPUTransferBuffer(device, m_downloadBuffer);
    if (m_downloadBuffer)
        SDL_ReleaseGPUTransferBuffer(device, m_downloadBuffer);
    if (m_vertexStaging)
        SDL_ReleaseGPUTransferBuffer(device, m_vertexStaging);
    if (m_vertexBuffer)
        SDL_ReleaseGPUBuffer(device, m_vertexBuffer);
}

GsGpuStream::VertexRange GsGpuStream::claimVertices() {
    const VertexRange range{static_cast<uint32_t>(m_claimed), static_cast<uint32_t>(m_vertices.size() - m_claimed)};
    m_claimed = m_vertices.size();
    return range;
}

uint32_t GsGpuStream::vertexUniforms(const GsVertexUniforms &uniforms) {
    if (m_vertexUniforms.empty() || std::memcmp(&m_vertexUniforms.back(), &uniforms, sizeof(uniforms)) != 0)
        m_vertexUniforms.push_back(uniforms);
    return static_cast<uint32_t>(m_vertexUniforms.size() - 1u);
}

uint32_t GsGpuStream::fragmentUniforms(const GsFragmentUniforms &uniforms) {
    if (m_fragmentUniforms.empty() || std::memcmp(&m_fragmentUniforms.back(), &uniforms, sizeof(uniforms)) != 0)
        m_fragmentUniforms.push_back(uniforms);
    return static_cast<uint32_t>(m_fragmentUniforms.size() - 1u);
}

void GsGpuStream::draw(const Draw &draw) {
    m_draws.push_back(draw);
    record(Kind::Draw, m_draws.size() - 1u);
}

void GsGpuStream::pass(const Pass &pass) {
    m_passes.push_back(pass);
    record(Kind::Pass, m_passes.size() - 1u);
}

void GsGpuStream::copy(const Copy &copy) {
    m_copies.push_back(copy);
    record(Kind::Copy, m_copies.size() - 1u);
    ++m_stats.copies;
}

void GsGpuStream::clear(SDL_GPUTexture *target, SDL_FColor color) {
    m_clears.push_back({target, color});
    record(Kind::Clear, m_clears.size() - 1u);
}

GsGpuStream::Staging GsGpuStream::upload(SDL_GPUTexture *texture, uint32_t x, uint32_t y, uint32_t width,
                                         uint32_t height, bool fresh, std::string &error) {
    Upload upload{};
    // Rows without padding: SDL's Metal driver ignores pixels_per_row here,
    // though not on the way back.
    const uint32_t rowBytes = width * 4u;
    uint8_t *data = stage(rowBytes * height, upload.buffer, upload.offset, error);
    if (!data)
        return {};
    upload.texture = texture;
    upload.x = x;
    upload.y = y;
    upload.width = width;
    upload.height = height;
    if (fresh) {
        m_fresh.push_back(upload);
    } else {
        m_uploads.push_back(upload);
        record(Kind::Upload, m_uploads.size() - 1u);
    }
    ++m_stats.uploads;
    m_stats.uploadBytes += rowBytes * height;
    return {data, rowBytes};
}

uint8_t *GsGpuStream::stage(uint32_t bytes, SDL_GPUTransferBuffer *&buffer, uint32_t &offset, std::string &error) {
    const auto fits = [&](const Chunk &chunk) {
        return alignUp(chunk.used, kOffsetAlignment) + uint64_t(bytes) <= chunk.size;
    };
    bool advanced = false;
    if (m_chunks.empty() || !fits(m_chunks[m_chunk])) {
        // The next chunk round, unless this list already wrote into it: it is
        // mapped then, and a new one goes in its place.
        advanced = true;
        size_t next = m_chunks.empty() ? 0u : (m_chunk + 1u) % m_chunks.size();
        if (m_chunks.empty() || m_chunks[next].mapped || m_chunks[next].size < bytes) {
            SDL_GPUTransferBufferCreateInfo info{};
            info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            info.size = std::max(kChunkBytes, bytes);
            Chunk chunk{};
            chunk.buffer = SDL_CreateGPUTransferBuffer(m_device.handle(), &info);
            chunk.size = info.size;
            if (!chunk.buffer) {
                error = sdlError("SDL_CreateGPUTransferBuffer(staging)");
                return nullptr;
            }
            next = m_chunks.empty() ? 0u : m_chunk + 1u;
            m_chunks.insert(m_chunks.begin() + static_cast<ptrdiff_t>(next), chunk);
        }
        m_chunk = next;
        m_chunks[m_chunk].used = 0u;
    }
    Chunk &chunk = m_chunks[m_chunk];
    if (!chunk.mapped) {
        // Cycled only when starting over: a list the GPU still reads may have
        // used the front of this chunk, and the rest of it is free to write.
        chunk.mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(m_device.handle(), chunk.buffer, advanced));
        if (!chunk.mapped) {
            error = sdlError("SDL_MapGPUTransferBuffer(staging)");
            return nullptr;
        }
    }
    offset = alignUp(chunk.used, kOffsetAlignment);
    chunk.used = offset + bytes;
    buffer = chunk.buffer;
    return chunk.mapped + offset;
}

void GsGpuStream::unmap() {
    for (Chunk &chunk : m_chunks) {
        if (chunk.mapped)
            SDL_UnmapGPUTransferBuffer(m_device.handle(), chunk.buffer);
        chunk.mapped = nullptr;
    }
}

void GsGpuStream::retire(SDL_GPUTexture *texture) {
    if (texture)
        m_retired.push_back(texture);
}

GsGpuStream::Download GsGpuStream::download(SDL_GPUTexture *texture, uint32_t x, uint32_t y, uint32_t width,
                                            uint32_t height) {
    if (m_downloaded) {
        SDL_UnmapGPUTransferBuffer(m_device.handle(), m_downloadBuffer);
        m_downloaded = nullptr;
    }
    const uint32_t rowBytes = alignUp(width * 4u, kRowAlignment);
    const uint32_t offset = alignUp(m_downloadBytes, kOffsetAlignment);
    m_downloads.push_back({texture, x, y, width, height, offset, rowBytes / 4u});
    record(Kind::Download, m_downloads.size() - 1u);
    m_downloadBytes = offset + rowBytes * height;
    return {offset, rowBytes};
}

bool GsGpuStream::reserveDownloads(std::string &error) {
    if (m_downloadBuffer && m_downloadCapacity >= m_downloadBytes)
        return true;
    if (m_downloadBuffer)
        SDL_ReleaseGPUTransferBuffer(m_device.handle(), m_downloadBuffer);
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = std::max(m_downloadBytes, 1024u * 1024u);
    m_downloadBuffer = SDL_CreateGPUTransferBuffer(m_device.handle(), &info);
    m_downloadCapacity = m_downloadBuffer ? info.size : 0u;
    if (!m_downloadBuffer)
        error = sdlError("SDL_CreateGPUTransferBuffer(readback)");
    return m_downloadBuffer != nullptr;
}

bool GsGpuStream::finish(std::string &error) {
    const bool reading = !m_downloads.empty();
    SdlGpuFence fence;
    if (!play(error, &fence))
        return false;
    ++m_stats.waits;
    SDL_GPUFence *const last = fence.get();
    if (!SDL_WaitForGPUFences(m_device.handle(), true, &last, 1u)) {
        error = sdlError("SDL_WaitForGPUFences(readback)");
        return false;
    }
    if (!reading)
        return true;
    m_downloaded = static_cast<const uint8_t *>(SDL_MapGPUTransferBuffer(m_device.handle(), m_downloadBuffer, false));
    if (!m_downloaded)
        error = sdlError("SDL_MapGPUTransferBuffer(readback)");
    return m_downloaded != nullptr;
}

bool GsGpuStream::stageVertices(std::string &error) {
    if (m_claimed == 0u)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    const uint32_t bytes = static_cast<uint32_t>(m_claimed * sizeof(GsGpuVertex));
    if (m_vertexCapacity < bytes) {
        if (m_vertexBuffer)
            SDL_ReleaseGPUBuffer(device, m_vertexBuffer);
        if (m_vertexStaging)
            SDL_ReleaseGPUTransferBuffer(device, m_vertexStaging);
        // Half as much again, so a slowly growing scene settles.
        const uint32_t capacity = alignUp(std::max(bytes + bytes / 2u, 256u * 1024u), 65536u);
        SDL_GPUBufferCreateInfo buffer{};
        buffer.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        buffer.size = capacity;
        m_vertexBuffer = SDL_CreateGPUBuffer(device, &buffer);
        SDL_GPUTransferBufferCreateInfo staging{};
        staging.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        staging.size = capacity;
        m_vertexStaging = SDL_CreateGPUTransferBuffer(device, &staging);
        m_vertexCapacity = m_vertexBuffer && m_vertexStaging ? capacity : 0u;
        if (m_vertexCapacity == 0u) {
            error = sdlError("SDL_CreateGPUBuffer(vertices)");
            return false;
        }
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, m_vertexStaging, true);
    if (!mapped) {
        error = sdlError("SDL_MapGPUTransferBuffer(vertices)");
        return false;
    }
    std::memcpy(mapped, m_vertices.data(), bytes);
    SDL_UnmapGPUTransferBuffer(device, m_vertexStaging);
    return true;
}

// The draw whose depth buffer a pass beginning with this draw should have, if
// any. A layer is cleared without one and then drawn with it, and that takes
// one pass and not two if the buffer is there from the start.
const GsGpuStream::Draw *GsGpuStream::depthUser(size_t op) const {
    SDL_GPUTexture *color = m_draws[m_ops[op].index].color;
    uint32_t bottom = 0u;
    for (; op < m_ops.size() && m_ops[op].kind == Kind::Draw; ++op) {
        const Draw &draw = m_draws[m_ops[op].index];
        if (draw.color != color)
            break;
        if (draw.depth)
            return bottom <= draw.depthHeight ? &draw : nullptr;
        bottom = std::max(bottom, uint32_t(draw.scissor.y + draw.scissor.h));
    }
    return nullptr;
}

bool GsGpuStream::encode(Portion &portion, std::string &error) {
    Encoder encoder(*this, portion);
    const auto fail = [&](const char *what) {
        error = sdlError(what);
        return false;
    };
    if (m_claimed != 0u || !m_fresh.empty()) {
        if (!encoder.copyPass())
            return fail("SDL_BeginGPUCopyPass(uploads)");
        if (m_claimed != 0u)
            encoder.vertices(static_cast<uint32_t>(m_claimed * sizeof(GsGpuVertex)));
        for (const Upload &upload : m_fresh)
            encoder.upload(upload);
    }
    for (size_t i = 0u; i < m_ops.size(); ++i) {
        const Op op = m_ops[i];
        switch (op.kind) {
        case Kind::Draw:
            error.clear();
            if (!encoder.draw(m_draws[op.index], i, error))
                return error.empty() ? fail("SDL_BeginGPURenderPass(draw)") : false;
            break;
        case Kind::Pass:
            if (!encoder.pass(m_passes[op.index]))
                return fail("SDL_BeginGPURenderPass(pass)");
            break;
        case Kind::Copy:
            if (!encoder.copyPass())
                return fail("SDL_BeginGPUCopyPass(copy)");
            encoder.copy(m_copies[op.index]);
            break;
        case Kind::Upload:
            if (!encoder.copyPass())
                return fail("SDL_BeginGPUCopyPass(upload)");
            encoder.upload(m_uploads[op.index]);
            break;
        case Kind::Download:
            if (!encoder.copyPass())
                return fail("SDL_BeginGPUCopyPass(readback)");
            encoder.download(m_downloads[op.index]);
            break;
        case Kind::Clear:
            if (!encoder.renderPass(m_clears[op.index].target, nullptr, SDL_GPU_LOADOP_CLEAR,
                                    m_clears[op.index].color, SDL_GPU_LOADOP_DONT_CARE))
                return fail("SDL_BeginGPURenderPass(clear)");
            break;
        }
    }
    return true;
}

SdlGpuFence GsGpuStream::submit(const Portion &portion) {
    ++m_stats.submissions;
    return m_device.queue().submit(portion.commands, portion.passes, m_work);
}

bool GsGpuStream::play(std::string &error, SdlGpuFence *fence) {
    if (empty() && !fence) {
        clearList();
        return true;
    }
    if (!m_device.valid()) {
        error = "SDL GPU device is not available";
        clearList();
        return false;
    }
    unmap();
    bool played = reserveDownloads(error) && stageVertices(error);
    if (played) {
        Portion portion{SDL_AcquireGPUCommandBuffer(m_device.handle())};
        if (!portion.commands) {
            error = sdlError("SDL_AcquireGPUCommandBuffer");
            played = false;
        } else if (!encode(portion, error)) {
            if (portion.commands)
                SDL_CancelGPUCommandBuffer(portion.commands);
            played = false;
        } else {
            const SdlGpuFence last = submit(portion);
            played = last != nullptr;
            if (!played)
                error = sdlError("SDL_SubmitGPUCommandBuffer");
            if (fence)
                *fence = last;
        }
    }
    clearList();
    return played;
}

void GsGpuStream::discard() {
    if (m_device.valid())
        unmap();
    clearList();
    m_vertices.clear();
}

void GsGpuStream::clearList() {
    m_ops.clear();
    m_draws.clear();
    m_passes.clear();
    m_copies.clear();
    m_uploads.clear();
    m_fresh.clear();
    m_clears.clear();
    m_downloads.clear();
    m_downloadBytes = 0u;
    // A draw still being put together keeps its vertices.
    m_vertices.erase(m_vertices.begin(), m_vertices.begin() + static_cast<ptrdiff_t>(m_claimed));
    m_claimed = 0u;
    m_vertexUniforms.clear();
    m_fragmentUniforms.clear();
    // SDL keeps a released texture alive for the submissions that use it.
    if (m_device.valid())
        for (SDL_GPUTexture *texture : m_retired)
            SDL_ReleaseGPUTexture(m_device.handle(), texture);
    m_retired.clear();
}

} // namespace dq8::gfx
