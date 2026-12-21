#include "gfx/backends/sdlgpu/sdlgpu_device.h"

#include "gs_draw.frag.spv.h"
#include "gs_draw.frag.smooth2d.spv.h"
#include "gs_draw.vert.spv.h"
#include "gs_feedback_blur.frag.spv.h"
#include "gs_index8.frag.spv.h"
#include "gs_local_copy.frag.spv.h"
#include "gs_reinterpret.frag.spv.h"
#include "gs_reinterpret.vert.spv.h"
#ifdef DQ8_GFX_HAS_MSL
#include "gs_draw.frag.msl.h"
#include "gs_draw.frag.smooth2d.msl.h"
#include "gs_draw.frag.fetch.msl.h"
#include "gs_draw.vert.msl.h"
#include "gs_feedback_blur.frag.msl.h"
#include "gs_index8.frag.msl.h"
#include "gs_local_copy.frag.msl.h"
#include "gs_reinterpret.frag.msl.h"
#include "gs_reinterpret.vert.msl.h"
#endif
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>

namespace dq8::gfx {

namespace {

// The GS blend equation is linear in Cs and Cd, so each operand's coefficient
// is `constant + factor * C` with constant in {0, 1} and factor in {-1, 0, 1}.
struct Coefficient {
    int constant = 0;
    int factor = 0;

    bool isZero() const { return constant == 0 && factor == 0; }
    bool isNegative() const { return constant == 0 && factor < 0; }
    // (1 + C) has no blend-factor equivalent.
    bool isExpressible() const { return !(constant == 1 && factor > 0); }
};

Coefficient coefficientFor(const GsAlphaState &alpha, GsBlendColor operand) {
    Coefficient result{};
    if (alpha.d == operand)
        result.constant = 1;
    if (alpha.a == operand)
        result.factor += 1;
    if (alpha.b == operand)
        result.factor -= 1;
    return result;
}

// Maps |coefficient| onto a blend factor. The sign is carried by the blend
// operation, so only the magnitude is encoded here.
SDL_GPUBlendFactor factorFor(const Coefficient &coefficient, GsBlendAlpha c) {
    if (coefficient.isZero())
        return SDL_GPU_BLENDFACTOR_ZERO;
    if (coefficient.factor == 0)
        return SDL_GPU_BLENDFACTOR_ONE;

    const bool oneMinus = coefficient.constant == 1;
    switch (c) {
    case kBlendAlphaSource:
        return oneMinus ? SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA
                        : SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case kBlendAlphaDest:
        return oneMinus ? SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA
                        : SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case kBlendAlphaFixed:
    default:
        return oneMinus ? SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR
                        : SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    }
}

} // namespace

GsBlendTranslation gsTranslateBlend(const GsAlphaState &alpha, bool blendEnabled) {
    GsBlendTranslation result{};
    if (!blendEnabled) {
        result.enabled = false;
        return result;
    }
    result.enabled = true;

    Coefficient source = coefficientFor(alpha, kBlendSource);
    Coefficient dest = coefficientFor(alpha, kBlendDest);

    if (!source.isExpressible() || !dest.isExpressible()) {
        // Cs*(1+C) and friends. Drop the constant term, which keeps the
        // factor-weighted part right and is the closer of the two truncations.
        result.exact = false;
        if (!source.isExpressible())
            source.constant = 0;
        if (!dest.isExpressible())
            dest.constant = 0;
    }

    const bool sourceNegative = source.isNegative();
    const bool destNegative = dest.isNegative();
    if (sourceNegative && destNegative) {
        // -(C*Cs) - (C*Cd) clamps to black for any non-negative input, so the
        // result is exactly what a ZERO/ZERO blend produces.
        result.sourceFactor = SDL_GPU_BLENDFACTOR_ZERO;
        result.destinationFactor = SDL_GPU_BLENDFACTOR_ZERO;
        result.operation = SDL_GPU_BLENDOP_ADD;
        return result;
    }

    result.sourceFactor = factorFor(source, alpha.c);
    result.destinationFactor = factorFor(dest, alpha.c);
    if (destNegative)
        result.operation = SDL_GPU_BLENDOP_SUBTRACT;
    else if (sourceNegative)
        result.operation = SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
    else
        result.operation = SDL_GPU_BLENDOP_ADD;

    if (alpha.c == kBlendAlphaFixed &&
        (result.sourceFactor == SDL_GPU_BLENDFACTOR_CONSTANT_COLOR ||
         result.sourceFactor == SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR ||
         result.destinationFactor == SDL_GPU_BLENDFACTOR_CONSTANT_COLOR ||
         result.destinationFactor == SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR)) {
        result.usesConstant = true;
        // FIX is a /128 fraction, so it reaches almost 2. A UNORM target
        // clamps the constant at 1, which is the one place this mapping loses
        // range rather than precision.
        result.constant = static_cast<float>(alpha.fix) / 128.0f;
        if (result.constant > 1.0f)
            result.exact = false;
    }
    return result;
}

SDL_GPUCompareOp gsTranslateDepthCompare(GsDepthTest test, bool enabled) {
    if (!enabled)
        return SDL_GPU_COMPAREOP_ALWAYS;
    switch (test) {
    case kDepthNever:
        return SDL_GPU_COMPAREOP_NEVER;
    case kDepthGEqual:
        return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
    case kDepthGreater:
        return SDL_GPU_COMPAREOP_GREATER;
    case kDepthAlways:
    default:
        return SDL_GPU_COMPAREOP_ALWAYS;
    }
}

size_t GsPipelineKeyHash::operator()(const GsPipelineKey &key) const {
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint64_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    };
    mix(key.colorFormat);
    mix(key.depthFormat);
    mix(static_cast<uint64_t>(key.hasDepth) | (static_cast<uint64_t>(key.depthCompare) << 8u) |
        (static_cast<uint64_t>(key.depthWrite) << 16u) |
        (static_cast<uint64_t>(key.colorWriteMask) << 24u) |
        (static_cast<uint64_t>(key.blendEnabled) << 32u) |
        (static_cast<uint64_t>(key.sourceFactor) << 40u) |
        (static_cast<uint64_t>(key.destinationFactor) << 48u) |
        (static_cast<uint64_t>(key.blendOperation) << 56u));
    mix(key.smooth2d);
    return static_cast<size_t>(hash);
}

SdlGpuDevice::~SdlGpuDevice() {
    destroy();
}

bool SdlGpuDevice::create(std::string &error) {
    SDL_GPUShaderFormat formats = SDL_GPU_SHADERFORMAT_SPIRV;
#ifdef DQ8_GFX_HAS_MSL
    formats |= SDL_GPU_SHADERFORMAT_MSL;
#endif
    m_device = SDL_CreateGPUDevice(formats, false, nullptr);
    if (!m_device) {
        error = std::string("SDL_CreateGPUDevice: ") + SDL_GetError();
        return false;
    }

    for (SDL_GPUTextureFormat candidate : {SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                           SDL_GPU_TEXTUREFORMAT_D24_UNORM,
                                           SDL_GPU_TEXTUREFORMAT_D16_UNORM}) {
        if (SDL_GPUTextureSupportsFormat(m_device, candidate, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) {
            m_depthFormat = candidate;
            break;
        }
    }

    SDL_GPUShaderCreateInfo vertexInfo{};
    vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsDrawVertSpirv);
    vertexInfo.code_size = sizeof(kGsDrawVertSpirv);
    vertexInfo.entrypoint = "main";
    vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    vertexInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
    const bool metal = (SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0;
    if (metal) {
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsDrawVertSpirvMsl);
        vertexInfo.code_size = sizeof(kGsDrawVertSpirvMsl);
        vertexInfo.entrypoint = "main0";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
    }
#endif
    m_vertexShader = SDL_CreateGPUShader(m_device, &vertexInfo);
    if (!m_vertexShader) {
        error = std::string("SDL_CreateGPUShader(vertex): ") + SDL_GetError();
        destroy();
        return false;
    }

    SDL_GPUShaderCreateInfo fragmentInfo{};
    fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsDrawFragSpirv);
    fragmentInfo.code_size = sizeof(kGsDrawFragSpirv);
    fragmentInfo.entrypoint = "main";
    fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = 1u;
    fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
    if (metal) {
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsDrawFragSpirvMsl);
        fragmentInfo.code_size = sizeof(kGsDrawFragSpirvMsl);
        fragmentInfo.entrypoint = "main0";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
#if defined(__aarch64__)
        if (!std::getenv("DQ8_GFX_DISABLE_FRAMEBUFFER_FETCH")) {
            fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsDrawFetchSpirvMsl);
            fragmentInfo.code_size = sizeof(kGsDrawFetchSpirvMsl);
            m_framebufferFetch = true;
        }
#endif
    }
#endif
    m_fragmentShader = SDL_CreateGPUShader(m_device, &fragmentInfo);
    if (!m_fragmentShader) {
        error = std::string("SDL_CreateGPUShader(fragment): ") + SDL_GetError();
        destroy();
        return false;
    }

    if (!m_framebufferFetch) {
        SDL_GPUShaderCreateInfo smoothInfo = fragmentInfo;
        smoothInfo.code = reinterpret_cast<const uint8_t *>(kGsDrawSmooth2dFragSpirv);
        smoothInfo.code_size = sizeof(kGsDrawSmooth2dFragSpirv);
#ifdef DQ8_GFX_HAS_MSL
        if (metal) {
            smoothInfo.code = reinterpret_cast<const uint8_t *>(kGsDrawSmooth2dFragSpirvMsl);
            smoothInfo.code_size = sizeof(kGsDrawSmooth2dFragSpirvMsl);
        }
#endif
        m_smooth2dFragmentShader = SDL_CreateGPUShader(m_device, &smoothInfo);
        if (!m_smooth2dFragmentShader) {
            error = std::string("SDL_CreateGPUShader(smooth2d fragment): ") + SDL_GetError();
            destroy();
            return false;
        }
    }

    SDL_GPUSamplerCreateInfo samplerInfo{};
    samplerInfo.min_filter = SDL_GPU_FILTER_NEAREST;
    samplerInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
    samplerInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    samplerInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    samplerInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    samplerInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    m_sampler = SDL_CreateGPUSampler(m_device, &samplerInfo);
    if (!m_sampler) {
        error = std::string("SDL_CreateGPUSampler: ") + SDL_GetError();
        destroy();
        return false;
    }
    SDL_GPUSamplerCreateInfo linearInfo = samplerInfo;
    linearInfo.min_filter = SDL_GPU_FILTER_LINEAR;
    linearInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
    m_linearSampler = SDL_CreateGPUSampler(m_device, &linearInfo);
    if (!m_linearSampler) {
        error = std::string("SDL_CreateGPUSampler(linear): ") + SDL_GetError();
        destroy();
        return false;
    }
    return true;
}

void SdlGpuDevice::destroy() {
    m_framebufferFetch = false;
    if (!m_device)
        return;
    for (auto &[key, pipeline] : m_pipelines) {
        (void)key;
        if (pipeline)
            SDL_ReleaseGPUGraphicsPipeline(m_device, pipeline);
    }
    m_pipelines.clear();
    if (m_reinterpretPipeline)
        SDL_ReleaseGPUGraphicsPipeline(m_device, m_reinterpretPipeline);
    m_reinterpretPipeline = nullptr;
    if (m_localCopyPipeline)
        SDL_ReleaseGPUGraphicsPipeline(m_device, m_localCopyPipeline);
    m_localCopyPipeline = nullptr;
    if (m_displayPipeline)
        SDL_ReleaseGPUGraphicsPipeline(m_device, m_displayPipeline);
    m_displayPipeline = nullptr;
    if (m_resamplePipeline)
        SDL_ReleaseGPUGraphicsPipeline(m_device, m_resamplePipeline);
    m_resamplePipeline = nullptr;
    releaseIndex8();
    releaseLocalCopy();
    releaseFeedbackBlur();
    if (m_linearSampler)
        SDL_ReleaseGPUSampler(m_device, m_linearSampler);
    if (m_sampler)
        SDL_ReleaseGPUSampler(m_device, m_sampler);
    if (m_smooth2dFragmentShader)
        SDL_ReleaseGPUShader(m_device, m_smooth2dFragmentShader);
    if (m_fragmentShader)
        SDL_ReleaseGPUShader(m_device, m_fragmentShader);
    if (m_vertexShader)
        SDL_ReleaseGPUShader(m_device, m_vertexShader);
    m_linearSampler = nullptr;
    m_sampler = nullptr;
    m_smooth2dFragmentShader = nullptr;
    m_fragmentShader = nullptr;
    m_vertexShader = nullptr;
    SDL_DestroyGPUDevice(m_device);
    m_device = nullptr;
}

std::string SdlGpuDevice::driverName() const {
    if (!m_device)
        return {};
    const char *name = SDL_GetGPUDeviceDriver(m_device);
    return name ? name : std::string{};
}

bool SdlGpuDevice::reinterpretColor(SDL_GPUTexture *source, SDL_GPUTexture *destination,
                                    uint32_t width, uint32_t height, bool destination16, uint32_t scale,
                                    std::string &error, SDL_GPUCommandBuffer *commands) {
    if (!m_device || !source || !destination || width == 0u || height == 0u) {
        error = "reinterpretColor: invalid texture";
        return false;
    }
    if (!m_reinterpretPipeline) {
        SDL_GPUShaderCreateInfo vertexInfo{};
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
        vertexInfo.entrypoint = "main";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
        vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
        SDL_GPUShaderCreateInfo fragmentInfo{};
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretFragSpirv);
        fragmentInfo.code_size = sizeof(kGsReinterpretFragSpirv);
        fragmentInfo.entrypoint = "main";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
        fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
        fragmentInfo.num_samplers = 1u;
        fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
        if ((SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
            vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
            vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
            vertexInfo.entrypoint = "main0";
            vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
            fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretFragSpirvMsl);
            fragmentInfo.code_size = sizeof(kGsReinterpretFragSpirvMsl);
            fragmentInfo.entrypoint = "main0";
            fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        }
#endif
        SDL_GPUShader *vertex = SDL_CreateGPUShader(m_device, &vertexInfo);
        if (!vertex) {
            error = std::string("SDL_CreateGPUShader(reinterpret vertex): ") + SDL_GetError();
            return false;
        }
        SDL_GPUShader *fragment = SDL_CreateGPUShader(m_device, &fragmentInfo);
        if (!fragment) {
            error = std::string("SDL_CreateGPUShader(reinterpret fragment): ") + SDL_GetError();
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
        m_reinterpretPipeline = SDL_CreateGPUGraphicsPipeline(m_device, &info);
        SDL_ReleaseGPUShader(m_device, fragment);
        SDL_ReleaseGPUShader(m_device, vertex);
        if (!m_reinterpretPipeline) {
            error = std::string("SDL_CreateGPUGraphicsPipeline(reinterpret): ") + SDL_GetError();
            return false;
        }
    }

    const bool ownsCommands = commands == nullptr;
    if (ownsCommands) {
        commands = SDL_AcquireGPUCommandBuffer(m_device);
        if (!commands) {
            error = std::string("SDL_AcquireGPUCommandBuffer(reinterpret): ") + SDL_GetError();
            return false;
        }
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = destination;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1u, nullptr);
    if (!pass) {
        error = std::string("SDL_BeginGPURenderPass(reinterpret): ") + SDL_GetError();
        if (ownsCommands)
            SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    SDL_BindGPUGraphicsPipeline(pass, m_reinterpretPipeline);
    scale = std::max(scale, 1u);
    SDL_GPUViewport viewport{0.0f, 0.0f, float(width * scale), float(height * scale), 0.0f, 1.0f};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_GPUTextureSamplerBinding binding{source, m_sampler};
    SDL_BindGPUFragmentSamplers(pass, 0u, &binding, 1u);
    const uint32_t control[4] = {uint32_t(destination16), scale, 0u, 0u};
    SDL_PushGPUFragmentUniformData(commands, 0u, control, sizeof(control));
    SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(pass);
    if (ownsCommands && !SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(reinterpret): ") + SDL_GetError();
        return false;
    }
    return true;
}

bool SdlGpuDevice::localCopy(SDL_GPUTexture *source, SDL_GPUTexture *destination, uint32_t width,
                             uint32_t height, uint32_t scale, const SDL_Rect &box,
                             const std::vector<uint32_t> &mapping, std::string &error,
                             SDL_GPUCommandBuffer *commands, uint32_t sourceScale) {
    if (box.w <= 0 || box.h <= 0 || mapping.size() != size_t(box.w) * size_t(box.h) * 4u) {
        error = "localCopy: mapping does not match its box";
        return false;
    }
    if (!m_localCopyPipeline) {
        SDL_GPUShaderCreateInfo vertexInfo{};
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
        vertexInfo.entrypoint = "main";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
        vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
        SDL_GPUShaderCreateInfo fragmentInfo{};
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsLocalCopyFragSpirv);
        fragmentInfo.code_size = sizeof(kGsLocalCopyFragSpirv);
        fragmentInfo.entrypoint = "main";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
        fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
        fragmentInfo.num_samplers = 3u;
        fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
        if ((SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
            vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
            vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
            vertexInfo.entrypoint = "main0";
            vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
            fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsLocalCopyFragSpirvMsl);
            fragmentInfo.code_size = sizeof(kGsLocalCopyFragSpirvMsl);
            fragmentInfo.entrypoint = "main0";
            fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        }
#endif
        SDL_GPUShader *vertex = SDL_CreateGPUShader(m_device, &vertexInfo);
        if (!vertex) {
            error = std::string("SDL_CreateGPUShader(local copy vertex): ") + SDL_GetError();
            return false;
        }
        SDL_GPUShader *fragment = SDL_CreateGPUShader(m_device, &fragmentInfo);
        if (!fragment) {
            error = std::string("SDL_CreateGPUShader(local copy fragment): ") + SDL_GetError();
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
        m_localCopyPipeline = SDL_CreateGPUGraphicsPipeline(m_device, &info);
        SDL_ReleaseGPUShader(m_device, fragment);
        SDL_ReleaseGPUShader(m_device, vertex);
        if (!m_localCopyPipeline) {
            error = std::string("SDL_CreateGPUGraphicsPipeline(local copy): ") + SDL_GetError();
            return false;
        }
    }

    scale = std::max(scale, 1u);
    if (!reserveLocalCopy(width * scale, height * scale, static_cast<uint32_t>(box.w),
                          static_cast<uint32_t>(box.h), error))
        return false;
    const auto fail = [&](const char *what) {
        error = std::string(what) + ": " + SDL_GetError();
        return false;
    };
    // Cycled: a copy the GPU has not finished keeps the old contents.
    void *mapped = SDL_MapGPUTransferBuffer(m_device, m_localCopyUpload, true);
    if (!mapped)
        return fail("SDL_MapGPUTransferBuffer(local copy)");
    std::memcpy(mapped, mapping.data(), mapping.size() * sizeof(uint32_t));
    SDL_UnmapGPUTransferBuffer(m_device, m_localCopyUpload);

    const bool ownsCommands = commands == nullptr;
    if (ownsCommands) {
        commands = SDL_AcquireGPUCommandBuffer(m_device);
        if (!commands)
            return fail("SDL_AcquireGPUCommandBuffer(local copy)");
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        if (ownsCommands)
            SDL_CancelGPUCommandBuffer(commands);
        return fail("SDL_BeginGPUCopyPass(local copy)");
    }
    SDL_GPUTextureLocation from{};
    from.texture = destination;
    SDL_GPUTextureLocation to{};
    to.texture = m_localCopySnapshot;
    if (source != destination) {
        from.x = static_cast<uint32_t>(box.x) * scale;
        from.y = static_cast<uint32_t>(box.y) * scale;
        to.x = from.x;
        to.y = from.y;
        SDL_CopyGPUTextureToTexture(copy, &from, &to,
                                    static_cast<uint32_t>(box.w) * scale,
                                    static_cast<uint32_t>(box.h) * scale, 1u, false);
    } else {
        SDL_CopyGPUTextureToTexture(copy, &from, &to, width * scale, height * scale, 1u, false);
    }
    const SDL_GPUTextureTransferInfo mappingFrom{m_localCopyUpload, 0u, static_cast<uint32_t>(box.w),
                                                 static_cast<uint32_t>(box.h)};
    SDL_GPUTextureRegion mappingTo{};
    mappingTo.texture = m_localCopyMapping;
    mappingTo.w = static_cast<uint32_t>(box.w);
    mappingTo.h = static_cast<uint32_t>(box.h);
    mappingTo.d = 1u;
    SDL_UploadToGPUTexture(copy, &mappingFrom, &mappingTo, false);
    SDL_EndGPUCopyPass(copy);

    SDL_GPUColorTargetInfo target{};
    target.texture = destination;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1u, nullptr);
    if (!pass) {
        if (ownsCommands)
            SDL_CancelGPUCommandBuffer(commands);
        return fail("SDL_BeginGPURenderPass(local copy)");
    }
    SDL_BindGPUGraphicsPipeline(pass, m_localCopyPipeline);
    const SDL_GPUViewport viewport{float(box.x * int(scale)), float(box.y * int(scale)),
                                   float(box.w * int(scale)), float(box.h * int(scale)), 0.0f, 1.0f};
    SDL_SetGPUViewport(pass, &viewport);
    const SDL_Rect scissor{box.x * int(scale), box.y * int(scale), box.w * int(scale), box.h * int(scale)};
    SDL_SetGPUScissor(pass, &scissor);
    const SDL_GPUTextureSamplerBinding bindings[3] = {
        {source == destination ? m_localCopySnapshot : source, m_sampler},
        {m_localCopySnapshot, m_sampler},
        {m_localCopyMapping, m_sampler},
    };
    SDL_BindGPUFragmentSamplers(pass, 0u, bindings, 3u);
    const uint32_t control[4] = {scale, static_cast<uint32_t>(box.x), static_cast<uint32_t>(box.y), sourceScale};
    SDL_PushGPUFragmentUniformData(commands, 0u, control, sizeof(control));
    SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(pass);
    if (ownsCommands && !SDL_SubmitGPUCommandBuffer(commands))
        return fail("SDL_SubmitGPUCommandBuffer(local copy)");
    return true;
}

bool SdlGpuDevice::reserveLocalCopy(uint32_t snapshotWidth, uint32_t snapshotHeight, uint32_t mappingWidth,
                                    uint32_t mappingHeight, std::string &error) {
    // Larger than a copy needs is fine: the shader fetches the snapshot at the
    // destination's own coordinates and the mapping at box-relative ones.
    if (m_localCopySnapshot &&
        (snapshotWidth > m_localCopySnapshotWidth || snapshotHeight > m_localCopySnapshotHeight)) {
        SDL_ReleaseGPUTexture(m_device, m_localCopySnapshot);
        m_localCopySnapshot = nullptr;
    }
    if (!m_localCopySnapshot) {
        m_localCopySnapshotWidth = std::max(snapshotWidth, m_localCopySnapshotWidth);
        m_localCopySnapshotHeight = std::max(snapshotHeight, m_localCopySnapshotHeight);
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = m_localCopySnapshotWidth;
        info.height = m_localCopySnapshotHeight;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        m_localCopySnapshot = SDL_CreateGPUTexture(m_device, &info);
        if (!m_localCopySnapshot) {
            error = std::string("SDL_CreateGPUTexture(local copy snapshot): ") + SDL_GetError();
            return false;
        }
    }
    if (m_localCopyMapping &&
        (mappingWidth > m_localCopyMappingWidth || mappingHeight > m_localCopyMappingHeight)) {
        SDL_ReleaseGPUTexture(m_device, m_localCopyMapping);
        SDL_ReleaseGPUTransferBuffer(m_device, m_localCopyUpload);
        m_localCopyMapping = nullptr;
        m_localCopyUpload = nullptr;
    }
    if (!m_localCopyMapping) {
        m_localCopyMappingWidth = std::max(mappingWidth, m_localCopyMappingWidth);
        m_localCopyMappingHeight = std::max(mappingHeight, m_localCopyMappingHeight);
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_UINT;
        info.width = m_localCopyMappingWidth;
        info.height = m_localCopyMappingHeight;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        m_localCopyMapping = SDL_CreateGPUTexture(m_device, &info);
        SDL_GPUTransferBufferCreateInfo upload{};
        upload.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        upload.size = m_localCopyMappingWidth * m_localCopyMappingHeight * 4u * sizeof(uint32_t);
        m_localCopyUpload = SDL_CreateGPUTransferBuffer(m_device, &upload);
        if (!m_localCopyMapping || !m_localCopyUpload) {
            error = std::string("SDL_CreateGPU*(local copy mapping): ") + SDL_GetError();
            releaseLocalCopy();
            return false;
        }
    }
    return true;
}

void SdlGpuDevice::releaseLocalCopy() {
    if (m_localCopySnapshot)
        SDL_ReleaseGPUTexture(m_device, m_localCopySnapshot);
    if (m_localCopyMapping)
        SDL_ReleaseGPUTexture(m_device, m_localCopyMapping);
    if (m_localCopyUpload)
        SDL_ReleaseGPUTransferBuffer(m_device, m_localCopyUpload);
    m_localCopySnapshot = m_localCopyMapping = nullptr;
    m_localCopyUpload = nullptr;
    m_localCopySnapshotWidth = m_localCopySnapshotHeight = 0u;
    m_localCopyMappingWidth = m_localCopyMappingHeight = 0u;
}

void SdlGpuDevice::releaseFeedbackBlur() {
    if (m_feedbackBlurPipeline && m_device)
        SDL_ReleaseGPUGraphicsPipeline(m_device, m_feedbackBlurPipeline);
    if (m_feedbackBlurPingPong && m_device)
        SDL_ReleaseGPUTexture(m_device, m_feedbackBlurPingPong);
    m_feedbackBlurPipeline = nullptr;
    m_feedbackBlurPingPong = nullptr;
    m_feedbackBlurWidth = 0u;
    m_feedbackBlurHeight = 0u;
}

bool SdlGpuDevice::runFeedbackBlurChain(SDL_GPUCommandBuffer *commands,
                                        SDL_GPUTexture *surfaceTexture,
                                        uint32_t width, uint32_t height, uint32_t scale,
                                        bool tcc, bool fst,
                                        const GsFeedbackBlurPass *passes, size_t passCount,
                                        uint32_t &outPassesRecorded, std::string &error) {
    outPassesRecorded = 0u;
    if (!m_device || !commands || !surfaceTexture || !passes || passCount == 0u ||
        width == 0u || height == 0u) {
        error = "runFeedbackBlurChain: invalid arguments";
        return false;
    }

    if (!m_feedbackBlurPipeline) {
        SDL_GPUShaderCreateInfo vertexInfo{};
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
        vertexInfo.entrypoint = "main";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
        vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
        SDL_GPUShaderCreateInfo fragmentInfo{};
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsFeedbackBlurFragSpirv);
        fragmentInfo.code_size = sizeof(kGsFeedbackBlurFragSpirv);
        fragmentInfo.entrypoint = "main";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
        fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
        fragmentInfo.num_samplers = 1u;
        fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
        if ((SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
            vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
            vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
            vertexInfo.entrypoint = "main0";
            vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
            fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsFeedbackBlurFragSpirvMsl);
            fragmentInfo.code_size = sizeof(kGsFeedbackBlurFragSpirvMsl);
            fragmentInfo.entrypoint = "main0";
            fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        }
#endif
        SDL_GPUShader *vertex = SDL_CreateGPUShader(m_device, &vertexInfo);
        if (!vertex) {
            error = std::string("SDL_CreateGPUShader(feedback blur vertex): ") + SDL_GetError();
            return false;
        }
        SDL_GPUShader *fragment = SDL_CreateGPUShader(m_device, &fragmentInfo);
        if (!fragment) {
            error = std::string("SDL_CreateGPUShader(feedback blur fragment): ") + SDL_GetError();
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
        m_feedbackBlurPipeline = SDL_CreateGPUGraphicsPipeline(m_device, &info);
        SDL_ReleaseGPUShader(m_device, fragment);
        SDL_ReleaseGPUShader(m_device, vertex);
        if (!m_feedbackBlurPipeline) {
            error = std::string("SDL_CreateGPUGraphicsPipeline(feedback blur): ") + SDL_GetError();
            return false;
        }
    }

    scale = std::max(scale, 1u);
    const uint32_t physW = width * scale;
    const uint32_t physH = height * scale;
    if (!m_feedbackBlurPingPong || m_feedbackBlurWidth != physW || m_feedbackBlurHeight != physH) {
        if (m_feedbackBlurPingPong)
            SDL_ReleaseGPUTexture(m_device, m_feedbackBlurPingPong);
        m_feedbackBlurPingPong = nullptr;
        m_feedbackBlurWidth = 0u;
        m_feedbackBlurHeight = 0u;
        SDL_GPUTextureCreateInfo texInfo{};
        texInfo.type = SDL_GPU_TEXTURETYPE_2D;
        texInfo.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        texInfo.width = physW;
        texInfo.height = physH;
        texInfo.layer_count_or_depth = 1u;
        texInfo.num_levels = 1u;
        texInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
        texInfo.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        m_feedbackBlurPingPong = SDL_CreateGPUTexture(m_device, &texInfo);
        if (!m_feedbackBlurPingPong) {
            error = std::string("SDL_CreateGPUTexture(feedback blur): ") + SDL_GetError();
            return false;
        }
        m_feedbackBlurWidth = physW;
        m_feedbackBlurHeight = physH;
    }

    struct BlurUniforms {
        float targetInfo[4];
        uint32_t flags[4];
        float affine[4][4];
        float rect[4][4];
        float weight[4][4];
    };
    static_assert(sizeof(BlurUniforms) == 224u, "BlurUniforms must match gs_feedback_blur.frag");

    // Partition passCount into K chunks of <= 2 passes so gs_feedback_blur.frag
    // never recurses to depth 3/4 (which costs 8/16 texture fetches per pixel
    // instead of 2 per pass). For passCount >= 2, choose an even K so the final
    // pass writes directly back into surfaceTexture without an extra copy pass.
    const size_t chunkCount = (passCount == 1u) ? 1u : 2u * ((passCount + 3u) / 4u);
    const size_t baseChunk = passCount / chunkCount;
    const size_t extraChunks = passCount % chunkCount;

    SDL_GPUTexture *curSrc = surfaceTexture;
    SDL_GPUTexture *curDst = m_feedbackBlurPingPong;
    const SDL_GPUViewport viewport{0.0f, 0.0f, float(physW), float(physH), 0.0f, 1.0f};
    const SDL_Rect scissor{0, 0, int(physW), int(physH)};

    size_t offset = 0u;
    for (size_t chunkIdx = 0u; chunkIdx < chunkCount; ++chunkIdx) {
        const size_t count = baseChunk + (chunkIdx < extraChunks ? 1u : 0u);
        BlurUniforms u{};
        u.targetInfo[0] = static_cast<float>(width);
        u.targetInfo[1] = static_cast<float>(height);
        u.targetInfo[2] = static_cast<float>(scale);
        u.targetInfo[3] = 0.5f / static_cast<float>(scale);
        u.flags[0] = static_cast<uint32_t>(count);
        u.flags[1] = tcc ? 1u : 0u;
        u.flags[2] = fst ? 1u : 0u;
        u.flags[3] = 0u;
        for (size_t k = 0u; k < count; ++k) {
            const GsFeedbackBlurPass &p = passes[offset + k];
            u.affine[k][0] = p.scaleX;
            u.affine[k][1] = p.scaleY;
            u.affine[k][2] = p.offsetX;
            u.affine[k][3] = p.offsetY;
            u.rect[k][0] = p.x0;
            u.rect[k][1] = p.y0;
            u.rect[k][2] = p.x1;
            u.rect[k][3] = p.y1;
            u.weight[k][0] = p.r;
            u.weight[k][1] = p.g;
            u.weight[k][2] = p.b;
            u.weight[k][3] = p.a;
        }
        offset += count;

        SDL_GPUColorTargetInfo colorTarget{};
        colorTarget.texture = curDst;
        colorTarget.load_op = SDL_GPU_LOADOP_DONT_CARE;
        colorTarget.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &colorTarget, 1u, nullptr);
        if (!pass) {
            error = std::string("SDL_BeginGPURenderPass(feedback blur): ") + SDL_GetError();
            return false;
        }
        SDL_BindGPUGraphicsPipeline(pass, m_feedbackBlurPipeline);
        SDL_SetGPUViewport(pass, &viewport);
        SDL_SetGPUScissor(pass, &scissor);
        const SDL_GPUTextureSamplerBinding binding{curSrc, m_linearSampler};
        SDL_BindGPUFragmentSamplers(pass, 0u, &binding, 1u);
        SDL_PushGPUFragmentUniformData(commands, 0u, &u, sizeof(u));
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
        ++outPassesRecorded;
        std::swap(curSrc, curDst);
    }

    if (curSrc != surfaceTexture) {
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            error = std::string("SDL_BeginGPUCopyPass(feedback blur): ") + SDL_GetError();
            return false;
        }
        SDL_GPUTextureLocation from{};
        from.texture = curSrc;
        SDL_GPUTextureLocation to{};
        to.texture = surfaceTexture;
        SDL_CopyGPUTextureToTexture(copy, &from, &to, physW, physH, 1u, false);
        SDL_EndGPUCopyPass(copy);
    }
    return true;
}

bool SdlGpuDevice::createIndex8(std::string &error) {
    SDL_GPUShaderCreateInfo vertexInfo{};
    vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
    vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
    vertexInfo.entrypoint = "main";
    vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    SDL_GPUShaderCreateInfo fragmentInfo{};
    fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsIndex8FragSpirv);
    fragmentInfo.code_size = sizeof(kGsIndex8FragSpirv);
    fragmentInfo.entrypoint = "main";
    fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = 3u;
    fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
    if ((SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
        vertexInfo.entrypoint = "main0";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(kGsIndex8FragSpirvMsl);
        fragmentInfo.code_size = sizeof(kGsIndex8FragSpirvMsl);
        fragmentInfo.entrypoint = "main0";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
    }
#endif
    SDL_GPUShader *vertex = SDL_CreateGPUShader(m_device, &vertexInfo);
    if (!vertex) {
        error = std::string("SDL_CreateGPUShader(index8 vertex): ") + SDL_GetError();
        return false;
    }
    SDL_GPUShader *fragment = SDL_CreateGPUShader(m_device, &fragmentInfo);
    if (!fragment) {
        error = std::string("SDL_CreateGPUShader(index8 fragment): ") + SDL_GetError();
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
    m_index8Pipeline = SDL_CreateGPUGraphicsPipeline(m_device, &info);
    SDL_ReleaseGPUShader(m_device, fragment);
    SDL_ReleaseGPUShader(m_device, vertex);
    // Failing part-way leaves nothing behind, so the next texture tries again.
    const auto fail = [&](const char *what) {
        error = std::string(what) + ": " + SDL_GetError();
        releaseIndex8();
        return false;
    };
    if (!m_index8Pipeline)
        return fail("SDL_CreateGPUGraphicsPipeline(index8)");

    SDL_GPUTextureCreateInfo texture{};
    texture.type = SDL_GPU_TEXTURETYPE_2D;
    texture.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    texture.layer_count_or_depth = 1u;
    texture.num_levels = 1u;
    texture.sample_count = SDL_GPU_SAMPLECOUNT_1;
    texture.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texture.width = 256u;
    texture.height = 1u;
    m_index8Palette = SDL_CreateGPUTexture(m_device, &texture);
    texture.width = 128u;
    texture.height = 64u;
    m_index8Placement = SDL_CreateGPUTexture(m_device, &texture);
    SDL_GPUTransferBufferCreateInfo buffer{};
    buffer.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    buffer.size = 128u * 64u * 4u;
    m_index8Upload = SDL_CreateGPUTransferBuffer(m_device, &buffer);
    if (!m_index8Palette || !m_index8Placement || !m_index8Upload)
        return fail("SDL_CreateGPU*(index8 resources)");
    m_index8UploadCapacity = buffer.size;
    m_index8UploadCursor = 0u;
    m_lastIndex8PaletteValid = false;

    // Where each byte of a PSMT8 page lives in the same page read as CT32.
    std::array<uint16_t, 2048> wordPixel{};
    for (uint32_t y = 0u; y < 32u; ++y)
        for (uint32_t x = 0u; x < 64u; ++x)
            wordPixel[GSPSMCT32::addrPSMCT32(0u, 1u, x, y) >> 2u] = static_cast<uint16_t>(x | (y << 8u));
    auto *mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(m_device, m_index8Upload, false));
    if (!mapped)
        return fail("SDL_MapGPUTransferBuffer(index8 placement)");
    for (uint32_t y = 0u; y < 64u; ++y) {
        for (uint32_t x = 0u; x < 128u; ++x) {
            const uint32_t address = GSPSMT8::addrPSMT8(0u, 2u, x, y);
            const uint16_t pixel = wordPixel[address >> 2u];
            uint8_t *out = mapped + (y * 128u + x) * 4u;
            out[0] = static_cast<uint8_t>(pixel & 0xffu);
            out[1] = static_cast<uint8_t>(pixel >> 8u);
            out[2] = static_cast<uint8_t>(address & 3u);
            out[3] = 0u;
        }
    }
    SDL_UnmapGPUTransferBuffer(m_device, m_index8Upload);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device);
    if (!commands)
        return fail("SDL_AcquireGPUCommandBuffer(index8 placement)");
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        SDL_CancelGPUCommandBuffer(commands);
        return fail("SDL_BeginGPUCopyPass(index8 placement)");
    }
    const SDL_GPUTextureTransferInfo from{m_index8Upload, 0u, 128u, 64u};
    SDL_GPUTextureRegion to{};
    to.texture = m_index8Placement;
    to.w = 128u;
    to.h = 64u;
    to.d = 1u;
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    if (!SDL_SubmitGPUCommandBuffer(commands))
        return fail("SDL_SubmitGPUCommandBuffer(index8 placement)");
    return true;
}

void SdlGpuDevice::releaseIndex8() {
    if (m_index8Pipeline)
        SDL_ReleaseGPUGraphicsPipeline(m_device, m_index8Pipeline);
    if (m_index8Palette)
        SDL_ReleaseGPUTexture(m_device, m_index8Palette);
    if (m_index8Placement)
        SDL_ReleaseGPUTexture(m_device, m_index8Placement);
    if (m_index8Upload)
        SDL_ReleaseGPUTransferBuffer(m_device, m_index8Upload);
    m_index8Pipeline = nullptr;
    m_index8Palette = m_index8Placement = nullptr;
    m_index8Upload = nullptr;
    m_index8UploadCapacity = 0u;
    m_index8UploadCursor = 0u;
    m_lastIndex8PaletteValid = false;
}

bool SdlGpuDevice::recordExpandIndexed8Batch(SDL_GPUCommandBuffer *commands, const Index8Expand *items,
                                             size_t count, std::string &error) {
    if (count == 0u)
        return true;
    if (!m_index8Pipeline && !createIndex8(error))
        return false;

    const size_t requiredBytes = count * 256u * sizeof(uint32_t);
    if (m_index8UploadCapacity < requiredBytes) {
        if (m_index8Upload)
            SDL_ReleaseGPUTransferBuffer(m_device, m_index8Upload);
        m_index8Upload = nullptr;
        m_index8UploadCapacity = 0u;
        m_index8UploadCursor = 0u;
        size_t capacity = std::max<size_t>(requiredBytes, 256u * 1024u);
        capacity = (capacity + 0xffffu) & ~size_t(0xffffu);
        SDL_GPUTransferBufferCreateInfo buffer{};
        buffer.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        buffer.size = static_cast<uint32_t>(capacity);
        m_index8Upload = SDL_CreateGPUTransferBuffer(m_device, &buffer);
        if (!m_index8Upload) {
            error = std::string("SDL_CreateGPUTransferBuffer(index8 batch): ") + SDL_GetError();
            return false;
        }
        m_index8UploadCapacity = buffer.size;
    }

    const uint32_t req32 = static_cast<uint32_t>(requiredBytes);
    if (m_index8UploadCursor + req32 > m_index8UploadCapacity)
        m_index8UploadCursor = 0u;
    const uint32_t baseOffset = m_index8UploadCursor;
    const bool cycle = (baseOffset == 0u);
    auto *mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(m_device, m_index8Upload, cycle));
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(index8 palette): ") + SDL_GetError();
        return false;
    }
    for (size_t i = 0u; i < count; ++i)
        std::memcpy(mapped + baseOffset + i * (256u * 4u), items[i].palette.data(), 256u * 4u);
    SDL_UnmapGPUTransferBuffer(m_device, m_index8Upload);
    m_index8UploadCursor = baseOffset + req32;

    for (size_t i = 0u; i < count; ++i) {
        const Index8Expand &item = items[i];
        if (!m_lastIndex8PaletteValid ||
            std::memcmp(m_lastIndex8Palette.data(), item.palette.data(), 256u * 4u) != 0) {
            SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
            if (!copy) {
                error = std::string("SDL_BeginGPUCopyPass(index8 palette): ") + SDL_GetError();
                return false;
            }
            const SDL_GPUTextureTransferInfo from{
                m_index8Upload, baseOffset + static_cast<uint32_t>(i * 256u * 4u), 256u, 1u};
            SDL_GPUTextureRegion to{};
            to.texture = m_index8Palette;
            to.w = 256u;
            to.h = 1u;
            to.d = 1u;
            SDL_UploadToGPUTexture(copy, &from, &to, true);
            SDL_EndGPUCopyPass(copy);
            m_lastIndex8Palette = item.palette;
            m_lastIndex8PaletteValid = true;
        }

        const bool whole = item.region.x == 0 && item.region.y == 0 &&
                           uint32_t(item.region.w) >= item.width &&
                           uint32_t(item.region.h) >= item.height;
        SDL_GPUColorTargetInfo colorTarget{};
        colorTarget.texture = item.destination;
        colorTarget.load_op = whole ? SDL_GPU_LOADOP_DONT_CARE : SDL_GPU_LOADOP_LOAD;
        colorTarget.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &colorTarget, 1u, nullptr);
        if (!pass) {
            error = std::string("SDL_BeginGPURenderPass(index8): ") + SDL_GetError();
            return false;
        }
        SDL_BindGPUGraphicsPipeline(pass, m_index8Pipeline);
        const SDL_GPUViewport viewport{0.0f, 0.0f, float(item.width), float(item.height), 0.0f, 1.0f};
        SDL_SetGPUViewport(pass, &viewport);
        SDL_SetGPUScissor(pass, &item.region);
        const SDL_GPUTextureSamplerBinding bindings[3] = {
            {item.target, m_sampler}, {m_index8Palette, m_sampler}, {m_index8Placement, m_sampler}};
        SDL_BindGPUFragmentSamplers(pass, 0u, bindings, 3u);
        SDL_PushGPUFragmentUniformData(commands, 0u, item.pages.data(), sizeof(uint32_t) * item.pages.size());
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
    }
    return true;
}

bool SdlGpuDevice::expandIndexed8(SDL_GPUTexture *target, const uint32_t *palette,
                                  SDL_GPUTexture *destination, uint32_t width, uint32_t height,
                                  const SDL_Rect &region, const std::array<uint32_t, 4> &pages,
                                  std::string &error) {
    Index8Expand item{};
    item.target = target;
    item.destination = destination;
    item.width = width;
    item.height = height;
    item.region = region;
    item.pages = pages;
    std::memcpy(item.palette.data(), palette, sizeof(item.palette));

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(index8): ") + SDL_GetError();
        return false;
    }
    if (!recordExpandIndexed8Batch(commands, &item, 1u, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(index8): ") + SDL_GetError();
        return false;
    }
    return true;
}

SDL_GPUGraphicsPipeline *SdlGpuDevice::pipeline(const GsPipelineKey &key, std::string &error) {
    if (!m_device)
        return nullptr;
    if (auto found = m_pipelines.find(key); found != m_pipelines.end())
        return found->second;

    static constexpr std::array<SDL_GPUVertexAttribute, 5> kAttributes{{
        {0u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GsGpuVertex, x)},
        {1u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GsGpuVertex, z)},
        {2u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GsGpuVertex, s)},
        {3u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GsGpuVertex, r)},
        // fog, texelMin, texelMax: contiguous in GsGpuVertex.
        {4u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(GsGpuVertex, fog)},
    }};
    const SDL_GPUVertexBufferDescription bufferDescription{
        0u, sizeof(GsGpuVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0u};

    SDL_GPUColorTargetBlendState blend{};
    blend.enable_blend = key.blendEnabled != 0u;
    blend.src_color_blendfactor = static_cast<SDL_GPUBlendFactor>(key.sourceFactor);
    blend.dst_color_blendfactor = static_cast<SDL_GPUBlendFactor>(key.destinationFactor);
    blend.color_blend_op = static_cast<SDL_GPUBlendOp>(key.blendOperation);
    // GS ALPHA blends RGB only; the source alpha is stored unchanged.
    blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    blend.color_write_mask = key.colorWriteMask;
    blend.enable_color_write_mask = true;

    SDL_GPUColorTargetDescription colorTarget{};
    colorTarget.format = static_cast<SDL_GPUTextureFormat>(key.colorFormat);
    colorTarget.blend_state = blend;

    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = m_vertexShader;
    info.fragment_shader =
        (key.smooth2d != 0u && m_smooth2dFragmentShader != nullptr)
            ? m_smooth2dFragmentShader
            : m_fragmentShader;
    info.vertex_input_state.vertex_buffer_descriptions = &bufferDescription;
    info.vertex_input_state.num_vertex_buffers = 1u;
    info.vertex_input_state.vertex_attributes = kAttributes.data();
    info.vertex_input_state.num_vertex_attributes =
        static_cast<uint32_t>(kAttributes.size());
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    // The GS has no backface culling; every primitive it is given is drawn.
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.depth_stencil_state.compare_op = static_cast<SDL_GPUCompareOp>(key.depthCompare);
    info.depth_stencil_state.enable_depth_test = key.hasDepth != 0u;
    info.depth_stencil_state.enable_depth_write = key.hasDepth != 0u && key.depthWrite != 0u;
    info.target_info.color_target_descriptions = &colorTarget;
    info.target_info.num_color_targets = 1u;
    info.target_info.has_depth_stencil_target = key.hasDepth != 0u;
    info.target_info.depth_stencil_format = static_cast<SDL_GPUTextureFormat>(key.depthFormat);

    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(m_device, &info);
    if (!pipeline) {
        error = std::string("SDL_CreateGPUGraphicsPipeline: ") + SDL_GetError();
        return nullptr;
    }
    m_pipelines.emplace(key, pipeline);
    return pipeline;
}

bool SdlGpuDevice::downloadTexture(SDL_GPUTexture *texture, uint32_t width, uint32_t height,
                                    std::vector<uint8_t> &out, std::string &error) const {
    SDL_GPUDevice *device = m_device;
    if (!device || !texture) {
        error = "render target has no texture to download";
        return false;
    }
    const size_t bytes = static_cast<size_t>(width) * height * 4u;
    out.resize(bytes);

    SDL_GPUTransferBufferCreateInfo transferInfo{};
    transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    transferInfo.size = static_cast<uint32_t>(bytes);
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    if (!download) {
        error = std::string("SDL_CreateGPUTransferBuffer(download): ") + SDL_GetError();
        return false;
    }

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(download): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, download);
        return false;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(download): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        SDL_ReleaseGPUTransferBuffer(device, download);
        return false;
    }
    SDL_GPUTextureRegion region{};
    region.texture = texture;
    region.w = width;
    region.h = height;
    region.d = 1u;
    SDL_GPUTextureTransferInfo destination{};
    destination.transfer_buffer = download;
    destination.pixels_per_row = width;
    destination.rows_per_layer = height;
    SDL_DownloadFromGPUTexture(copy, &region, &destination);
    SDL_EndGPUCopyPass(copy);

    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence) {
        error = std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(download): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, download);
        return false;
    }
    SDL_GPUFence *fences[] = {fence};
    const bool waited = SDL_WaitForGPUFences(device, true, fences, 1u);
    SDL_ReleaseGPUFence(device, fence);
    if (!waited) {
        error = std::string("SDL_WaitForGPUFences(download): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, download);
        return false;
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, download, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(download): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, download);
        return false;
    }
    std::memcpy(out.data(), mapped, bytes);
    SDL_UnmapGPUTransferBuffer(device, download);
    SDL_ReleaseGPUTransferBuffer(device, download);
    return true;
}

} // namespace dq8::gfx
