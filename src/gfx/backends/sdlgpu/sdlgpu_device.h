// SDL3 GPU device, shader modules and the graphics-pipeline cache.
//
// Separated from the backend so pipeline state translation -- the part that
// encodes GS semantics -- can be read and tested without a device.
#pragma once

#include "gfx/gs/gs_state.h"

#include <SDL3/SDL_gpu.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace dq8::gfx {

// How a GS ALPHA equation was mapped onto the host blend unit.
//
// out = (A - B) * C / 128 + D, with A/B/D in {Cs, Cd, 0} and C in {As, Ad,
// FIX}. Every term is linear in Cs and Cd with at most one shared factor, so
// nearly all of the 3*3*3*3 combinations land on a fixed-function blend. The
// exceptions are the ones needing a coefficient of (1 + C) on an operand,
// which no blend factor can express; those are reported inexact and
// approximated rather than silently mapped.
struct GsBlendTranslation {
    bool enabled = false;
    SDL_GPUBlendFactor sourceFactor = SDL_GPU_BLENDFACTOR_ONE;
    SDL_GPUBlendFactor destinationFactor = SDL_GPU_BLENDFACTOR_ZERO;
    SDL_GPUBlendOp operation = SDL_GPU_BLENDOP_ADD;
    // Set when C is FIX; the caller programs it with SDL_SetGPUBlendConstants.
    bool usesConstant = false;
    float constant = 0.0f;
    // False when the equation had to be approximated.
    bool exact = true;
};

GsBlendTranslation gsTranslateBlend(const GsAlphaState &alpha, bool blendEnabled);

// GS depth compares are reversed relative to the usual convention: a larger Z
// is nearer.
SDL_GPUCompareOp gsTranslateDepthCompare(GsDepthTest test, bool enabled);

// One vertex as the pipeline consumes it. Positions stay in GS window pixels
// so resolution scaling is entirely a viewport concern.
struct GsGpuVertex {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;  // normalised depth, 0..1
    float q = 1.0f;
    float s = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 0.0f;
    float fog = 1.0f;
    // Texel rectangle a 2D sprite may read, packed as u + v * 1024 (minimum
    // in texelMin, maximum in texelMax). Read only with kFragFlagSmooth2d.
    float texelMin = 0.0f;
    float texelMax = 0.0f;
};

// fog, texelMin and texelMax are read as one vec3 at location 4.
static_assert(sizeof(GsGpuVertex) == 52u, "vertex layout must match gs_draw.vert");

// Uniform blocks, laid out to match the two shaders.
struct GsVertexUniforms {
    float targetSize[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float adjust[4] = {0.0f, 0.0f, 1.0f, 0.0f};
};

struct GsFragmentUniforms {
    uint32_t control[4] = {0u, 0u, 0u, 0u};
    float fog[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float textureSize[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float region[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float misc[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    uint32_t blend[4] = {};
};

struct GsDisplayUniforms {
    uint32_t control[4]{}; // scale, half-height source, fixed alpha, background blend
    uint32_t circuit1[4]{}; // native origin x/y, scaled output width/height
    uint32_t circuit2[4]{};
    uint32_t format[4]{}; // PSM1, PSM2, ALP, BGCOLOR
};

// Feature bits in GsFragmentUniforms::control[0]; must match gs_draw.frag.
inline constexpr uint32_t kFragFlagTme = 1u << 0u;
inline constexpr uint32_t kFragFlagFst = 1u << 1u;
inline constexpr uint32_t kFragFlagTcc = 1u << 2u;
inline constexpr uint32_t kFragFlagFge = 1u << 3u;
inline constexpr uint32_t kFragFlagAte = 1u << 4u;
inline constexpr uint32_t kFragFlagLinear = 1u << 5u;
// Point-sampled UV (2D) draw into an upscaled target: take each texel where
// the GS would, at the native pixel's sample point. The target's scale sits
// at kFragTargetScaleShift.
inline constexpr uint32_t kFragFlagNativeGrid = 1u << 6u;
// Smooth 2D draw: Catmull-Rom over the texel rectangle carried by the vertex.
inline constexpr uint32_t kFragFlagSmooth2d = 1u << 7u;
inline constexpr uint32_t kFragTargetScaleShift = 24u;

struct GsPipelineKey {
    uint32_t colorFormat = 0u;
    uint32_t depthFormat = 0u;
    uint8_t hasDepth = 0u;
    uint8_t depthCompare = 0u;
    uint8_t depthWrite = 0u;
    uint8_t colorWriteMask = 0xfu;
    uint8_t blendEnabled = 0u;
    uint8_t sourceFactor = 0u;
    uint8_t destinationFactor = 0u;
    uint8_t blendOperation = 0u;
    uint8_t smooth2d = 0u;

    bool operator==(const GsPipelineKey &other) const = default;
};

struct GsPipelineKeyHash {
    size_t operator()(const GsPipelineKey &key) const;
};

class SdlGpuDevice {
public:
    SdlGpuDevice() = default;
    ~SdlGpuDevice();

    SdlGpuDevice(const SdlGpuDevice &) = delete;
    SdlGpuDevice &operator=(const SdlGpuDevice &) = delete;

    bool create(std::string &error);
    void destroy();

    SDL_GPUDevice *handle() const { return m_device; }
    bool valid() const { return m_device != nullptr; }
    std::string driverName() const;

    // Depth format chosen at creation from what the device actually supports.
    SDL_GPUTextureFormat depthFormat() const { return m_depthFormat; }

    // Pipelines are created on demand and live for the device's lifetime;
    // the set of distinct GS states a game uses is small and bounded.
    SDL_GPUGraphicsPipeline *pipeline(const GsPipelineKey &key, std::string &error);

    // Reinterprets identical GS pages between CT32 and CT16 views, of
    // width x height GS pixels at `scale` physical pixels each.
    // The caller validates extents/ownership and commits their state afterward.
    bool reinterpretColor(SDL_GPUTexture *source, SDL_GPUTexture *destination,
                          uint32_t width, uint32_t height, bool destination16, uint32_t scale,
                          std::string &error, SDL_GPUCommandBuffer *commands = nullptr);

    struct Index8Expand {
        SDL_GPUTexture *target = nullptr;
        SDL_GPUTexture *destination = nullptr;
        uint32_t width = 0u;
        uint32_t height = 0u;
        SDL_Rect region{};
        std::array<uint32_t, 4> pages{};
        std::array<uint32_t, 256> palette{};
    };

    // Builds an 8-bit indexed texture from the CT32 target holding its bytes,
    // through `palette` (256 RGBA8). `pages`: the texture's base page and pages
    // per row, then the target's; the target must cover every page read.
    bool expandIndexed8(SDL_GPUTexture *target, const uint32_t *palette, SDL_GPUTexture *destination,
                        uint32_t width, uint32_t height, const SDL_Rect &region,
                        const std::array<uint32_t, 4> &pages, std::string &error);
    bool recordExpandIndexed8Batch(SDL_GPUCommandBuffer *commands, const Index8Expand *items,
                                   size_t count, std::string &error);
    void resetStagedUploadCursors() noexcept { m_index8UploadCursor = 0u; }

    // A GS local-to-local transfer between CT32 targets at the same scale.
    // `mapping` holds four codes per pixel of `box` in the destination (see
    // gs_local_copy.frag). `source` may be `destination`; both are read from
    // before the pass writes.
    bool localCopy(SDL_GPUTexture *source, SDL_GPUTexture *destination, uint32_t width, uint32_t height,
                   uint32_t scale, const SDL_Rect &box, const std::vector<uint32_t> &mapping,
                   std::string &error, SDL_GPUCommandBuffer *commands = nullptr,
                   uint32_t sourceScale = 0u);

    struct GsFeedbackBlurPass {
        float scaleX = 1.0f;
        float scaleY = 1.0f;
        float offsetX = 0.0f;
        float offsetY = 0.0f;
        float x0 = 0.0f;
        float y0 = 0.0f;
        float x1 = 0.0f;
        float y1 = 0.0f;
        float r = 1.0f;
        float g = 1.0f;
        float b = 1.0f;
        float a = 1.0f;
    };

    bool runFeedbackBlurChain(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *surfaceTexture,
                              uint32_t width, uint32_t height, uint32_t scale,
                              bool tcc, bool fst,
                              const GsFeedbackBlurPass *passes, size_t passCount,
                              uint32_t &outPassesRecorded, std::string &error);

    bool composeDisplay(SDL_GPUTexture *circuit1, SDL_GPUTexture *circuit2,
                        SDL_GPUTexture *destination, uint32_t width, uint32_t height,
                        const GsDisplayUniforms &uniforms, SDL_GPUFence *&completed, std::string &error);

    // Records an area resample of source [0,0,sourceWidth,sourceHeight] into the
    // whole destination (R8G8B8A8_UNORM). No pass may be open on `commands`.
    bool resampleArea(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, uint32_t sourceWidth,
                      uint32_t sourceHeight, SDL_GPUTexture *destination, uint32_t destinationWidth,
                      uint32_t destinationHeight, std::string &error);

    bool downloadTexture(SDL_GPUTexture *texture, uint32_t width, uint32_t height,
                         std::vector<uint8_t> &pixels, std::string &error) const;

    // One point-sampled clamp sampler. Filtering and GS wrap modes are done in
    // the fragment shader, which needs raw texel fetches, so the sampler's own
    // parameters never vary.
    SDL_GPUSampler *sampler() const { return m_sampler; }

    size_t pipelineCount() const { return m_pipelines.size() + (m_reinterpretPipeline ? 1u : 0u) + (m_displayPipeline ? 1u : 0u) + (m_resamplePipeline ? 1u : 0u); }
    bool framebufferFetch() const { return m_framebufferFetch; }

private:
    SDL_GPUDevice *m_device = nullptr;
    SDL_GPUShader *m_vertexShader = nullptr;
    SDL_GPUShader *m_fragmentShader = nullptr;
    SDL_GPUShader *m_smooth2dFragmentShader = nullptr;
    SDL_GPUSampler *m_sampler = nullptr;
    SDL_GPUSampler *m_linearSampler = nullptr;
    SDL_GPUTextureFormat m_depthFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    bool m_framebufferFetch = false;
    bool createIndex8(std::string &error);
    void releaseIndex8();

    SDL_GPUGraphicsPipeline *m_reinterpretPipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_localCopyPipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_feedbackBlurPipeline = nullptr;
    SDL_GPUTexture *m_feedbackBlurPingPong = nullptr;
    uint32_t m_feedbackBlurWidth = 0u;
    uint32_t m_feedbackBlurHeight = 0u;
    void releaseFeedbackBlur();
    SDL_GPUGraphicsPipeline *m_displayPipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_resamplePipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_index8Pipeline = nullptr;
    SDL_GPUTexture *m_index8Palette = nullptr;
    SDL_GPUTexture *m_index8Placement = nullptr;
    SDL_GPUTransferBuffer *m_index8Upload = nullptr;
    uint32_t m_index8UploadCapacity = 0u;
    uint32_t m_index8UploadCursor = 0u;
    std::array<uint32_t, 256> m_lastIndex8Palette{};
    bool m_lastIndex8PaletteValid = false;
    // Kept from one local copy to the next, grown as needed and cycled by SDL
    // while the GPU still reads them: on Vulkan each new transfer buffer was
    // its own memory allocation, and a frame can do hundreds of copies.
    bool reserveLocalCopy(uint32_t snapshotWidth, uint32_t snapshotHeight, uint32_t mappingWidth,
                          uint32_t mappingHeight, std::string &error);
    void releaseLocalCopy();
    SDL_GPUTexture *m_localCopySnapshot = nullptr;
    SDL_GPUTexture *m_localCopyMapping = nullptr;
    SDL_GPUTransferBuffer *m_localCopyUpload = nullptr;
    uint32_t m_localCopySnapshotWidth = 0u;
    uint32_t m_localCopySnapshotHeight = 0u;
    uint32_t m_localCopyMappingWidth = 0u;
    uint32_t m_localCopyMappingHeight = 0u;
    std::unordered_map<GsPipelineKey, SDL_GPUGraphicsPipeline *, GsPipelineKeyHash> m_pipelines;
};

} // namespace dq8::gfx
