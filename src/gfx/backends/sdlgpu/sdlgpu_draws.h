// Turns GS primitives into draws on the GPU stream.
//
// Consecutive primitives in the same GS state make one draw. It is recorded
// when the state changes, or when something else needs the pixels or the memory
// behind them. Only then is it known which pages the draw touches and which of
// those it replaces, so nothing is brought in for it that it would paint over.
//
// Textures come from the texture cache or, where a render target has the
// texels, straight from that target. A draw that samples its own target sees
// it as it was before the draw: it reads the old texture and draws into a
// second one, which starts as a copy and then takes the first one's place.
// Once a primitive samples what the draw has written, another draw begins.
//
// DQ8's bloom and soft shadows are nothing but such draws, 32 a frame. Each
// adds a target to itself a few texels aside, in strips 32 pixels wide that
// sample a column or two of the strip before. Those columns are put off to a
// second draw, so that it takes two render passes and not one for each strip.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_stats.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"

#include "runtime/gs/gs_types.h"

#include <SDL3/SDL_gpu.h>

#include <cstdint>
#include <string>
#include <vector>

namespace dq8::gfx {

class GsGpuStream;
class GsTextureCache;

// One primitive of a run.
struct GsPrimitive {
    const GSDrawState &state;
    const GSVertex *vertices;
    uint32_t vertexCount;
};

class GsDrawRecorder {
public:
    GsDrawRecorder(SdlGpuDevice &device, GsGpuStream &stream, GsTargetCache &targets, GsTextureCache &textures,
                   SdlGpuStats &stats);
    ~GsDrawRecorder();

    GsDrawRecorder(const GsDrawRecorder &) = delete;
    GsDrawRecorder &operator=(const GsDrawRecorder &) = delete;

    // `error` is only written on failure; the primitive is then dropped.
    void submit(const GSPrimitiveRun &run, std::string &error);
    // Records the draw in progress. Call it before anything but another
    // primitive: a transfer, a readback, a present.
    bool close(std::string &error);

    // The fill sceGsClear and friends ask for: the scissor, through FBMSK.
    bool clear(const GSContext &context, uint32_t rgba, std::string &error);

    // Does a local-to-local transfer between render targets, with no draw in
    // progress. False where local memory has to: it can without waiting for
    // the GPU, or the GPU cannot.
    bool localCopy(const GSTransferCommand &command, std::string &error);

    // Drops the draw in progress and every texture made here.
    void reset();

private:
    // What a primitive's position means, from its state alone.
    struct Window {
        GsRegion region;  // the scissor, within the target
        float offsetX = 0.0f, offsetY = 0.0f;
        bool foldsAlpha = false;
    };
    // What the fixed-function mapping cannot do exactly; see SdlGpuStats.
    struct Approximations {
        bool blend = false, destinationFactor = false, destinationTest = false;
        bool mask = false, colorClamp = false, alphaFail = false;
    };
    // Whole columns of pixels a sprite is cut down to.
    struct Columns {
        uint32_t first = 0u, end = 0u;
    };
    // The edges of sprites that sample what the draw writes elsewhere.
    struct Edges {
        std::vector<GsGpuVertex> vertices;
        GsCells touched;
        GsRegion written, sampled;

        void clear() {
            vertices.clear();
            touched.clear();
            written.clear();
            sampled.clear();
        }
    };
    enum class Sampling : uint8_t {
        Ready,
        Written,     // the draw wrote some of what the primitive samples
        Impossible,  // the source is too small, or the GPU failed
    };
    struct Draw {
        bool open = false;
        GSDrawState state{};
        Window window;
        // One vertex alpha that went into the blend constant, or -1.
        int32_t alpha = -1;

        GsSurface *color = nullptr;
        GsSurface *depth = nullptr;
        GsPipelineKey pipeline{};
        GsFragmentUniforms uniforms{};
        float blendConstant = 0.0f;
        bool usesBlendConstant = false;
        // Without framebuffer fetch: the shader puts out alpha as the blend
        // factor, and a second draw stores the real one.
        bool scalesAlpha = false, alphaPass = false;
        Approximations approximates;
        float depthScale = 1.0f;

        // Sampled from the texture cache, or from a render target.
        SDL_GPUTexture *texture = nullptr;
        GsSurface *source = nullptr;
        // The target is `color` itself, or is sampled past its width: cannot
        // be bound as it is. A copy of it would be this many texels wide.
        bool copiesSource = false;
        uint32_t copyWidth = 0u;
        // The texels sampled so far.
        GsRegion sampled;
        // Rather than sample a copy, draw into one that replaces the target.
        bool replacesTarget = false;
        // The target is another view of some of the same memory.
        bool sharesPages = false;
        // Cells of `color` the texture was made from; once one is drawn into,
        // the next primitive needs the texture made again.
        GsCells reads;
        bool outdated = false;

        // Every sprite replaces all the pixels it covers.
        bool opaque = false;
        GsCells touched;
        GsRegion written, replaced;
        uint32_t primitives = 0u, saturated = 0u;
        bool untranslated = false;
    };
    struct Scratch {
        uint32_t width = 0u, height = 0u;
        SDL_GPUTexture *texture = nullptr;
    };
    struct CopyMap;

    static Window windowFor(const GSDrawState &state, bool framebufferFetch);
    GsRegion coverage(const GsPrimitive &primitive, const Window &window) const;
    GsRegion replacedPixels(const GsPrimitive &primitive) const;
    bool open(const GsPrimitive &primitive, const Window &window, int32_t alpha, std::string &error);
    void setBlend(const GSDrawState &state, const GsTestState &test);
    void openTexture(const GsPrimitive &primitive, std::string &error);
    bool openTarget(const GsPrimitive &primitive, std::string &error);
    Sampling sample(const GsPrimitive &primitive, const GsRegion &covered, std::string &error);
    void append(const GsPrimitive &primitive, const GsRegion &covered, const Columns *columns = nullptr);
    bool appendInParts(const GsPrimitive &primitive, const GsRegion &covered);
    void appendVertices(std::vector<GsGpuVertex> &out, const GsPrimitive &primitive, const Columns *columns);
    bool readySource(std::string &error);
    SDL_GPUTexture *copySource(std::string &error);
    SDL_GPUTexture *replaceTarget(std::string &error);
    bool record(std::string &error);
    void countDraw();
    void trace(const GsPipelineKey &pipeline, uint32_t vertices, const SDL_Rect &scissor) const;

    Scratch *scratch(uint32_t width, uint32_t height, std::string &error);
    CopyMap *copyMap(const GSTransferCommand &command, const GsSurface &from, const GsSurface &to,
                     std::string &error);

    SdlGpuDevice &m_device;
    GsGpuStream &m_stream;
    GsTargetCache &m_targets;
    GsTextureCache &m_textures;
    SdlGpuStats &m_stats;

    Draw m_draw;
    Edges m_edges;  // of m_draw
    GsCells m_cells;  // scratch space
    // Bound to draws without a texture: the pipeline has a slot for one.
    SDL_GPUTexture *m_placeholder = nullptr;
    // Copies of sampled targets, one texture per size.
    std::vector<Scratch> m_scratch;
    std::vector<CopyMap> m_copyMaps;
    uint64_t m_copyMapUses = 0u;
};

} // namespace dq8::gfx
