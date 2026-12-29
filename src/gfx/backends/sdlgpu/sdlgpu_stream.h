// GPU work recorded as data, in GS order, and encoded together.
//
// A frame mixes thousands of draws, texture uploads and copies between render
// targets. Giving each kind of work its own command buffer cost more than the
// work itself, so the renderer appends to this list and plays it when something
// has to see the result: a readback, a present, or enough work to be worth
// starting the GPU on. SdlGpuQueue says how much goes into a command buffer.
//
// Single-threaded: only the thread that executes GS commands touches it.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"

#include <SDL3/SDL_gpu.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace dq8::gfx {

struct GsGpuStreamStats {
    uint64_t submissions = 0u;
    uint64_t renderPasses = 0u;
    uint64_t copyPasses = 0u;
    uint64_t copies = 0u;
    uint64_t uploads = 0u;
    uint64_t uploadBytes = 0u;
    // Times the CPU stopped to wait for the GPU.
    uint64_t waits = 0u;
};

class GsGpuStream {
public:
    explicit GsGpuStream(SdlGpuDevice &device, SdlGpuWork work = SdlGpuWork::Game);
    ~GsGpuStream();

    GsGpuStream(const GsGpuStream &) = delete;
    GsGpuStream &operator=(const GsGpuStream &) = delete;

    struct Draw {
        SDL_GPUTexture *color = nullptr;
        // As wide as `color`, though not always as high.
        SDL_GPUTexture *depth = nullptr;
        SDL_GPUGraphicsPipeline *pipeline = nullptr;
        // What `pipeline` was made from.
        GsPipelineKey key{};
        SDL_GPUTexture *texture = nullptr;
        SDL_Rect scissor{};
        // Physical pixels.
        uint32_t targetWidth = 0u, targetHeight = 0u, depthHeight = 0u;
        uint32_t firstVertex = 0u, vertexCount = 0u;
        uint32_t vertexUniforms = 0u, fragmentUniforms = 0u;
        float blendConstant = 0.0f;
        bool usesBlendConstant = false;
        // First use of a depth texture: starts it at the far plane.
        bool clearDepth = false;
    };

    // One triangle over `viewport`, with a shader that only reads textures.
    struct Pass {
        SDL_GPUGraphicsPipeline *pipeline = nullptr;
        SDL_GPUTexture *target = nullptr;
        // The pass replaces the whole target, so its old contents can go.
        bool replacesTarget = false;
        SDL_Rect viewport{};
        SDL_Rect scissor{};
        std::array<SDL_GPUTexture *, 3> textures{};
        std::array<uint32_t, 16> uniforms{};
        uint32_t uniformBytes = 0u;
    };

    struct Copy {
        SDL_GPUTexture *source = nullptr;
        SDL_GPUTexture *destination = nullptr;
        uint32_t sourceX = 0u, sourceY = 0u;
        uint32_t x = 0u, y = 0u;
        uint32_t width = 0u, height = 0u;
    };

    // Where the caller writes an upload's RGBA8 rows. Write-combined memory:
    // write it in order and never read it back.
    struct Staging {
        uint8_t *data = nullptr;
        uint32_t rowBytes = 0u;
    };

    // Vertices go here as they come. The draw they make claims them once it is
    // ready to be recorded; until then they outlive play().
    std::vector<GsGpuVertex> &vertices() { return m_vertices; }
    struct VertexRange {
        uint32_t first = 0u, count = 0u;
    };
    // Everything appended since the last claim. Record its draw before the
    // next play().
    VertexRange claimVertices();
    void dropUnclaimedVertices() { m_vertices.resize(m_claimed); }
    // Indices for the draws of this list: gone after play().
    uint32_t vertexUniforms(const GsVertexUniforms &uniforms);
    uint32_t fragmentUniforms(const GsFragmentUniforms &uniforms);

    void draw(const Draw &draw);
    void pass(const Pass &pass);
    void copy(const Copy &copy);
    void clear(SDL_GPUTexture *target, SDL_FColor color);

    // `fresh`: nothing recorded so far uses the texture, so the upload can go
    // ahead of the whole list instead of breaking a render pass. The staging
    // rows must be filled before the next call here; null data on failure.
    Staging upload(SDL_GPUTexture *texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                   bool fresh, std::string &error);

    // Releases a texture once nothing recorded can use it.
    void retire(SDL_GPUTexture *texture);

    // Records a readback; its rows are valid from finish() until the next
    // download is recorded.
    struct Download {
        uint32_t offset = 0u;
        uint32_t rowBytes = 0u;
    };
    Download download(SDL_GPUTexture *texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
    // Plays the list and waits for the GPU to complete it.
    bool finish(std::string &error);
    const uint8_t *downloaded(const Download &download) const { return m_downloaded + download.offset; }

    // Encodes and submits everything recorded, at the pace of the GPU. With
    // `fence`, also when there is nothing, so the caller always gets one to
    // wait on.
    bool play(std::string &error, SdlGpuFence *fence = nullptr);
    bool empty() const { return m_ops.empty() && m_fresh.empty(); }
    size_t pendingDraws() const { return m_draws.size(); }

    // Forgets everything recorded without executing it.
    void discard();

    const GsGpuStreamStats &stats() const { return m_stats; }
    void resetStats() { m_stats = {}; }

private:
    enum class Kind : uint8_t { Draw, Pass, Copy, Upload, Clear, Download };
    struct Op {
        Kind kind;
        uint32_t index;
    };
    struct Upload {
        SDL_GPUTransferBuffer *buffer;
        uint32_t offset;
        SDL_GPUTexture *texture;
        uint32_t x, y, width, height;
    };
    struct Clear {
        SDL_GPUTexture *target;
        SDL_FColor color;
    };
    struct DownloadOp {
        SDL_GPUTexture *texture;
        uint32_t x, y, width, height;
        uint32_t offset, rowPixels;
    };
    struct Chunk {
        SDL_GPUTransferBuffer *buffer = nullptr;
        uint8_t *mapped = nullptr;
        uint32_t size = 0u, used = 0u;
    };
    // A command buffer still being filled.
    struct Portion {
        SDL_GPUCommandBuffer *commands = nullptr;
        uint32_t passes = 0u;
    };
    class Encoder;

    void record(Kind kind, size_t index) { m_ops.push_back({kind, static_cast<uint32_t>(index)}); }
    uint8_t *stage(uint32_t bytes, SDL_GPUTransferBuffer *&buffer, uint32_t &offset, std::string &error);
    void unmap();
    const Draw *depthUser(size_t op) const;
    // Submits all but the last portion, which is left in `portion`.
    bool encode(Portion &portion, std::string &error);
    SdlGpuFence submit(const Portion &portion);
    bool stageVertices(std::string &error);
    bool reserveDownloads(std::string &error);
    void clearList();

    SdlGpuDevice &m_device;
    const SdlGpuWork m_work;
    std::vector<Op> m_ops;
    std::vector<Draw> m_draws;
    std::vector<Pass> m_passes;
    std::vector<Copy> m_copies;
    std::vector<Upload> m_uploads;
    std::vector<Upload> m_fresh;
    std::vector<Clear> m_clears;
    std::vector<DownloadOp> m_downloads;
    std::vector<GsGpuVertex> m_vertices;
    size_t m_claimed = 0u;  // from the front of m_vertices
    std::vector<GsVertexUniforms> m_vertexUniforms;
    std::vector<GsFragmentUniforms> m_fragmentUniforms;
    std::vector<SDL_GPUTexture *> m_retired;

    std::vector<Chunk> m_chunks;
    size_t m_chunk = 0u;

    SDL_GPUBuffer *m_vertexBuffer = nullptr;
    SDL_GPUTransferBuffer *m_vertexStaging = nullptr;
    uint32_t m_vertexCapacity = 0u;

    SDL_GPUTransferBuffer *m_downloadBuffer = nullptr;
    uint32_t m_downloadCapacity = 0u;
    uint32_t m_downloadBytes = 0u;
    const uint8_t *m_downloaded = nullptr;

    GsGpuStreamStats m_stats{};
};

} // namespace dq8::gfx
