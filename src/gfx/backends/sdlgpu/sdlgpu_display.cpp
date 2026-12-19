#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"

#include "gs_display.frag.spv.h"
#include "gs_display_safe.frag.spv.h"
#include "gs_display_solid.frag.spv.h"
#include "gs_reinterpret.vert.spv.h"
#ifdef DQ8_GFX_HAS_MSL
#include "gs_display.frag.msl.h"
#include "gs_reinterpret.vert.msl.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace dq8::gfx {

double sdlGpuDisplayAspect(const SdlGpuDisplayOptions &options, uint32_t sourceWidth,
                           uint32_t sourceHeight, uint32_t windowWidth, uint32_t windowHeight,
                           int gameWidescreen) {
    switch (options.aspect) {
    case SdlGpuAspect::Auto:
        return gameWidescreen == 1 ? 16.0 / 9.0 : 4.0 / 3.0;
    case SdlGpuAspect::Standard:
        return 4.0 / 3.0;
    case SdlGpuAspect::Wide:
        return 16.0 / 9.0;
    case SdlGpuAspect::Native:
        return double(std::max(sourceWidth, 1u)) / double(std::max(sourceHeight, 1u));
    case SdlGpuAspect::Stretch:
        break;
    }
    return double(std::max(windowWidth, 1u)) / double(std::max(windowHeight, 1u));
}

SdlGpuRect sdlGpuDisplayRect(const SdlGpuDisplayOptions &options, uint32_t sourceWidth,
                             uint32_t sourceHeight, uint32_t windowWidth, uint32_t windowHeight,
                             int gameWidescreen) {
    if (sourceWidth == 0u || sourceHeight == 0u || windowWidth == 0u || windowHeight == 0u)
        return {};
    const double aspect = sdlGpuDisplayAspect(options, sourceWidth, sourceHeight, windowWidth,
                                              windowHeight, gameWidescreen);
    double width = windowWidth;
    double height = width / aspect;
    if (height > windowHeight) {
        height = windowHeight;
        width = height * aspect;
    }
    if (options.integerScale && options.aspect != SdlGpuAspect::Stretch) {
        // The largest whole multiple of the source height whose width at this
        // aspect still fits; square pixels then come out exact on both axes.
        for (uint32_t factor = static_cast<uint32_t>(windowHeight / sourceHeight); factor >= 1u; --factor) {
            const double scaledHeight = double(sourceHeight) * factor;
            const double scaledWidth = options.aspect == SdlGpuAspect::Native
                                           ? double(sourceWidth) * factor
                                           : scaledHeight * aspect;
            if (scaledWidth <= windowWidth + 0.5) {
                width = scaledWidth;
                height = scaledHeight;
                break;
            }
        }
    }
    SdlGpuRect rect;
    rect.width = std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(width)), 1u, windowWidth);
    rect.height = std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(height)), 1u, windowHeight);
    rect.x = (windowWidth - rect.width) / 2u;
    rect.y = (windowHeight - rect.height) / 2u;
    return rect;
}

namespace {

enum class DisplayShader { Safe, Original, Solid };

const char *displayShaderName(DisplayShader shader) {
    switch (shader) {
    case DisplayShader::Safe: return "safe";
    case DisplayShader::Original: return "original";
    case DisplayShader::Solid: return "solid";
    }
    return "?";
}

// DQ8_GFX_DISPLAY_SHADER picks the composition shader for diagnosis:
// "safe" (default), "original" or "solid" (one colour, never correct).
DisplayShader requestedDisplayShader() {
    const char *value = std::getenv("DQ8_GFX_DISPLAY_SHADER");
    if (value && std::strcmp(value, "original") == 0)
        return DisplayShader::Original;
    if (value && std::strcmp(value, "solid") == 0)
        return DisplayShader::Solid;
    return DisplayShader::Safe;
}

// The CPU presentation's composition of one test pixel (CT32 circuits, no
// fixed alpha, background blend off): circuit 2 under circuit 1 at 2 * alpha.
uint32_t expectedComposition(uint32_t circuit1, uint32_t circuit2) {
    const int alpha = std::min(255, static_cast<int>(circuit1 >> 24u) * 2);
    uint32_t result = 0xff000000u;
    for (uint32_t shift = 0u; shift < 24u; shift += 8u) {
        const int c = static_cast<int>((circuit2 >> shift) & 255u);
        const int s = static_cast<int>((circuit1 >> shift) & 255u);
        const int value = std::clamp(c + ((s - c) * alpha) / 255, 0, 255);
        result |= static_cast<uint32_t>(value) << shift;
    }
    return result;
}

constexpr uint32_t kTestWidth = 8u;
constexpr uint32_t kTestHeight = 4u;

} // namespace

bool SdlGpuDevice::createDisplayPipeline(int shader, std::string &error) {
    SDL_GPUShaderCreateInfo vertexInfo{};
    vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
    vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
    vertexInfo.entrypoint = "main";
    vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    SDL_GPUShaderCreateInfo fragmentInfo{};
    switch (static_cast<DisplayShader>(shader)) {
    case DisplayShader::Safe:
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsDisplaySafeFragSpirv);
        fragmentInfo.code_size = sizeof(kGsDisplaySafeFragSpirv);
        break;
    case DisplayShader::Original:
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsDisplayFragSpirv);
        fragmentInfo.code_size = sizeof(kGsDisplayFragSpirv);
        break;
    case DisplayShader::Solid:
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsDisplaySolidFragSpirv);
        fragmentInfo.code_size = sizeof(kGsDisplaySolidFragSpirv);
        break;
    }
    fragmentInfo.entrypoint = "main";
    fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = 2u;
    fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
    if ((SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
        vertexInfo.entrypoint = "main0";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsDisplayFragSpirvMsl);
        fragmentInfo.code_size = sizeof(kGsDisplayFragSpirvMsl);
        fragmentInfo.entrypoint = "main0";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
    }
#endif
    SDL_GPUShader *vertex = SDL_CreateGPUShader(m_device, &vertexInfo);
    if (!vertex) {
        error = std::string("SDL_CreateGPUShader(display vertex): ") + SDL_GetError();
        return false;
    }
    SDL_GPUShader *fragment = SDL_CreateGPUShader(m_device, &fragmentInfo);
    if (!fragment) {
        error = std::string("SDL_CreateGPUShader(display fragment): ") + SDL_GetError();
        SDL_ReleaseGPUShader(m_device, vertex);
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
    m_displayPipeline = SDL_CreateGPUGraphicsPipeline(m_device, &info);
    SDL_ReleaseGPUShader(m_device, fragment);
    SDL_ReleaseGPUShader(m_device, vertex);
    if (!m_displayPipeline) {
        error = std::string("SDL_CreateGPUGraphicsPipeline(display): ") + SDL_GetError();
        return false;
    }
    return true;
}

bool SdlGpuDevice::drawDisplay(SDL_GPUTexture *circuit1, SDL_GPUTexture *circuit2,
                               SDL_GPUTexture *destination, uint32_t width, uint32_t height,
                               const GsDisplayUniforms &uniforms, SDL_GPUFence *&completed,
                               std::string &error) {
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(display): ") + SDL_GetError();
        return false;
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = destination;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1u, nullptr);
    if (!pass) {
        error = std::string("SDL_BeginGPURenderPass(display): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    SDL_BindGPUGraphicsPipeline(pass, m_displayPipeline);
    const SDL_GPUViewport viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
    SDL_SetGPUViewport(pass, &viewport);
    const SDL_GPUTextureSamplerBinding bindings[] = {{circuit1, m_sampler}, {circuit2, m_sampler}};
    SDL_BindGPUFragmentSamplers(pass, 0u, bindings, 2u);
    SDL_PushGPUFragmentUniformData(commands, 0u, &uniforms, sizeof(uniforms));
    SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(pass);
    completed = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!completed) {
        error = std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(display): ") + SDL_GetError();
        return false;
    }
    return true;
}

// Composes two small known circuits and compares every pixel with the CPU
// presentation's result. `detail` says what came out when it differs.
bool SdlGpuDevice::testDisplayComposition(std::string &detail) {
    uint32_t pixels1[kTestWidth * kTestHeight];
    uint32_t pixels2[kTestWidth * kTestHeight];
    for (uint32_t i = 0u; i < kTestWidth * kTestHeight; ++i) {
        // Varied colours, alphas 0..128 and above, and both blend directions.
        pixels1[i] = (i * 37u + 11u) | ((255u - i * 29u) & 255u) << 8u | ((i * 53u + 90u) & 255u) << 16u |
                     ((i * 9u) & 255u) << 24u;
        pixels2[i] = ((200u - i * 5u) & 255u) | ((i * 71u) & 255u) << 8u | ((40u + i * 3u) & 255u) << 16u |
                     0x80000000u;
    }
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.width = kTestWidth;
    info.height = kTestHeight;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    SDL_GPUTexture *circuit1 = SDL_CreateGPUTexture(m_device, &info);
    SDL_GPUTexture *circuit2 = SDL_CreateGPUTexture(m_device, &info);
    SDL_GPUTexture *destination = SDL_CreateGPUTexture(m_device, &info);
    SDL_GPUTransferBufferCreateInfo uploadInfo{};
    uploadInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    uploadInfo.size = sizeof(pixels1) + sizeof(pixels2);
    SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(m_device, &uploadInfo);
    const auto release = [&] {
        if (upload) SDL_ReleaseGPUTransferBuffer(m_device, upload);
        if (circuit1) SDL_ReleaseGPUTexture(m_device, circuit1);
        if (circuit2) SDL_ReleaseGPUTexture(m_device, circuit2);
        if (destination) SDL_ReleaseGPUTexture(m_device, destination);
    };
    if (!circuit1 || !circuit2 || !destination || !upload) {
        detail = std::string("test resources: ") + SDL_GetError();
        release();
        return false;
    }
    if (void *mapped = SDL_MapGPUTransferBuffer(m_device, upload, false)) {
        std::memcpy(mapped, pixels1, sizeof(pixels1));
        std::memcpy(static_cast<uint8_t *>(mapped) + sizeof(pixels1), pixels2, sizeof(pixels2));
        SDL_UnmapGPUTransferBuffer(m_device, upload);
    } else {
        detail = std::string("SDL_MapGPUTransferBuffer: ") + SDL_GetError();
        release();
        return false;
    }
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device);
    SDL_GPUCopyPass *copy = commands ? SDL_BeginGPUCopyPass(commands) : nullptr;
    if (!copy) {
        detail = std::string("upload pass: ") + SDL_GetError();
        if (commands) SDL_CancelGPUCommandBuffer(commands);
        release();
        return false;
    }
    for (uint32_t which = 0u; which < 2u; ++which) {
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = upload;
        source.offset = which * sizeof(pixels1);
        source.pixels_per_row = kTestWidth;
        source.rows_per_layer = kTestHeight;
        SDL_GPUTextureRegion region{};
        region.texture = which ? circuit2 : circuit1;
        region.w = kTestWidth;
        region.h = kTestHeight;
        region.d = 1u;
        SDL_UploadToGPUTexture(copy, &source, &region, false);
    }
    SDL_EndGPUCopyPass(copy);
    SDL_SubmitGPUCommandBuffer(commands);

    GsDisplayUniforms uniforms{};
    uniforms.control[0] = 1u;
    uniforms.circuit1[2] = uniforms.circuit2[2] = kTestWidth;
    uniforms.circuit1[3] = uniforms.circuit2[3] = kTestHeight;
    uniforms.sizes[0] = uniforms.sizes[2] = kTestWidth;
    uniforms.sizes[1] = uniforms.sizes[3] = kTestHeight;
    SDL_GPUFence *fence = nullptr;
    std::string error;
    if (!drawDisplay(circuit1, circuit2, destination, kTestWidth, kTestHeight, uniforms, fence, error)) {
        detail = error;
        release();
        return false;
    }
    SDL_WaitForGPUFences(m_device, true, &fence, 1u);
    SDL_ReleaseGPUFence(m_device, fence);
    std::vector<uint8_t> result;
    if (!downloadTexture(destination, kTestWidth, kTestHeight, result, error)) {
        detail = error;
        release();
        return false;
    }
    release();
    for (uint32_t i = 0u; i < kTestWidth * kTestHeight; ++i) {
        uint32_t got = 0u;
        std::memcpy(&got, result.data() + i * 4u, 4u);
        const uint32_t want = expectedComposition(pixels1[i], pixels2[i]);
        if (got != want) {
            char text[96];
            std::snprintf(text, sizeof(text), "pixel %u is %08x, expected %08x", i, got, want);
            detail = text;
            return false;
        }
    }
    return true;
}

bool SdlGpuDevice::ensureDisplayComposition() {
    if (m_displayPipeline)
        return true;
    if (m_displayCompositionChecked)
        return false;
    m_displayCompositionChecked = true;
    // The requested shader first, then the other real one; a driver that gets
    // neither right composes on the CPU, which the backend does whenever this
    // returns false.
    const DisplayShader requested = requestedDisplayShader();
    DisplayShader order[2] = {requested, requested == DisplayShader::Original ? DisplayShader::Safe
                                                                               : DisplayShader::Original};
    const size_t tries = requested == DisplayShader::Solid ? 1u : 2u;
    for (size_t i = 0u; i < tries; ++i) {
        std::string error;
        if (!createDisplayPipeline(static_cast<int>(order[i]), error)) {
            std::fprintf(stderr, "[gfx] display composition (%s shader): %s\n",
                         displayShaderName(order[i]), error.c_str());
            continue;
        }
        std::string detail;
        if (testDisplayComposition(detail)) {
            std::fprintf(stderr, "[gfx] display composition on the GPU (%s shader) passed its check\n",
                         displayShaderName(order[i]));
            return true;
        }
        std::fprintf(stderr, "[gfx] display composition on the GPU (%s shader) is wrong on this driver: %s\n",
                     displayShaderName(order[i]), detail.c_str());
        SDL_ReleaseGPUGraphicsPipeline(m_device, m_displayPipeline);
        m_displayPipeline = nullptr;
    }
    std::fprintf(stderr, "[gfx] the final picture is put together on the CPU instead\n");
    return false;
}

bool SdlGpuDevice::composeDisplay(SDL_GPUTexture *circuit1, SDL_GPUTexture *circuit2,
                                  SDL_GPUTexture *destination, uint32_t width, uint32_t height,
                                  const GsDisplayUniforms &uniforms, SDL_GPUFence *&completed, std::string &error) {
    if (!ensureDisplayComposition()) {
        error = "display composition on the GPU is unavailable on this driver";
        return false;
    }
    return drawDisplay(circuit1, circuit2, destination, width, height, uniforms, completed, error);
}

} // namespace dq8::gfx
