#include "gfx/backends/sdlgpu/sdlgpu_device.h"

#include "gfx/gs/gs_blocks.h"
#include "runtime/gs/gs_types.h"

#include "gs_display.frag.spv.h"
#include "gs_draw.frag.spv.h"
#include "gs_draw.vert.spv.h"
#include "gs_index.frag.spv.h"
#include "gs_local_copy.frag.spv.h"
#include "gs_reinterpret.frag.spv.h"
#include "gs_reinterpret.vert.spv.h"
#ifdef DQ8_GFX_HAS_MSL
#include "gs_display.frag.msl.h"
#include "gs_draw.frag.msl.h"
#include "gs_draw.frag.fetch.msl.h"
#include "gs_draw.vert.msl.h"
#include "gs_index.frag.msl.h"
#include "gs_local_copy.frag.msl.h"
#include "gs_reinterpret.frag.msl.h"
#include "gs_reinterpret.vert.msl.h"
#endif

#include <algorithm>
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

// One shader in both forms the build embeds; `create` picks the device's.
struct SdlGpuDevice::ShaderCode {
    const void *spirv;
    size_t spirvBytes;
    const void *msl = nullptr;
    size_t mslBytes = 0u;
};

#ifdef DQ8_GFX_HAS_MSL
#define DQ8_SHADER(symbol) \
    SdlGpuDevice::ShaderCode { symbol, sizeof(symbol), symbol##Msl, sizeof(symbol##Msl) }
#else
#define DQ8_SHADER(symbol) \
    SdlGpuDevice::ShaderCode { symbol, sizeof(symbol) }
#endif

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
    return static_cast<size_t>(hash);
}

SdlGpuDevice::~SdlGpuDevice() {
    destroy();
}

SDL_GPUShader *SdlGpuDevice::createShader(const ShaderCode &code, SDL_GPUShaderStage stage,
                                          uint32_t samplers, uint32_t uniformBuffers,
                                          std::string &error) const {
    SDL_GPUShaderCreateInfo info{};
    info.stage = stage;
    info.num_samplers = samplers;
    info.num_uniform_buffers = uniformBuffers;
    if (code.msl && (SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
        info.code = static_cast<const uint8_t *>(code.msl);
        info.code_size = code.mslBytes;
        info.entrypoint = "main0";
        info.format = SDL_GPU_SHADERFORMAT_MSL;
    } else {
        info.code = static_cast<const uint8_t *>(code.spirv);
        info.code_size = code.spirvBytes;
        info.entrypoint = "main";
        info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    }
    SDL_GPUShader *shader = SDL_CreateGPUShader(m_device, &info);
    if (!shader)
        error = std::string("SDL_CreateGPUShader: ") + SDL_GetError();
    return shader;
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
    m_queue = std::make_unique<SdlGpuQueue>(m_device);

    for (SDL_GPUTextureFormat candidate : {SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                           SDL_GPU_TEXTUREFORMAT_D24_UNORM,
                                           SDL_GPU_TEXTUREFORMAT_D16_UNORM}) {
        if (SDL_GPUTextureSupportsFormat(m_device, candidate, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) {
            m_depthFormat = candidate;
            break;
        }
    }

    ShaderCode fragment = DQ8_SHADER(kGsDrawFragSpirv);
#if defined(DQ8_GFX_HAS_MSL) && defined(__aarch64__)
    if ((SDL_GetGPUShaderFormats(m_device) & SDL_GPU_SHADERFORMAT_MSL) != 0 &&
        !std::getenv("DQ8_GFX_DISABLE_FRAMEBUFFER_FETCH")) {
        fragment.msl = kGsDrawFetchSpirvMsl;
        fragment.mslBytes = sizeof(kGsDrawFetchSpirvMsl);
        m_framebufferFetch = true;
    }
#endif
    m_vertexShader = createShader(DQ8_SHADER(kGsDrawVertSpirv), SDL_GPU_SHADERSTAGE_VERTEX, 0u, 1u, error);
    m_fragmentShader = m_vertexShader
        ? createShader(fragment, SDL_GPU_SHADERSTAGE_FRAGMENT, 1u, 1u, error) : nullptr;
    if (!m_fragmentShader) {
        destroy();
        return false;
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
    return true;
}

void SdlGpuDevice::destroy() {
    m_framebufferFetch = false;
    if (!m_device)
        return;
    m_queue.reset();
    for (auto &[key, pipeline] : m_pipelines)
        SDL_ReleaseGPUGraphicsPipeline(m_device, pipeline);
    m_pipelines.clear();
    for (auto &pipelines : m_screenPipelines) {
        for (SDL_GPUGraphicsPipeline *pipeline : pipelines)
            if (pipeline)
                SDL_ReleaseGPUGraphicsPipeline(m_device, pipeline);
        pipelines.fill(nullptr);
    }
    for (auto &[psm, texture] : m_placements)
        SDL_ReleaseGPUTexture(m_device, texture);
    m_placements.clear();
    if (m_sampler)
        SDL_ReleaseGPUSampler(m_device, m_sampler);
    if (m_fragmentShader)
        SDL_ReleaseGPUShader(m_device, m_fragmentShader);
    if (m_vertexShader)
        SDL_ReleaseGPUShader(m_device, m_vertexShader);
    m_sampler = nullptr;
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

size_t SdlGpuDevice::pipelineCount() const {
    const std::lock_guard lock(m_cacheMutex);
    size_t count = m_pipelines.size();
    for (const auto &pipelines : m_screenPipelines)
        count += pipelines.size() - static_cast<size_t>(std::count(pipelines.begin(), pipelines.end(), nullptr));
    return count;
}

SDL_GPUGraphicsPipeline *SdlGpuDevice::screenPipeline(GsScreenShader shader, std::string &error,
                                                      uint8_t colorWriteMask) {
    const std::lock_guard lock(m_cacheMutex);
    SDL_GPUGraphicsPipeline *&pipeline = m_screenPipelines[static_cast<size_t>(shader)][colorWriteMask & 0xfu];
    if (pipeline || !m_device)
        return pipeline;

    ShaderCode code{};
    uint32_t samplers = 0u;
    switch (shader) {
    case GsScreenShader::Reinterpret:
        code = DQ8_SHADER(kGsReinterpretFragSpirv);
        samplers = 1u;
        break;
    case GsScreenShader::LocalCopy:
        code = DQ8_SHADER(kGsLocalCopyFragSpirv);
        samplers = 3u;
        break;
    case GsScreenShader::Index:
        code = DQ8_SHADER(kGsIndexFragSpirv);
        samplers = 3u;
        break;
    case GsScreenShader::Display:
        code = DQ8_SHADER(kGsDisplayFragSpirv);
        samplers = 2u;
        break;
    }
    SDL_GPUShader *vertex = createShader(DQ8_SHADER(kGsReinterpretVertSpirv), SDL_GPU_SHADERSTAGE_VERTEX,
                                         0u, 0u, error);
    if (!vertex)
        return nullptr;
    SDL_GPUShader *fragment = createShader(code, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1u, error);
    if (fragment) {
        SDL_GPUColorTargetDescription colorTarget{};
        colorTarget.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        colorTarget.blend_state.color_write_mask = colorWriteMask;
        colorTarget.blend_state.enable_color_write_mask = true;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vertex;
        info.fragment_shader = fragment;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &colorTarget;
        info.target_info.num_color_targets = 1u;
        pipeline = SDL_CreateGPUGraphicsPipeline(m_device, &info);
        if (!pipeline)
            error = std::string("SDL_CreateGPUGraphicsPipeline(screen): ") + SDL_GetError();
        SDL_ReleaseGPUShader(m_device, fragment);
    }
    SDL_ReleaseGPUShader(m_device, vertex);
    return pipeline;
}

SDL_GPUTexture *SdlGpuDevice::createTexture(uint32_t width, uint32_t height, SDL_GPUTextureFormat format,
                                            SDL_GPUTextureUsageFlags usage, std::string &error) const {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = usage;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(m_device, &info);
    if (!texture)
        error = std::string("SDL_CreateGPUTexture: ") + SDL_GetError();
    return texture;
}

SDL_GPUTexture *SdlGpuDevice::placementTexture(uint32_t psm, std::string &error) {
    const std::lock_guard lock(m_cacheMutex);
    if (auto found = m_placements.find(psm); found != m_placements.end())
        return found->second;
    const GsBlockLayout &layout = gsBlockLayout(psm);
    if (!m_device || !layout.valid() || !gsIsIndexedPsm(psm)) {
        error = "no placement for this pixel format";
        return nullptr;
    }

    // The CT32 pixel of a block that holds each of its words.
    std::array<uint8_t, 64> wordPixel{};
    for (uint32_t y = 0u; y < 8u; ++y)
        for (uint32_t x = 0u; x < 8u; ++x)
            wordPixel[gsPixelPlace(GS_PSM_CT32, x, y).word] = static_cast<uint8_t>(x | (y << 3u));

    const uint32_t width = layout.pageWidth(), height = layout.pageHeight();
    std::vector<uint8_t> texels(size_t(width) * height * 4u);
    for (uint32_t y = 0u; y < height; ++y) {
        for (uint32_t x = 0u; x < width; ++x) {
            const GsPixelPlace place = gsPixelPlace(psm, x, y);
            uint8_t *out = texels.data() + (size_t(y) * width + x) * 4u;
            out[0] = layout.place[(y / layout.height) * layout.columns + x / layout.width];
            out[1] = wordPixel[place.word];
            out[2] = place.shift >> 3u;
            out[3] = gsBitsPerPixel(psm) == 8u ? 2u : (place.shift & 4u) >> 2u;
        }
    }

    const auto fail = [&](const char *what) {
        error = std::string(what) + ": " + SDL_GetError();
        return nullptr;
    };
    SDL_GPUTexture *texture = createTexture(width, height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                            SDL_GPU_TEXTUREUSAGE_SAMPLER, error);
    if (!texture)
        return nullptr;
    SDL_GPUTransferBufferCreateInfo buffer{};
    buffer.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    buffer.size = static_cast<uint32_t>(texels.size());
    SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(m_device, &buffer);
    void *mapped = upload ? SDL_MapGPUTransferBuffer(m_device, upload, false) : nullptr;
    SDL_GPUCommandBuffer *commands = mapped ? SDL_AcquireGPUCommandBuffer(m_device) : nullptr;
    if (!commands) {
        const char *what = "SDL GPU upload(placement)";
        fail(what);
        if (mapped)
            SDL_UnmapGPUTransferBuffer(m_device, upload);
        if (upload)
            SDL_ReleaseGPUTransferBuffer(m_device, upload);
        SDL_ReleaseGPUTexture(m_device, texture);
        return nullptr;
    }
    std::memcpy(mapped, texels.data(), texels.size());
    SDL_UnmapGPUTransferBuffer(m_device, upload);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    const SDL_GPUTextureTransferInfo from{upload, 0u, width, height};
    SDL_GPUTextureRegion to{};
    to.texture = texture;
    to.w = width;
    to.h = height;
    to.d = 1u;
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    const bool submitted = SDL_SubmitGPUCommandBuffer(commands);
    SDL_ReleaseGPUTransferBuffer(m_device, upload);
    if (!submitted) {
        SDL_ReleaseGPUTexture(m_device, texture);
        return fail("SDL_SubmitGPUCommandBuffer(placement)");
    }
    m_placements.emplace(psm, texture);
    return texture;
}

SDL_GPUGraphicsPipeline *SdlGpuDevice::pipeline(const GsPipelineKey &key, std::string &error) {
    if (!m_device)
        return nullptr;
    const std::lock_guard lock(m_cacheMutex);
    if (auto found = m_pipelines.find(key); found != m_pipelines.end())
        return found->second;

    static constexpr std::array<SDL_GPUVertexAttribute, 5> kAttributes{{
        {0u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GsGpuVertex, x)},
        {1u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GsGpuVertex, z)},
        {2u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GsGpuVertex, s)},
        {3u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GsGpuVertex, r)},
        {4u, 0u, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT, offsetof(GsGpuVertex, fog)},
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
    info.fragment_shader = m_fragmentShader;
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
