// SDL3 GPU device, shader modules and the graphics-pipeline cache.
//
// Separated from the backend so pipeline state translation -- the part that
// encodes GS semantics -- can be read and tested without a device.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_queue.h"
#include "gfx/gs/gs_state.h"

#include <SDL3/SDL_gpu.h>

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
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
    float pad = 0.0f;
};

static_assert(sizeof(GsGpuVertex) == 48u, "vertex layout must match gs_draw.vert");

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

    bool operator==(const GsPipelineKey &other) const = default;
};

struct GsPipelineKeyHash {
    size_t operator()(const GsPipelineKey &key) const;
};

// Fragment shaders that fill a rectangle of an RGBA8 texture from others,
// without vertices. GsGpuStream::Pass runs them.
enum class GsScreenShader : uint8_t {
    Reinterpret,  // gs_reinterpret.frag
    LocalCopy,    // gs_local_copy.frag
    Index,        // gs_index.frag
    Display,      // gs_display.frag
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
    // Any thread's way to the GPU, for drawing. Only of a valid device.
    SdlGpuQueue &queue() const { return *m_queue; }

    // Depth format chosen at creation from what the device actually supports.
    SDL_GPUTextureFormat depthFormat() const { return m_depthFormat; }

    // Pipelines are created on demand and live for the device's lifetime;
    // the set of distinct GS states a game uses is small and bounded. These,
    // placementTexture and pipelineCount may be called from any thread.
    SDL_GPUGraphicsPipeline *pipeline(const GsPipelineKey &key, std::string &error);
    SDL_GPUGraphicsPipeline *screenPipeline(GsScreenShader shader, std::string &error,
                                            uint8_t colorWriteMask = 0xfu);

    // Where gs_index.frag finds each texel of a page of this indexed format.
    SDL_GPUTexture *placementTexture(uint32_t psm, std::string &error);

    SDL_GPUTexture *createTexture(uint32_t width, uint32_t height, SDL_GPUTextureFormat format,
                                  SDL_GPUTextureUsageFlags usage, std::string &error) const;

    // Blocks until the GPU has finished; not for work inside a frame.
    bool downloadTexture(SDL_GPUTexture *texture, uint32_t width, uint32_t height,
                         std::vector<uint8_t> &pixels, std::string &error) const;

    // One point-sampled clamp sampler. Filtering and GS wrap modes are done in
    // the fragment shader, which needs raw texel fetches, so the sampler's own
    // parameters never vary.
    SDL_GPUSampler *sampler() const { return m_sampler; }

    size_t pipelineCount() const;
    bool framebufferFetch() const { return m_framebufferFetch; }

private:
    struct ShaderCode;
    SDL_GPUShader *createShader(const ShaderCode &code, SDL_GPUShaderStage stage, uint32_t samplers,
                                uint32_t uniformBuffers, std::string &error) const;

    SDL_GPUDevice *m_device = nullptr;
    std::unique_ptr<SdlGpuQueue> m_queue;
    SDL_GPUShader *m_vertexShader = nullptr;
    SDL_GPUShader *m_fragmentShader = nullptr;
    SDL_GPUSampler *m_sampler = nullptr;
    SDL_GPUTextureFormat m_depthFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    bool m_framebufferFetch = false;
    mutable std::mutex m_cacheMutex; // the three below
    std::unordered_map<GsPipelineKey, SDL_GPUGraphicsPipeline *, GsPipelineKeyHash> m_pipelines;
    std::array<std::array<SDL_GPUGraphicsPipeline *, 16>, 4> m_screenPipelines{};  // by shader and write mask
    std::unordered_map<uint32_t, SDL_GPUTexture *> m_placements;
};

} // namespace dq8::gfx
