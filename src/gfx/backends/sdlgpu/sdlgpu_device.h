// SDL3 GPU device, shader modules and the graphics-pipeline cache.
//
// Separated from the backend so pipeline state translation -- the part that
// encodes GS semantics -- can be read and tested without a device.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_scale.h"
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

// Layers of a blur drawn together; must match gs_blur_taps.frag.
struct GsBlurUniforms {
    static constexpr uint32_t kMaxLayers = 4u;
    struct Layer {
        // Texel sampled at a position: position * xy + zw.
        float map[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        // The pixels it draws, x1 and y1 past the last.
        float area[4] = {};
        float color[4] = {};
    } layers[kMaxLayers];
};

struct GsDisplayUniforms {
    uint32_t control[4]{}; // scale code, half-height source, fixed alpha, background blend
    uint32_t circuit1[4]{}; // native origin x/y, scaled output width/height
    uint32_t circuit2[4]{};
    uint32_t format[4]{}; // PSM1, PSM2, ALP, BGCOLOR
    uint32_t sizes[4]{}; // circuit 1 texture width/height, circuit 2 texture width/height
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

// What the specialised fragment shader is compiled for: the answers to every
// question the general one asks at run time. One word, laid out as gs_draw.frag
// takes it apart; 0 is the general shader.
struct GsShaderVariant {
    static constexpr uint32_t kAlphaTestShift = 7u;
    static constexpr uint32_t kTextureFunctionShift = 10u;
    static constexpr uint32_t kWrapShift = 12u;
    static constexpr uint32_t kSourceScaleShift = 16u;
    static constexpr uint32_t kSourceFormatShift = 20u;
    static constexpr uint32_t kTargetScaleShift = 22u;
    static constexpr uint32_t kHardwareSampling = 1u << 26u;
    static constexpr uint32_t kSpecialised = 1u << 31u;
    // Another shader altogether, gs_blur_taps.frag: the number of layers in
    // the lowest bits and the target's scale at kSourceScaleShift.
    static constexpr uint32_t kBlurTaps = 1u << 30u;
};

// The variant a draw with these uniforms needs. Draws that differ only in
// something their shader never looks at get the same one.
uint32_t gsShaderVariant(const GsFragmentUniforms &uniforms, bool hardwareSampling);

struct GsPipelineKey {
    uint32_t colorFormat = 0u;
    uint32_t depthFormat = 0u;
    uint32_t shaderVariant = 0u;
    uint8_t hasDepth = 0u;
    uint8_t depthCompare = 0u;
    uint8_t depthWrite = 0u;
    uint8_t colorWriteMask = 0xfu;
    uint8_t blendEnabled = 0u;
    uint8_t sourceFactor = 0u;
    uint8_t destinationFactor = 0u;
    uint8_t blendOperation = 0u;
    // In a pass with kPassAttachments colour targets instead of one, all of
    // the same format: which it writes besides the first (0: none), and
    // whether it writes the first.
    uint8_t manyTargets = 0u;
    uint8_t secondTarget = 0u;
    uint8_t firstTarget = 1u;
    static constexpr uint32_t kPassAttachments = 4u;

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

    // The renderer's work for a frame goes into one command buffer, submitted
    // when the frame is presented or its results are read back: a submission
    // costs a small device milliseconds. Every call below belongs to the
    // thread holding the backend's lock; the window thread records and
    // submits its own buffers.
    //
    // The open buffer, acquired on first use. Null on failure (SDL_GetError).
    SDL_GPUCommandBuffer *commands();
    // A copy pass whose uploads all happen before anything in commands(), for
    // data the work recorded so far does not use. It needs no gap between
    // render passes.
    SDL_GPUCopyPass *earlyUploads();
    // The next render pass begun on commands() draws only inside this
    // rectangle of its targets (physical pixels), so a tile-based GPU need not
    // load and store the rest. Without the project's SDL it covers them all.
    void limitNextPass(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);
    // Ends one operation in commands(). Submits when much is already queued,
    // or always with DQ8_GFX_SUBMIT_EACH=1.
    bool finishCommands();
    // Submits everything recorded. `fence`, when given, completes with it.
    bool submitCommands(SDL_GPUFence **fence = nullptr);
    // Changes at each submission: a texture last used under another serial is
    // not read by any work still open.
    uint64_t serial() const { return m_serial; }

    // Room for an upload, from one buffer shared by all of them. Write the
    // data, call endStaging, record the copies, then releaseStaging.
    struct Staging {
        SDL_GPUTransferBuffer *buffer = nullptr;
        uint32_t offset = 0u;
        uint8_t *data = nullptr;
    };
    bool beginStaging(uint32_t bytes, Staging &staging);
    void endStaging(const Staging &staging);
    void releaseStaging(const Staging &staging);

    // Pipelines are created on demand and live for the device's lifetime;
    // the set of distinct GS states a game uses is small and bounded.
    SDL_GPUGraphicsPipeline *pipeline(const GsPipelineKey &key, std::string &error);
    // Compiling one can take a small GPU's driver most of a second, in the
    // middle of a scene. With DQ8_GFX_PIPELINE_DIR set, that directory keeps
    // pipelines.txt, the pipelines any run has needed, which create() makes
    // before the game starts, and (with the project's SDL) pipelines.bin, the
    // driver's compiled code. Call once per frame: saves the latter a few
    // seconds after the last new pipeline.
    void keepPipelines();

    // Reinterprets identical GS pages between CT32 and CT16 views, of
    // width x height GS pixels held at `scale`.
    // The caller validates extents/ownership and commits their state afterward.
    bool reinterpretColor(SDL_GPUTexture *source, SDL_GPUTexture *destination,
                          uint32_t width, uint32_t height, bool destination16, GsScale scale,
                          std::string &error);

    // Builds an 8-bit indexed texture from the CT32 target holding its bytes,
    // through `palette` (256 RGBA8). `pages`: the texture's base page and pages
    // per row, then the target's; the target must cover every page read.
    bool expandIndexed8(SDL_GPUTexture *target, const uint32_t *palette, SDL_GPUTexture *destination,
                        uint32_t width, uint32_t height, const SDL_Rect &region,
                        const std::array<uint32_t, 4> &pages, std::string &error);

    // A GS local-to-local transfer between CT32 targets at the same scale.
    // `mapping` holds four codes per pixel of `box` in the destination (see
    // gs_local_copy.frag). `source` may be `destination`; both are read from
    // before the pass writes.
    bool localCopy(SDL_GPUTexture *source, SDL_GPUTexture *destination, uint32_t width, uint32_t height,
                   GsScale scale, const SDL_Rect &box, const std::vector<uint32_t> &mapping,
                   std::string &error);

    bool composeDisplay(SDL_GPUTexture *circuit1, SDL_GPUTexture *circuit2,
                        SDL_GPUTexture *destination, uint32_t width, uint32_t height,
                        const GsDisplayUniforms &uniforms, SDL_GPUFence *&completed, std::string &error);

    // Creates the composition pipeline and checks it once against the CPU
    // result on a small test picture (some drivers compose nothing). False:
    // the caller composes on the CPU.
    bool ensureDisplayComposition();

    bool downloadTexture(SDL_GPUTexture *texture, uint32_t width, uint32_t height,
                         std::vector<uint8_t> &pixels, std::string &error) const;

    // One point-sampled clamp sampler. Filtering and GS wrap modes are done in
    // the fragment shader, which needs raw texel fetches, so the sampler's own
    // parameters never vary.
    SDL_GPUSampler *sampler() const { return m_sampler; }
    // Bilinear, wrapping each axis by repetition or at the edge.
    SDL_GPUSampler *filteringSampler(bool repeatU, bool repeatV) const {
        return m_filteringSamplers[(repeatU ? 1u : 0u) | (repeatV ? 2u : 0u)];
    }
    // False: the general shader draws everything (Metal, DQ8_GFX_SHADER=general,
    // or a driver that rejected a specialised one).
    bool specialisedShaders() const { return m_specialisedShaders; }
    uint64_t submissions() const { return m_submissions; }

    // Makes the pipelines earlier runs needed at this resolution
    // (DQ8_GFX_PIPELINE_DIR), so that none has to be made during the game.
    void prepareKnownPipelines(GsScale scale);

    size_t pipelineCount() const { return m_pipelines.size() + (m_reinterpretPipeline ? 1u : 0u) + (m_displayPipeline ? 1u : 0u); }
    bool framebufferFetch() const { return m_framebufferFetch; }

private:
    SDL_GPUDevice *m_device = nullptr;
    SDL_GPUShader *m_vertexShader = nullptr;
    SDL_GPUShader *m_fragmentShader = nullptr;
    SDL_GPUSampler *m_sampler = nullptr;
    std::array<SDL_GPUSampler *, 4> m_filteringSamplers{};
    bool m_specialisedShaders = false;
    // By variant, with the second target above it.
    std::unordered_map<uint64_t, SDL_GPUShader *> m_variantShaders;
    SDL_GPUShader *variantShader(uint32_t variant, uint32_t secondTarget, std::string &error);

    SDL_GPUCommandBuffer *m_commands = nullptr;
    SDL_GPUCommandBuffer *m_earlyCommands = nullptr;
    SDL_GPUCopyPass *m_earlyPass = nullptr;
    uint32_t m_operations = 0u;
    uint64_t m_stagedBytes = 0u;
    uint64_t m_serial = 1u;
    uint64_t m_submissions = 0u;
    SDL_GPUTransferBuffer *m_staging = nullptr;
    uint32_t m_stagingOffset = 0u;
    SDL_GPUTextureFormat m_depthFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    bool m_framebufferFetch = false;
    bool createIndex8(std::string &error);
    void releaseIndex8();

    SDL_GPUGraphicsPipeline *m_reinterpretPipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_localCopyPipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_displayPipeline = nullptr;
    bool m_displayCompositionChecked = false;
    bool createDisplayPipeline(int shader, std::string &error);
    bool drawDisplay(SDL_GPUTexture *circuit1, SDL_GPUTexture *circuit2, SDL_GPUTexture *destination,
                     uint32_t width, uint32_t height, const GsDisplayUniforms &uniforms,
                     SDL_GPUFence *&completed, std::string &error);
    bool testDisplayComposition(std::string &detail);
    SDL_GPUGraphicsPipeline *m_index8Pipeline = nullptr;
    SDL_GPUTexture *m_index8Palette = nullptr;
    SDL_GPUTexture *m_index8Placement = nullptr;
    SDL_GPUTransferBuffer *m_index8Upload = nullptr;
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
    void notePipeline(const GsPipelineKey &key);
    void savePipelineCache();
    std::string m_pipelineList;
    bool m_preparingPipelines = false;
    uint32_t m_framesToPipelineSave = 0u;
};

} // namespace dq8::gfx
