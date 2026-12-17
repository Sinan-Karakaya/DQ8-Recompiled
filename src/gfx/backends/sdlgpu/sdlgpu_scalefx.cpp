#include "gfx/backends/sdlgpu/sdlgpu_scalefx.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <string>

#include "gs_reinterpret.vert.spv.h"
#include "gs_scalefx.frag.spv.h"
#ifdef DQ8_GFX_HAS_MSL
#include "gs_reinterpret.vert.msl.h"
#include "gs_scalefx.frag.msl.h"
#endif

namespace dq8::gfx {
namespace {

// Pass selector, read by gs_scalefx.frag from params.x.
constexpr uint32_t kPassMetric = 0u;
constexpr uint32_t kPassStrength = 1u;
constexpr uint32_t kPassJunction = 2u;
constexpr uint32_t kPassLabels = 3u;

SDL_GPUTexture *createTarget(SDL_GPUDevice *device, SDL_GPUTextureFormat format, uint32_t width,
                             uint32_t height) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    return SDL_CreateGPUTexture(device, &info);
}

SDL_GPUGraphicsPipeline *createPipeline(SDL_GPUDevice *device, SDL_GPUShader *vertex,
                                        SDL_GPUShader *fragment, SDL_GPUTextureFormat format) {
    SDL_GPUColorTargetDescription colorTarget{};
    colorTarget.format = format;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vertex;
    info.fragment_shader = fragment;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.target_info.color_target_descriptions = &colorTarget;
    info.target_info.num_color_targets = 1u;
    return SDL_CreateGPUGraphicsPipeline(device, &info);
}

} // namespace

SdlGpuScaleFx::SdlGpuScaleFx(SdlGpuDevice &device) : m_device(device) {}

SdlGpuScaleFx::~SdlGpuScaleFx() { release(); }

std::size_t SdlGpuScaleFx::find(SDL_GPUTexture *source, bool useAlpha) const {
    for (std::size_t i = 0; i < m_entries.size(); ++i)
        if (m_entries[i].source == source && m_entries[i].useAlpha == useAlpha)
            return i;
    return m_entries.size();
}

bool SdlGpuScaleFx::needsRender(SDL_GPUTexture *source, uint64_t serial, bool useAlpha) const {
    if (m_failed)
        return false; // prepare() will not render until release()
    const std::size_t index = find(source, useAlpha);
    if (index == m_entries.size())
        return true;
    const Entry &entry = m_entries[index];
    return !entry.valid || entry.serial != serial;
}

void SdlGpuScaleFx::releaseEntry(Entry &entry) {
    SDL_GPUDevice *device = m_device.handle();
    if (device && entry.output)
        SDL_ReleaseGPUTexture(device, entry.output);
    entry.output = nullptr;
    entry.width = entry.height = 0u;
    entry.serial = 0u;
    entry.valid = false;
}

void SdlGpuScaleFx::releaseIntermediates() {
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        if (m_metric)
            SDL_ReleaseGPUTexture(device, m_metric);
        if (m_strength)
            SDL_ReleaseGPUTexture(device, m_strength);
        if (m_junction)
            SDL_ReleaseGPUTexture(device, m_junction);
    }
    m_metric = nullptr;
    m_strength = nullptr;
    m_junction = nullptr;
    m_width = m_height = 0u;
}

void SdlGpuScaleFx::release() {
    for (Entry &entry : m_entries)
        releaseEntry(entry);
    m_entries.clear();
    releaseIntermediates();
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        if (m_pipelineFloat)
            SDL_ReleaseGPUGraphicsPipeline(device, m_pipelineFloat);
        if (m_pipelineUnorm)
            SDL_ReleaseGPUGraphicsPipeline(device, m_pipelineUnorm);
    }
    m_pipelineFloat = nullptr;
    m_pipelineUnorm = nullptr;
    m_failed = false;
}

bool SdlGpuScaleFx::ensurePipelines(std::string &error) {
    if (m_pipelineFloat && m_pipelineUnorm)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (!device) {
        error = "scalefx: no GPU device";
        return false;
    }

    SDL_GPUShaderCreateInfo vertexInfo{};
    vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
    vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
    vertexInfo.entrypoint = "main";
    vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    SDL_GPUShaderCreateInfo fragmentInfo{};
    fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsScaleFxFragSpirv);
    fragmentInfo.code_size = sizeof(kGsScaleFxFragSpirv);
    fragmentInfo.entrypoint = "main";
    fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = 2u;
    fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
    if ((SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
        vertexInfo.entrypoint = "main0";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsScaleFxFragSpirvMsl);
        fragmentInfo.code_size = sizeof(kGsScaleFxFragSpirvMsl);
        fragmentInfo.entrypoint = "main0";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
    }
#endif
    SDL_GPUShader *vertex = SDL_CreateGPUShader(device, &vertexInfo);
    if (!vertex) {
        error = std::string("SDL_CreateGPUShader(scalefx vertex): ") + SDL_GetError();
        return false;
    }
    SDL_GPUShader *fragment = SDL_CreateGPUShader(device, &fragmentInfo);
    if (!fragment) {
        error = std::string("SDL_CreateGPUShader(scalefx fragment): ") + SDL_GetError();
        SDL_ReleaseGPUShader(device, vertex);
        return false;
    }
    if (!m_pipelineFloat)
        m_pipelineFloat = createPipeline(device, vertex, fragment, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    if (!m_pipelineUnorm)
        m_pipelineUnorm = createPipeline(device, vertex, fragment, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    SDL_ReleaseGPUShader(device, fragment);
    SDL_ReleaseGPUShader(device, vertex);
    if (!m_pipelineFloat || !m_pipelineUnorm) {
        error = std::string("SDL_CreateGPUGraphicsPipeline(scalefx): ") + SDL_GetError();
        return false;
    }
    return true;
}

bool SdlGpuScaleFx::ensureIntermediates(uint32_t width, uint32_t height, std::string &error) {
    // These only grow. Every pass sets its viewport to the size it works on,
    // and reads go through texelFetch clamped to that size (gs_scalefx.frag),
    // never to the texture's own size, so a larger target serves a smaller
    // source. Recreating them on each size change churned the allocator.
    if (m_metric && m_width >= width && m_height >= height)
        return true;
    const uint32_t newWidth = std::max(width, m_width);
    const uint32_t newHeight = std::max(height, m_height);
    releaseIntermediates();
    SDL_GPUDevice *device = m_device.handle();
    m_metric = createTarget(device, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, newWidth, newHeight);
    m_strength = createTarget(device, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, newWidth, newHeight);
    m_junction = createTarget(device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, newWidth, newHeight);
    if (!m_metric || !m_strength || !m_junction) {
        error = std::string("SDL_CreateGPUTexture(scalefx): ") + SDL_GetError();
        releaseIntermediates();
        return false;
    }
    m_width = newWidth;
    m_height = newHeight;
    return true;
}

bool SdlGpuScaleFx::recordPass(SDL_GPUCommandBuffer *commands, SDL_GPUGraphicsPipeline *pipeline,
                               SDL_GPUTexture *first, SDL_GPUTexture *second, SDL_GPUTexture *target,
                               uint32_t targetWidth, uint32_t targetHeight, uint32_t pass,
                               uint32_t width, uint32_t height, bool useAlpha, std::string &error) {
    SDL_GPUColorTargetInfo colorTarget{};
    colorTarget.texture = target;
    colorTarget.load_op = SDL_GPU_LOADOP_DONT_CARE;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *renderPass = SDL_BeginGPURenderPass(commands, &colorTarget, 1u, nullptr);
    if (!renderPass) {
        error = std::string("SDL_BeginGPURenderPass(scalefx): ") + SDL_GetError();
        return false;
    }
    SDL_BindGPUGraphicsPipeline(renderPass, pipeline);
    const SDL_GPUViewport viewport{0.0f, 0.0f, float(targetWidth), float(targetHeight), 0.0f, 1.0f};
    SDL_SetGPUViewport(renderPass, &viewport);
    const SDL_GPUTextureSamplerBinding bindings[2] = {{first, m_device.sampler()},
                                                      {second, m_device.sampler()}};
    SDL_BindGPUFragmentSamplers(renderPass, 0u, bindings, 2u);
    const uint32_t params[4] = {pass, width, height, useAlpha ? 1u : 0u};
    SDL_PushGPUFragmentUniformData(commands, 0u, params, sizeof(params));
    SDL_DrawGPUPrimitives(renderPass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(renderPass);
    ++m_passesRecorded;
    return true;
}

SDL_GPUTexture *SdlGpuScaleFx::prepare(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                                       uint32_t width, uint32_t height, uint64_t serial,
                                       bool useAlpha, std::string &error) {
    if (!commands || !source || width == 0u || height == 0u) {
        error = "scalefx: missing command buffer, source or size";
        return nullptr;
    }
    if (m_failed) {
        error = "scalefx: disabled after an earlier creation failure";
        return nullptr;
    }
    std::size_t index = find(source, useAlpha);
    if (index < m_entries.size()) {
        Entry &hit = m_entries[index];
        if (hit.valid && hit.serial == serial && hit.width == width && hit.height == height) {
            hit.lastUsed = ++m_clock;
            return hit.output;
        }
    }
    if (!ensurePipelines(error) || !ensureIntermediates(width, height, error)) {
        m_failed = true;
        return nullptr;
    }
    if (index == m_entries.size()) {
        if (m_entries.size() >= kMaxEntries) {
            std::size_t oldest = 0u;
            for (std::size_t i = 1u; i < m_entries.size(); ++i)
                if (m_entries[i].lastUsed < m_entries[oldest].lastUsed)
                    oldest = i;
            releaseEntry(m_entries[oldest]);
            m_entries.erase(m_entries.begin() + static_cast<std::ptrdiff_t>(oldest));
        }
        Entry fresh{};
        fresh.source = source;
        fresh.useAlpha = useAlpha;
        m_entries.push_back(fresh);
        index = m_entries.size() - 1u;
    }

    Entry &entry = m_entries[index];
    entry.valid = false;
    if (!entry.output || entry.width != width || entry.height != height) {
        releaseEntry(entry);
        entry.output = createTarget(m_device.handle(), SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, width,
                                    2u * height);
        if (!entry.output) {
            error = std::string("SDL_CreateGPUTexture(scalefx output): ") + SDL_GetError();
            m_failed = true;
            return nullptr;
        }
        entry.width = width;
        entry.height = height;
    }

    // The passes run in order on one queue, so the shared intermediates are
    // safe to reuse for every source.
    if (!recordPass(commands, m_pipelineFloat, source, source, m_metric, width, height, kPassMetric,
                    width, height, useAlpha, error) ||
        !recordPass(commands, m_pipelineFloat, m_metric, m_metric, m_strength, width, height,
                    kPassStrength, width, height, useAlpha, error) ||
        !recordPass(commands, m_pipelineUnorm, m_strength, m_metric, m_junction, width, height,
                    kPassJunction, width, height, useAlpha, error) ||
        !recordPass(commands, m_pipelineUnorm, m_junction, source, entry.output, width, 2u * height,
                    kPassLabels, width, height, useAlpha, error))
        return nullptr;

    entry.serial = serial;
    entry.valid = true;
    entry.lastUsed = ++m_clock;
    return entry.output;
}

} // namespace dq8::gfx
