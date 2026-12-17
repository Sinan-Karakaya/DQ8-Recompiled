#include "gfx/backends/sdlgpu/sdlgpu_video.h"

#include <SDL3/SDL.h>

#include <string>

#include "gs_reinterpret.vert.spv.h"
#include "gs_video.frag.spv.h"
#ifdef DQ8_GFX_HAS_MSL
#include "gs_reinterpret.vert.msl.h"
#include "gs_video.frag.msl.h"
#endif

namespace dq8::gfx {
namespace {

// Pass selector, read by gs_video.frag from params.x.
constexpr uint32_t kPassDeblock = 0u;
constexpr uint32_t kPassEasu = 1u;
constexpr uint32_t kPassRcas = 2u;

SDL_GPUTexture *createColorTexture(SDL_GPUDevice *device, uint32_t width, uint32_t height) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    return SDL_CreateGPUTexture(device, &info);
}

} // namespace

SdlGpuVideoEnhancer::SdlGpuVideoEnhancer(SdlGpuDevice &device) : m_device(device) {}

SdlGpuVideoEnhancer::~SdlGpuVideoEnhancer() { release(); }

bool SdlGpuVideoEnhancer::wouldRecreate(uint32_t texW, uint32_t texH, uint32_t frameW,
                                        uint32_t frameH) const {
    if (m_failed)
        return false; // enhance() will not create anything until release()
    return !m_output || m_texW != texW || m_texH != texH || m_frameW != frameW || m_frameH != frameH;
}

void SdlGpuVideoEnhancer::releaseTextures() {
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        if (m_deblock)
            SDL_ReleaseGPUTexture(device, m_deblock);
        if (m_upscale)
            SDL_ReleaseGPUTexture(device, m_upscale);
        if (m_output)
            SDL_ReleaseGPUTexture(device, m_output);
    }
    m_deblock = nullptr;
    m_upscale = nullptr;
    m_output = nullptr;
    m_texW = m_texH = m_frameW = m_frameH = 0u;
    m_lastSource = nullptr;
    m_lastGeneration = 0u;
    m_hasResult = false;
}

void SdlGpuVideoEnhancer::release() {
    releaseTextures();
    SDL_GPUDevice *device = m_device.handle();
    if (device && m_pipeline)
        SDL_ReleaseGPUGraphicsPipeline(device, m_pipeline);
    m_pipeline = nullptr;
    m_failed = false;
}

bool SdlGpuVideoEnhancer::ensurePipeline(std::string &error) {
    if (m_pipeline)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (!device) {
        error = "video enhancer: no GPU device";
        return false;
    }

    SDL_GPUShaderCreateInfo vertexInfo{};
    vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
    vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
    vertexInfo.entrypoint = "main";
    vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    SDL_GPUShaderCreateInfo fragmentInfo{};
    fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsVideoFragSpirv);
    fragmentInfo.code_size = sizeof(kGsVideoFragSpirv);
    fragmentInfo.entrypoint = "main";
    fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = 1u;
    fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
    if ((SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
        vertexInfo.entrypoint = "main0";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsVideoFragSpirvMsl);
        fragmentInfo.code_size = sizeof(kGsVideoFragSpirvMsl);
        fragmentInfo.entrypoint = "main0";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
    }
#endif
    SDL_GPUShader *vertex = SDL_CreateGPUShader(device, &vertexInfo);
    if (!vertex) {
        error = std::string("SDL_CreateGPUShader(video vertex): ") + SDL_GetError();
        return false;
    }
    SDL_GPUShader *fragment = SDL_CreateGPUShader(device, &fragmentInfo);
    if (!fragment) {
        error = std::string("SDL_CreateGPUShader(video fragment): ") + SDL_GetError();
        SDL_ReleaseGPUShader(device, vertex);
        return false;
    }
    SDL_GPUColorTargetDescription colorTarget{};
    colorTarget.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vertex;
    info.fragment_shader = fragment;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.target_info.color_target_descriptions = &colorTarget;
    info.target_info.num_color_targets = 1u;
    m_pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    SDL_ReleaseGPUShader(device, fragment);
    SDL_ReleaseGPUShader(device, vertex);
    if (!m_pipeline) {
        error = std::string("SDL_CreateGPUGraphicsPipeline(video): ") + SDL_GetError();
        return false;
    }
    return true;
}

bool SdlGpuVideoEnhancer::ensureTextures(uint32_t texW, uint32_t texH, uint32_t frameW,
                                         uint32_t frameH, std::string &error) {
    if (!wouldRecreate(texW, texH, frameW, frameH))
        return true;
    SDL_GPUDevice *device = m_device.handle();
    releaseTextures();
    m_deblock = createColorTexture(device, frameW, frameH);
    m_upscale = createColorTexture(device, 2u * frameW, 2u * frameH);
    m_output = createColorTexture(device, 2u * texW, 2u * texH);
    if (!m_deblock || !m_upscale || !m_output) {
        error = std::string("SDL_CreateGPUTexture(video): ") + SDL_GetError();
        releaseTextures();
        return false;
    }
    m_texW = texW;
    m_texH = texH;
    m_frameW = frameW;
    m_frameH = frameH;
    return true;
}

bool SdlGpuVideoEnhancer::recordPass(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                                     SDL_GPUTexture *target, uint32_t targetWidth,
                                     uint32_t targetHeight, uint32_t pass, uint32_t frameW,
                                     uint32_t frameH, std::string &error) {
    SDL_GPUColorTargetInfo colorTarget{};
    colorTarget.texture = target;
    colorTarget.load_op = SDL_GPU_LOADOP_DONT_CARE;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *renderPass = SDL_BeginGPURenderPass(commands, &colorTarget, 1u, nullptr);
    if (!renderPass) {
        error = std::string("SDL_BeginGPURenderPass(video): ") + SDL_GetError();
        return false;
    }
    SDL_BindGPUGraphicsPipeline(renderPass, m_pipeline);
    const SDL_GPUViewport viewport{0.0f, 0.0f, float(targetWidth), float(targetHeight), 0.0f, 1.0f};
    SDL_SetGPUViewport(renderPass, &viewport);
    const SDL_GPUTextureSamplerBinding binding{source, m_device.sampler()};
    SDL_BindGPUFragmentSamplers(renderPass, 0u, &binding, 1u);
    const uint32_t params[4] = {pass, frameW, frameH, 0u};
    SDL_PushGPUFragmentUniformData(commands, 0u, params, sizeof(params));
    SDL_DrawGPUPrimitives(renderPass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(renderPass);
    ++m_passesRecorded;
    return true;
}

SDL_GPUTexture *SdlGpuVideoEnhancer::enhance(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                                             uint32_t texW, uint32_t texH, uint32_t frameW,
                                             uint32_t frameH, uint64_t generation,
                                             std::string &error) {
    if (!commands || !source) {
        error = "video enhancer: missing command buffer or source";
        return nullptr;
    }
    if (frameW == 0u || frameH == 0u || frameW > texW || frameH > texH) {
        error = "video enhancer: frame does not fit the source texture";
        return nullptr;
    }
    if (m_failed) {
        error = "video enhancer: disabled after an earlier creation failure";
        return nullptr;
    }
    if (!ensurePipeline(error) || !ensureTextures(texW, texH, frameW, frameH, error)) {
        m_failed = true;
        return nullptr;
    }
    if (m_hasResult && source == m_lastSource && generation == m_lastGeneration)
        return m_output;

    m_hasResult = false;
    if (!recordPass(commands, source, m_deblock, frameW, frameH, kPassDeblock, frameW, frameH, error) ||
        !recordPass(commands, m_deblock, m_upscale, 2u * frameW, 2u * frameH, kPassEasu, frameW,
                    frameH, error) ||
        !recordPass(commands, m_upscale, m_output, 2u * texW, 2u * texH, kPassRcas, frameW, frameH,
                    error))
        return nullptr;

    m_lastSource = source;
    m_lastGeneration = generation;
    m_hasResult = true;
    return m_output;
}

} // namespace dq8::gfx
