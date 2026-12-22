#include "gfx/backends/sdlgpu/sdlgpu_backend.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "gfx/backends/sdlgpu/sdlgpu_textures.h"
#include "gfx/gs/gs_state.h"
#include "gfx/gs/gs_transfer.h"
#include "gfx/gs/gs_vram.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

// Debug accounting published by ps2xRuntime's GIF frontend (gs_frontend.cpp).
// Declared here rather than in a header so measuring costs no rebuild of the
// recompiled corpus, which includes those headers.
extern "C++" {
extern std::atomic<bool> g_gsFrontendTiming;
extern std::atomic<uint64_t> g_gsFrontendPacketNanos;
extern std::atomic<uint64_t> g_gsFrontendPacketCount;
extern std::atomic<uint64_t> g_gsUploadNativeNanos;
extern std::atomic<uint64_t> g_gsUploadNativeCount;
}

// The movie and EE counters live in ps2xRuntime's MPEG stub and EE scheduler.
// The GS dump tools, which have neither, define them in guest_stubs.cpp: a
// weak definition here would do for GCC and Clang, but MSVC has none, and a
// second one breaks the game's link there.
extern "C++" {
extern std::atomic<uint64_t> g_mpegGetPictureNanos;
extern std::atomic<uint64_t> g_mpegGetPictureCount;
extern std::atomic<uint64_t> g_mpegWriteFrameNanos;
extern std::atomic<uint64_t> g_mpegWriteFrameCount;
extern std::atomic<uint64_t> g_mpegDemuxNanos;
extern std::atomic<uint64_t> g_mpegDemuxCount;
extern std::atomic<uint64_t> g_mpegDemuxRefusedCount;
extern std::atomic<uint64_t> g_mpegPendingEsPeakBytes;
extern std::atomic<uint64_t> g_eeGuestDispatchCount;
extern std::atomic<uint64_t> g_eeTransferThrowCount;
extern std::atomic<uint64_t> g_eeTransferSuspendCount;
extern std::atomic<uint64_t> g_eeRunLoopIterations;
extern std::atomic<uint64_t> g_eeRunLoopResumeCount;
extern std::atomic<uint64_t> g_eeProcessPendingEventsCount;
extern std::atomic<uint64_t> g_eeEnterGuestCount;
extern std::atomic<uint32_t> g_mpegDemuxThreadId;
extern std::atomic<uint32_t> g_mpegGetPictureThreadId;
}

namespace dq8::gfx {

namespace {

// DQ8_GFX_SCREENSHOT_DIR makes the runtime latch CPU-composed pixels, so the
// paths that would skip or discard that compose have to stand down.
bool gsScreenshotEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_SCREENSHOT_DIR");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

// DQ8_GFX_STATS_EVERY=N prints a counter delta every N presented frames; zero
// when unset. The timing behind those numbers is only taken when it is set.
uint32_t statsInterval() {
    static const uint32_t interval = [] {
        const char *value = std::getenv("DQ8_GFX_STATS_EVERY");
        const uint32_t every = value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        g_gsFrontendTiming.store(every != 0u, std::memory_order_relaxed);
        return every;
    }();
    return interval;
}

// SDL3 GPU normalises every backend onto a Y-up clip space, so a GS window
// coordinate (Y down from the top-left) is flipped on the way out of the
// vertex shader. Verified by sdlgpu_raster_tests' orientation case, which
// fails loudly rather than mirroring the image if this is wrong.
constexpr float kClipYDirection = -1.0f;

// GS samples at integer window coordinates; the host samples at n + 0.5.
// Without this shift, bilinear copies mix adjacent texels and corrupt the
// channel-shuffle passes which reinterpret framebuffer pixels as CT16.
constexpr float kSampleOffset = 0.5f;

uint32_t depthMaximumForPsm(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return 0xffffu;
    case GS_PSM_Z24:
        return 0xffffffu;
    case GS_PSM_Z32:
    default:
        return 0xffffffffu;
    }
}

// FBMSK masks individual bits; a host colour write mask is per channel. A
// channel is dropped only when every one of its bits is masked, and a partial
// mask is counted so a scene that depends on one is visible in the stats.
uint8_t colorWriteMaskFromFbmsk(uint32_t fbmsk, bool &partial) {
    uint8_t mask = 0u;
    partial = false;
    const uint32_t channels[4] = {fbmsk & 0xffu, (fbmsk >> 8u) & 0xffu,
                                  (fbmsk >> 16u) & 0xffu, (fbmsk >> 24u) & 0xffu};
    const uint8_t flags[4] = {SDL_GPU_COLORCOMPONENT_R, SDL_GPU_COLORCOMPONENT_G,
                              SDL_GPU_COLORCOMPONENT_B, SDL_GPU_COLORCOMPONENT_A};
    for (int i = 0; i < 4; ++i) {
        if (channels[i] == 0xffu)
            continue;
        if (channels[i] != 0u)
            partial = true;
        mask |= flags[i];
    }
    return mask;
}

// Texels a draw samples just past a target it reads through a snapshot, where
// the GS goes on into the next pages.
struct FeedbackPadding {
    // The column tail and bottom row are separate: their bounding rectangle
    // would include source pixels still owned by the GPU.
    GsRegion uploads[2];
    bool rightColumn = false;
    // Most the bilinear filter weighs the bottom row, 0 to 1.
    double bottomWeight = 1.0;

    bool empty() const { return !rightColumn && uploads[0].empty() && uploads[1].empty(); }
    void merge(const FeedbackPadding &other) {
        uploads[0].merge(other.uploads[0]);
        uploads[1].merge(other.uploads[1]);
        rightColumn = rightColumn || other.rightColumn;
    }
};

struct DrawBatch {
    GsSurface *color = nullptr;
    GsSurface *depth = nullptr;
    GsPipelineKey pipeline{};
    GsVertexUniforms vertexUniforms{};
    GsFragmentUniforms fragmentUniforms{};
    SDL_GPUTexture *texture = nullptr;
    SDL_GPUSampler *sampler = nullptr;
    bool usesBlendConstant = false;
    float blendConstant = 0.0f;
    SDL_Rect scissor{};
    GsRegion written{};
    GsRegion overwritten{};
    GsPageSet writtenPages{};
    uint32_t firstVertex = 0u;
    uint32_t vertexCount = 0u;
    // A live target sampled directly. Its texture is bound when the batch is
    // flushed, after any queued draws into it.
    GsSurface *source = nullptr;
    // The GS pixels of it these draws sample.
    GsRegion sourceReads;
    // At the flush: reads this in place of the source, which other draws have
    // changed since (see gatherLayers).
    SDL_GPUTexture *sourceCopy = nullptr;
    // The live target sampled through a snapshot: its own colour target, or
    // one read past its edge. The flush takes the snapshot before this batch
    // when `snapshot` is set; otherwise the batch before it has the same one.
    GsSurface *snapshotOf = nullptr;
    bool snapshot = false;
    // The texels past the edge are left out and read as the edge itself.
    bool clampedTail = false;
    // With `snapshot`: the GS pixels this batch and the ones sharing its
    // snapshot sample, so the flush copies only that part of the target.
    GsRegion snapshotRegion;
    FeedbackPadding snapshotPadding;
    // Several layers of a blur drawn as one: 1 + their place in blurLayers.
    uint32_t blur = 0u;

    // Everything except the vertex range; two consecutive primitives with the
    // same answer here can share one draw call. One that needs a snapshot of
    // its own starts a new batch.
    bool sameStateAs(const DrawBatch &other) const {
        return !other.snapshot && blur == 0u && other.blur == 0u && snapshotOf == other.snapshotOf && clampedTail == other.clampedTail &&
               source == other.source &&
               color == other.color && depth == other.depth &&
               pipeline == other.pipeline && texture == other.texture && sampler == other.sampler &&
               usesBlendConstant == other.usesBlendConstant &&
               blendConstant == other.blendConstant &&
               scissor.x == other.scissor.x && scissor.y == other.scissor.y &&
               scissor.w == other.scissor.w && scissor.h == other.scissor.h &&
               std::memcmp(&vertexUniforms, &other.vertexUniforms,
                           sizeof(vertexUniforms)) == 0 &&
               std::memcmp(&fragmentUniforms, &other.fragmentUniforms,
                           sizeof(fragmentUniforms)) == 0;
    }
};

GsRegion primitiveBounds(const GSPrimitiveBatch &batch) {
    const GSContext &context = batch.state.context;
    const GsRegion scissor{context.scissor.x0, context.scissor.y0,
                          context.scissor.x1 + 1u, context.scissor.y1 + 1u};
    const float offsetX = static_cast<float>(context.xyoffset.ofx) / 16.0f;
    const float offsetY = static_cast<float>(context.xyoffset.ofy) / 16.0f;
    float minX = batch.vertices[0].x - offsetX, maxX = minX;
    float minY = batch.vertices[0].y - offsetY, maxY = minY;
    for (uint8_t i = 0u; i < batch.vertexCount; ++i) {
        const float x = batch.vertices[i].x - offsetX;
        const float y = batch.vertices[i].y - offsetY;
        if (!std::isfinite(x) || !std::isfinite(y))
            return scissor;
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x);
        maxY = std::max(maxY, y);
    }
    // Include point/line expansion and fractional edges at every render scale.
    auto clipped = [](float value, uint32_t low, uint32_t high) {
        return static_cast<uint32_t>(std::clamp(value, static_cast<float>(low),
                                               static_cast<float>(high)));
    };
    return {clipped(std::floor(minX) - 1.0f, scissor.x0, scissor.x1),
            clipped(std::floor(minY) - 1.0f, scissor.y0, scissor.y1),
            clipped(std::ceil(maxX) + 1.0f, scissor.x0, scissor.x1),
            clipped(std::ceil(maxY) + 1.0f, scissor.y0, scissor.y1)};
}

GsRegion opaqueSpriteBounds(const GSPrimitiveBatch &batch, const GsSurface &surface,
                            const GsTestState &test) {
    const auto &state = batch.state;
    const auto &context = state.context;
    if (!surface.scale.native() || surface.psm != GS_PSM_CT32 ||
        state.prim.type != GS_PRIM_SPRITE || batch.vertexCount != 2u ||
        state.prim.tme || state.prim.abe ||
        context.frame.fbmsk != 0u || test.destinationAlphaTestEnabled ||
        (test.alphaTestEnabled && test.alphaTest != kAlphaAlways) ||
        (test.depthTestEnabled && test.depthTest != kDepthAlways))
        return {};

    const double x0 = batch.vertices[0].x - context.xyoffset.ofx / 16.0;
    const double y0 = batch.vertices[0].y - context.xyoffset.ofy / 16.0;
    const double x1 = batch.vertices[1].x - context.xyoffset.ofx / 16.0;
    const double y1 = batch.vertices[1].y - context.xyoffset.ofy / 16.0;
    for (double value : {x0, y0, x1, y1})
        if (!std::isfinite(value) || std::floor(value) != value) return {};
    auto clipped = [](double value, uint32_t low, uint32_t high) {
        return static_cast<uint32_t>(std::clamp(value, double(low), double(high)));
    };
    return {clipped(std::min(x0, x1), context.scissor.x0, context.scissor.x1 + 1u),
            clipped(std::min(y0, y1), context.scissor.y0, context.scissor.y1 + 1u),
            clipped(std::max(x0, x1), context.scissor.x0, context.scissor.x1 + 1u),
            clipped(std::max(y0, y1), context.scissor.y0, context.scissor.y1 + 1u)};
}

bool samplesFitSurface(const GSPrimitiveBatch &batch, const GsSurface &surface,
                       GsRegion *coverage = nullptr, double *lastRowWeight = nullptr) {
    const auto &state = batch.state;
    if (!coverage && state.textureWidth <= surface.width && state.textureHeight <= surface.height)
        return true;
    if (!state.prim.fst)
        return false;
    const auto clamp = gsDecodeClamp(state.context.clamp);
    if (clamp.wrapU > kWrapClamp || clamp.wrapV > kWrapClamp)
        return false;
    double minU = batch.vertices[0].u / 16.0, maxU = minU;
    double minV = batch.vertices[0].v / 16.0, maxV = minV;
    for (uint8_t i = 1u; i < batch.vertexCount; ++i) {
        minU = std::min(minU, batch.vertices[i].u / 16.0);
        maxU = std::max(maxU, batch.vertices[i].u / 16.0);
        minV = std::min(minV, batch.vertices[i].v / 16.0);
        maxV = std::max(maxV, batch.vertices[i].v / 16.0);
    }
    // How the fragment shader samples at a scale above 1: a draw on the
    // native grid samples each GS pixel at its own position, as the GS does;
    // any other bilinear draw filters the target's physical texels. A reduced
    // target is judged by what the GS samples: its own samples lie between.
    const double scale = surface.scale.whole();
    const uint32_t framePsm = state.context.frame.psm;
    const bool nativeGrid = scale > 1.0 &&
        (!state.linearFilter || framePsm == GS_PSM_CT16 || framePsm == GS_PSM_CT16S);
    const bool physicalTaps = scale > 1.0 && state.linearFilter && !nativeGrid;
    double nativeMinU = minU, nativeMaxU = maxU, nativeMinV = minV, nativeMaxV = maxV;
    if (state.prim.type == GS_PRIM_SPRITE) {
        // Sprite edges are exclusive. Check the samples actually covered,
        // including subpixels at higher scales, rather than the unused far edge.
        // The vertex shader moves geometry half a host pixel, so host pixel h
        // is covered from h = ceil(x * scale) and samples GS position h / scale.
        const auto &a = batch.vertices[0];
        const auto &b = batch.vertices[1];
        auto range = [&](double p0, double p1, double t0, double t1, uint32_t clip0, uint32_t clip1,
                         double &lo, double &hi, double &nativeLo, double &nativeHi) {
            if (p0 == p1 || !std::isfinite(p0) || !std::isfinite(p1)) return false;
            const double first = std::max(std::ceil(std::min(p0, p1) * scale), clip0 * scale);
            const double last = std::min(std::ceil(std::max(p0, p1) * scale) - 1.0,
                                         (clip1 + 1.0) * scale - 1.0);
            if (first > last) return false;
            auto sample = [&](double pixel) {
                const double position = nativeGrid ? std::floor(pixel / scale) : pixel / scale;
                return t0 + (t1 - t0) * (position - p0) / (p1 - p0);
            };
            lo = std::min(sample(first), sample(last));
            hi = std::max(sample(first), sample(last));
            // Where the GS's own samples end, at each covered GS pixel's
            // position: a bound the upscaled sub-pixels past it may clamp to.
            const auto native = [&](double pixel) {
                return t0 + (t1 - t0) * (std::floor(pixel / scale) - p0) / (p1 - p0);
            };
            nativeLo = std::min(native(first), native(last));
            nativeHi = std::max(native(first), native(last));
            return true;
        };
        const auto &c = state.context;
        if (!range(a.x - c.xyoffset.ofx / 16.0, b.x - c.xyoffset.ofx / 16.0,
                   a.u / 16.0, b.u / 16.0, c.scissor.x0, c.scissor.x1, minU, maxU, nativeMinU, nativeMaxU) ||
            !range(a.y - c.xyoffset.ofy / 16.0, b.y - c.xyoffset.ofy / 16.0,
                   a.v / 16.0, b.v / 16.0, c.scissor.y0, c.scissor.y1, minV, maxV, nativeMinV, nativeMaxV))
            return false;
    }
    auto fits = [&](double lo, double hi, double nativeLo, double nativeHi, uint32_t size,
                    uint32_t extent, GsWrapMode mode, uint32_t &first, uint32_t &end) {
        if (physicalTaps) {
            // The two physical texels about position * scale - 0.5, as GS
            // texels. A 1:1 copy lands exactly on a texel, leaving the next
            // one no weight: not a tap.
            lo = std::floor(std::floor(lo * scale - 0.5) / scale);
            hi = std::floor(std::ceil(hi * scale - 0.5 - 1.0 / 256.0) / scale);
            // Sub-pixels past the GS's last sample can reach a texel beyond
            // the target the GS never reads. The shader clamps them to the
            // bound texture, so they only count when the GS's own taps
            // already leave the target.
            if (std::floor(nativeLo - 0.5) >= 0.0)
                lo = std::max(lo, 0.0);
            if (std::ceil(nativeHi - 0.5) < extent)
                hi = std::min(hi, double(extent) - 1.0);
        } else if (state.linearFilter) {
            lo = std::floor(lo - 0.5);
            hi = std::ceil(hi - 0.5);
        } else {
            // The shader's point-sample bias.
            lo = std::floor(lo);
            hi = std::floor(hi + 1.0 / 256.0);
        }
        if (mode == kWrapClamp) {
            lo = std::clamp(lo, 0.0, double(size - 1u));
            hi = std::clamp(hi, 0.0, double(size - 1u));
        } else {
            if (std::floor(lo / size) != std::floor(hi / size)) {
                lo = 0.0;
                hi = size - 1u;
            } else {
                const double wrap = std::floor(lo / size) * size;
                lo -= wrap;
                hi -= wrap;
            }
        }
        first = uint32_t(lo);
        end = uint32_t(hi) + 1u;
        return lo >= 0.0 && hi < extent;
    };
    GsRegion taps;
    const bool fitsU = fits(minU, maxU, nativeMinU, nativeMaxU, std::max<uint16_t>(state.textureWidth, 1u),
                           surface.width, clamp.wrapU, taps.x0, taps.x1);
    const bool fitsV = fits(minV, maxV, nativeMinV, nativeMaxV, std::max<uint16_t>(state.textureHeight, 1u),
                           surface.height, clamp.wrapV, taps.y0, taps.y1);
    if (coverage) *coverage = taps;
    if (lastRowWeight)
        *lastRowWeight = state.linearFilter && scale == 1.0 ? (maxV - 0.5) - std::floor(maxV - 0.5) : 1.0;
    return fitsU && fitsV;
}

// The pixels a draw can write: exact for a sprite up to scale 1, where the vertex
// shader's half-pixel shift covers [ceil(x0), ceil(x1)) as samplesFitSurface
// assumes, and padded like primitiveBounds otherwise.
GsRegion drawnPixels(const GSPrimitiveBatch &batch, GsScale scale) {
    const GSContext &context = batch.state.context;
    if (scale.whole() > 1u || batch.state.prim.type != GS_PRIM_SPRITE || batch.vertexCount != 2u)
        return primitiveBounds(batch);
    const double offsetX = context.xyoffset.ofx / 16.0, offsetY = context.xyoffset.ofy / 16.0;
    const double x0 = batch.vertices[0].x - offsetX, x1 = batch.vertices[1].x - offsetX;
    const double y0 = batch.vertices[0].y - offsetY, y1 = batch.vertices[1].y - offsetY;
    for (double value : {x0, x1, y0, y1})
        if (!std::isfinite(value))
            return primitiveBounds(batch);
    auto span = [scale](double a, double b, uint32_t low, uint32_t high, uint32_t &first, uint32_t &end) {
        // In a reduced target, the GS pixels held by the ones it covers.
        const auto covered = [scale, low, high](double edge) {
            if (scale.reduced())
                edge = scale.firstHeld(static_cast<uint32_t>(
                    std::ceil(std::max((std::clamp(edge, -1.0, 4096.0) + 0.5) * scale.factor() - 0.5, 0.0))));
            return static_cast<uint32_t>(std::clamp(std::ceil(edge), double(low), double(high)));
        };
        first = covered(std::min(a, b));
        end = covered(std::max(a, b));
    };
    GsRegion region;
    span(x0, x1, context.scissor.x0, context.scissor.x1 + 1u, region.x0, region.x1);
    span(y0, y1, context.scissor.y0, context.scissor.y1 + 1u, region.y0, region.y1);
    return region;
}

bool canSnapshotFeedback(const GSPrimitiveBatch &batch, const GsSurface &surface,
                          FeedbackPadding &padding) {
    padding = {};
    if (surface.psm != GS_PSM_CT32 && surface.psm != GS_PSM_CT16 &&
        surface.psm != GS_PSM_CT16S) return false;
    if (samplesFitSurface(batch, surface)) return true;
    GsRegion taps;
    samplesFitSurface(batch, surface, &taps, &padding.bottomWeight);
    if (taps.empty() || taps.x1 > surface.width + 1u ||
        taps.y1 > surface.height + 1u) return false;
    const bool rightColumn = taps.x1 > surface.width;
    const bool bottomRow = taps.y1 > surface.height;
    if (rightColumn) {
        if (surface.psm != GS_PSM_CT32 || surface.width != surface.bufferWidth * 64u ||
            surface.height < 32u || surface.height % 32u != 0u) return false;
        // CT32 pages are 64x32. At the complete GS row pitch, (width,y)
        // aliases (0,y+32): most padding belongs to the live GPU source.
        // Only the last page row lies outside that source and can use VRAM.
        padding.rightColumn = true;
        padding.uploads[0] = {surface.width, surface.height - 32u,
                             surface.width + 1u, surface.height};
    }
    if (bottomRow)
        padding.uploads[1] = {0u, surface.height, surface.width + uint32_t(rightColumn),
                             surface.height + 1u};
    GsPageSet tailPages;
    for (const auto &region : padding.uploads)
        gsMarkPages(tailPages, surface.base, surface.bufferWidth, surface.psm,
                    region.width(), region.height(), region.x0, region.y0);
    // CPU-supplied padding must not alias any live source page, even when
    // the GS address wraps around VRAM or the base is inside a page.
    if ((tailPages & surface.pages).any()) return false;
    return true;
}

// DQ8_GFX_TRACE_BATCHES prints one line per draw call: which target, which
// pipeline state, how much geometry. The question it answers is "why is this
// buffer empty" -- either nothing targets it, or something does and is being
// rejected by a test.
bool batchTraceEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_TRACE_BATCHES");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

} // namespace

struct SdlGpuBackend::Impl {
    mutable std::mutex mutex;
    SdlGpuDevice device;
    GsVram vram;
    std::unique_ptr<GsTransferEngine> transfer;
    GSTransferCommand transferCommand{};
    bool patchingHostWrite = false;
    // A host write that can be patched into the targets block by block once all
    // of it is here; its first fragments wait in blockPayload.
    bool blockWrite = false;
    std::vector<uint8_t> blockPayload;
    // A host write that skipped resolving the pages it covers is still arriving.
    bool coveredTransferOpen = false;

    // Counts the open covered host write if something meets it before its last
    // pixel, once; called before a draw or another transfer.
    void noteTransferInterrupted() {
        finishBlockWrite();
        if (!coveredTransferOpen)
            return;
        coveredTransferOpen = false;
        const GSTransferSnapshot state = transfer ? transfer->snapshot() : GSTransferSnapshot{};
        if (state.direction == 0u && state.copiedPixels < state.totalPixels)
            ++stats.interruptedCoveredTransfers;
    }
    std::unique_ptr<GsTargetCache> targets;
    std::unique_ptr<GsTextureCache> textures;

    std::vector<GsGpuVertex> vertices;
    std::vector<DrawBatch> batches;
    // The pages the queued batches write, in total and per target: every
    // primitive asks whether queued draws touch what it reads or writes, and
    // scanning hundreds of batches for each one was a tenth of the worker.
    struct PendingTarget {
        const GsSurface *color;
        GsPageSet pages;
    };
    GsPageSet pendingPages{};
    std::vector<PendingTarget> pendingTargets;
    // Every page of every surface the queued batches draw into, test depth
    // against or sample: while a write to local memory stays clear of them,
    // the queue can wait.
    GsPageSet pendingSurfacePages{};
    // Changes when the queue empties, for the texture cache to know which
    // textures the queued batches hold.
    uint64_t queueSerial = 1u;
    void notePending(const GsSurface *color, const GsPageSet &pages) {
        pendingPages |= pages;
        for (auto &target : pendingTargets) {
            if (target.color == color) {
                target.pages |= pages;
                return;
            }
        }
        pendingTargets.push_back({color, pages});
    }
    void clearBatches() {
        batches.clear();
        blurLayers.clear();
        pendingPages.reset();
        pendingTargets.clear();
        pendingSurfacePages.reset();
        ++queueSerial;
    }

    std::vector<GsBlurUniforms> blurLayers;

    SDL_GPUBuffer *vertexBuffer = nullptr;
    uint32_t vertexBufferCapacity = 0u;
    // Each flush appends its vertices after the last one's.
    uint32_t vertexBufferUsed = 0u;
    SDL_GPUTexture *dummyTexture = nullptr;
    // Snapshot textures, one per size. Copies into them cycle, so each draw
    // keeps the snapshot it sampled while later ones are taken.
    struct FeedbackTexture {
        uint32_t width, height;
        SDL_GPUTexture *texture;
    };
    std::vector<FeedbackTexture> feedbackTextures;
    // What the feedback batches at the end of the queue have drawn since their
    // snapshot. A draw that reads none of it can share that snapshot.
    GsRegion feedbackWritten;

    // Set when this backend owns the window. Present() then composes into the
    // swapchain instead of handing pixels back through host memory.
    SDL_Window *window = nullptr;
    // Staging for the fallback path, where the frame had to be composed on the
    // CPU and has to get back onto the GPU to be shown.
    SDL_GPUTexture *presentUpload = nullptr;
    uint32_t presentUploadWidth = 0u;
    uint32_t presentUploadHeight = 0u;
    struct PresentationSlot {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        SDL_GPUFence *prepared = nullptr, *displayed = nullptr;
        bool leased = false;
    };
    struct PresentationPool {
        std::mutex mutex;
        std::condition_variable available;
        std::array<PresentationSlot, 3> slots{};
        bool closing = false;
    };
    struct PreparedFrame final : GSPreparedPresentation {
        std::shared_ptr<PresentationPool> pool;
        size_t slot;
        PresentationFrame frame;
        bool haveFrame = false, gsActive = false, download = false;
        PreparedFrame(std::shared_ptr<PresentationPool> pool, size_t slot)
            : pool(std::move(pool)), slot(slot) {}
        ~PreparedFrame() override {
            std::lock_guard lock(pool->mutex);
            pool->slots[slot].leased = false;
            pool->available.notify_one();
        }
    };
    std::shared_ptr<PresentationPool> presentationPool = std::make_shared<PresentationPool>();
    PresentationSlot *preparingSlot = nullptr;
    // Worker-only aliases into the slot currently being prepared.
    SDL_GPUTexture *presentSource = nullptr;
    uint32_t presentSourceWidth = 0u;
    uint32_t presentSourceHeight = 0u;
    bool windowCloseRequested = false;
    SdlPadInput pad;

    // Window-thread state: the overlay, how the picture is fitted, and the
    // textures the fitting and captures need.
    SdlGpuOverlay *overlay = nullptr;
    bool overlayCaptured = false;
    SdlGpuDisplayOptions displayOptions{};
    SDL_GPUPresentMode appliedPresentMode = SDL_GPU_PRESENTMODE_VSYNC;
    SdlGpuBackend::GameWidescreenQuery widescreenQuery = nullptr;
    size_t lastDisplayedSlot = SIZE_MAX;
    // Anything shown, and the last frame the game itself presented.
    std::chrono::steady_clock::time_point lastShown{};
    std::chrono::steady_clock::time_point lastGameFrame{};
    SdlGpuRect lastRect{};
    struct ScratchTexture {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
    };
    ScratchTexture sharpTexture, compositeTexture, captureTexture;
    struct CaptureRequest {
        bool withOverlay = false;
        SdlGpuCaptureCallback done;
    };
    std::vector<CaptureRequest> captureRequests;
    std::string lastWindowError;
    // In percent of the GS's own resolution.
    std::atomic<uint32_t> requestedScale{0u};
    std::atomic<uint32_t> activeScale{100u};
    // Removes the PS2's one-line display blend; read by the composing thread.
    // DQ8_GFX_REMOVE_LINE_BLEND sets it for the trace replay, which has no menu.
    std::atomic<bool> removeLineBlend{std::getenv("DQ8_GFX_REMOVE_LINE_BLEND") != nullptr};
    uint64_t previousPresentDraws = 0u;
    uint64_t previousPresentTransfers = 0u;
    uint64_t titlePresents = 0u;
    uint64_t titleActiveFrames = 0u;
    uint64_t titleCompletedStart = 0u;
    bool nativeCaptureAttempted = false;
    uint32_t nativeCaptureNumber = 0u;
    SdlGpuBackend::CompletedRenderCounter completedRenderCounter = nullptr;
    std::chrono::steady_clock::time_point titleSampleStart{};

    GsScale scale;

    // Below the GS's resolution only the 3D is worth sparing: text and menus
    // lose too much. DQ8 draws its picture into one buffer, 3D first and then
    // the 2D, and copies it to the one displayed. So the picture goes back to
    // full size where the 2D starts, and the copy takes the size of the
    // picture. Where that is, the frame before tells: after its last draw with
    // a depth test. A frame that turns out different only shows its text as
    // blurred as its 3D once. DQ8_GFX_SHARP_2D=0 leaves everything reduced.
    struct PictureFrame {
        bool had3d = false;
        uint32_t starts = 0u; // runs of 2D pieces that came after 3D
        uint32_t pieces = 0u; // in the last one
    };
    bool sharp2d = [] {
        const char *value = std::getenv("DQ8_GFX_SHARP_2D");
        return !value || std::strcmp(value, "0") != 0;
    }();
    bool displayKnown = false, pictureKnown = false;
    uint32_t displayBase = 0u, pictureBase = 0u;
    PictureFrame frameBefore, frameNow;
    bool pictureShown = false; // copied to the display: the next draw starts a frame
    bool after3d = false;
    // Its reduced texture has yet to take over the picture, unless the draw
    // about to be queued wipes it.
    GsSurface *unfilled = nullptr;

    SdlGpuStats stats{};
    std::string lastError;

    // Wall time spent inside backend entry points, so a slow frame can be
    // attributed to the renderer or to everything else -- guest code, the GIF
    // frontend, the movie decoder -- without a profiler.
    uint64_t backendNanos = 0u;
    std::atomic<uint64_t> displayNanos{0u};

    // Only the stats report reads the total, and two clock reads per command
    // cost the worker a couple of percent.
    struct ScopedTimer {
        uint64_t &sink;
        bool timed = statsInterval() != 0u;
        std::chrono::steady_clock::time_point start =
            timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        explicit ScopedTimer(uint64_t &target) : sink(target) {}
        ~ScopedTimer() {
            if (!timed)
                return;
            sink += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
        }
    };
    struct DisplayTimer {
        std::atomic<uint64_t> &sink;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        explicit DisplayTimer(std::atomic<uint64_t> &sink) : sink(sink) {}
        ~DisplayTimer() {
            sink.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
        }
    };

    bool setError(std::string message) {
        lastError = std::move(message);
        return false;
    }

    // -----------------------------------------------------------------
    // Local-memory synchronisation
    // -----------------------------------------------------------------

    // Draws are deferred, so anything that touches local memory has to land
    // them first: otherwise a transfer would overwrite a region whose pending
    // draws had not happened yet, and the draws would then be applied on top.
    // `psm` is the format local memory is accessed through.
    bool settleFor(const GsPageSet &pages, uint32_t psm, bool hostWrite = false, const GsPageSet &covered = {}) {
        if (!flushDrawsUsing(pages))
            return false;
        std::string error;
        if (!(hostWrite ? targets->resolveForHostWrite(pages, error, covered, psm)
                        : targets->resolve(pages, error, gsByteLanes(psm))))
            return setError(std::move(error));
        return true;
    }

    // Flushes when the queue involves any surface over these pages. Each flush
    // ends a render pass, and DQ8 sends textures between the draws of a frame.
    bool flushDrawsUsing(const GsPageSet &pages) {
        return (pendingSurfacePages & pages).none() || flushDraws();
    }

    bool settleAll() {
        finishBlockWrite();
        if (!flushDraws())
            return false;
        std::string error;
        if (!targets->resolveAll(error))
            return setError(std::move(error));
        return true;
    }

    static GsRegion writtenRegion(const GSTransferCommand &command) {
        const uint32_t x = command.trxpos.dsax, y = command.trxpos.dsay;
        return {x, y, x + command.trxreg.rrw, y + command.trxreg.rrh};
    }

    void receiveBlockWrite(const uint8_t *data, uint32_t sizeBytes) {
        const uint32_t psm = transferCommand.bitbltbuf.dpsm;
        const uint32_t dbp = transferCommand.bitbltbuf.dbp, dbw = transferCommand.bitbltbuf.dbw;
        const GsRegion written = writtenRegion(transferCommand);
        const uint64_t bits = psm == GS_PSM_T4 ? 4u : psm == GS_PSM_T8 ? 8u : 16u;
        const uint64_t needed = (uint64_t(written.width()) * written.height() * bits + 7u) / 8u;
        if (!blockPayload.empty() || sizeBytes < needed) {
            blockPayload.insert(blockPayload.end(), data, data + sizeBytes);
            if (blockPayload.size() < needed)
                return;
            data = blockPayload.data();
            sizeBytes = static_cast<uint32_t>(blockPayload.size());
        }
        GsPageSet pages, covered;
        gsMarkPages(pages, dbp, dbw, psm, written.width(), written.height(), written.x0, written.y0);
        gsMarkCoveredPages(covered, dbp, dbw, psm, written.width(), written.height(), written.x0, written.y0);
        blockWrite = false;
        // Nothing has drawn or written since the transfer began, see
        // finishBlockWrite, so the targets can still take it as patches.
        patchingHostWrite = true;
        transfer->upload(data, sizeBytes);
        patchingHostWrite = false;
        targets->patchHostBlocks(pages, covered, psm, dbp, dbw, written);
        blockPayload.clear();
    }

    // Something meets the held write before its last fragment: put in what has
    // arrived, and let the rest go the ordinary way.
    void finishBlockWrite() {
        if (!blockWrite)
            return;
        blockWrite = false;
        const GSBitBltBuf &blt = transferCommand.bitbltbuf;
        const GsRegion written = writtenRegion(transferCommand);
        GsPageSet pages;
        gsMarkPages(pages, blt.dbp, blt.dbw, blt.dpsm, written.width(), written.height(), written.x0, written.y0);
        if (settleFor(pages, blt.dpsm, true) && !blockPayload.empty())
            transfer->upload(blockPayload.data(), static_cast<uint32_t>(blockPayload.size()));
        blockPayload.clear();
    }

    // True when a queued batch draws into any of these pages, so their content
    // is not yet in the render target -- let alone in local memory.
    bool pendingDrawsTouch(const GsPageSet &pages) const {
        return (pendingPages & pages).any();
    }

    bool pendingDrawsTouchOthers(const GsPageSet &pages, const GsSurface *surface) const {
        for (const auto &target : pendingTargets) {
            if (target.color != surface && (target.pages & pages).any())
                return true;
        }
        return false;
    }

    // A local-to-local transfer between CT32 render targets, done on the GPU.
    // The CPU path reads both targets back -- a stall each, and at any
    // scale but 1 a resampling -- and DQ8 copies 8-bit texture strips inside its
    // character layer for every frame of a dialogue close-up. The swizzle
    // tables say which source byte lands in which destination byte; the GPU
    // applies that per sub-sample plane. Anything else keeps the CPU path.
    bool gpuLocalCopy(const GSTransferCommand &command) {
        static const bool disabled = std::getenv("DQ8_GFX_CPU_LOCAL_COPY") != nullptr;
        const GSBitBltBuf &blt = command.bitbltbuf;
        const uint32_t psm = blt.spsm & 0x3fu;
        if (disabled || command.direction != 2u || psm != (blt.dpsm & 0x3fu))
            return false;
        uint32_t bytesPerPixel = 0u;
        switch (psm) {
        case GS_PSM_T8: bytesPerPixel = 1u; break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S: bytesPerPixel = 2u; break;
        case GS_PSM_CT24: bytesPerPixel = 3u; break;
        case GS_PSM_CT32: bytesPerPixel = 4u; break;
        default: return false;
        }
        const uint32_t width = command.trxreg.rrw, height = command.trxreg.rrh;
        if (width == 0u || height == 0u || width * height > 512u * 512u)
            return false;
        const uint32_t sbw = std::max<uint32_t>(blt.sbw, 1u), dbw = std::max<uint32_t>(blt.dbw, 1u);
        GsPageSet sourcePages, destinationPages;
        gsMarkPages(sourcePages, blt.sbp, sbw, psm, width, height, command.trxpos.ssax, command.trxpos.ssay);
        gsMarkPages(destinationPages, blt.dbp, dbw, psm, width, height, command.trxpos.dsax, command.trxpos.dsay);
        GsSurface *from = targets->nativeOwner(sourcePages, true);
        GsSurface *to = targets->nativeOwner(destinationPages, true);
        if (!from || !to || from->scale != to->scale || !from->texture || !to->texture)
            return false;

        constexpr uint32_t kGsVramBytes = 4u * 1024u * 1024u;
        auto address = [psm](uint32_t base, uint32_t bw, uint32_t x, uint32_t y) {
            switch (psm) {
            case GS_PSM_T8: return GSPSMT8::addrPSMT8(base, bw, x, y);
            case GS_PSM_CT16: return GSPSMCT16::addrPSMCT16(base, bw, x, y);
            case GS_PSM_CT16S: return GSPSMCT16::addrPSMCT16S(base, bw, x, y);
            default: return GSPSMCT32::addrPSMCT32(base, bw, x, y);
            }
        };
        // Where each word of a page sits in a CT32 page: the inverse swizzle.
        static const std::array<uint16_t, 2048> wordPixel = [] {
            std::array<uint16_t, 2048> table{};
            for (uint32_t y = 0u; y < 32u; ++y)
                for (uint32_t x = 0u; x < 64u; ++x)
                    table[GSPSMCT32::addrPSMCT32(0u, 1u, x, y) >> 2u] = static_cast<uint16_t>(x | (y << 8u));
            return table;
        }();
        // A byte address as (pixel, byte) of a CT32 surface covering whole pages.
        auto place = [](const GsSurface &surface, uint32_t byteAddress, uint32_t &x, uint32_t &y) {
            const uint32_t page = (byteAddress >> 13u) % kGsPageCount;
            const uint32_t relative = (page + kGsPageCount - (surface.base >> 5u)) % kGsPageCount;
            const uint16_t pixel = wordPixel[(byteAddress & 8191u) >> 2u];
            x = (relative % surface.bufferWidth) * 64u + (pixel & 0xffu);
            y = (relative / surface.bufferWidth) * 32u + (pixel >> 8u);
            return x < surface.width && y < surface.height;
        };

        struct Byte {
            uint32_t x, y, byte, code;
        };
        std::vector<Byte> bytes;
        std::vector<uint32_t> sourceAddresses, destinationAddresses;
        bytes.reserve(size_t(width) * height * bytesPerPixel);
        GsRegion box{~0u, ~0u, 0u, 0u};
        for (uint32_t row = 0u; row < height; ++row) {
            for (uint32_t column = 0u; column < width; ++column) {
                const uint32_t source = address(blt.sbp, sbw, command.trxpos.ssax + column, command.trxpos.ssay + row);
                const uint32_t destination = address(blt.dbp, dbw, command.trxpos.dsax + column, command.trxpos.dsay + row);
                for (uint32_t i = 0u; i < bytesPerPixel; ++i) {
                    const uint32_t sourceByte = (source + i) & (kGsVramBytes - 1u);
                    const uint32_t destinationByte = (destination + i) & (kGsVramBytes - 1u);
                    uint32_t sx, sy, dx, dy;
                    if (!place(*from, sourceByte, sx, sy) || !place(*to, destinationByte, dx, dy))
                        return false;
                    bytes.push_back({dx, dy, destinationByte & 3u,
                                     0x80000000u | ((sourceByte & 3u) << 24u) | (sy << 12u) | sx});
                    sourceAddresses.push_back(sourceByte);
                    destinationAddresses.push_back(destinationByte);
                    box.x0 = std::min(box.x0, dx);
                    box.y0 = std::min(box.y0, dy);
                    box.x1 = std::max(box.x1, dx + 1u);
                    box.y1 = std::max(box.y1, dy + 1u);
                }
            }
        }
        // Overlapping ranges depend on the GS's scan order; the CPU follows it.
        std::sort(sourceAddresses.begin(), sourceAddresses.end());
        for (uint32_t destination : destinationAddresses)
            if (std::binary_search(sourceAddresses.begin(), sourceAddresses.end(), destination))
                return false;

        std::string error;
        if (!targets->refresh(*from, error) || (to != from && !targets->refresh(*to, error)))
            return setError(std::move(error));
        std::vector<uint32_t> mapping(size_t(box.width()) * box.height() * 4u, 0u);
        for (const Byte &byte : bytes)
            mapping[(size_t(byte.y - box.y0) * box.width() + (byte.x - box.x0)) * 4u + byte.byte] = byte.code;
        const SDL_Rect rect{int(box.x0), int(box.y0), int(box.width()), int(box.height())};
        if (!device.localCopy(from->texture, to->texture, to->width, to->height, to->scale, rect, mapping, error))
            return setError(std::move(error));
        targets->markDrawn(*to, box);
        // Other views of those pages are stale now; the destination keeps them.
        targets->invalidate(destinationPages, true);
        if (textures)
            textures->invalidate(destinationPages, GsTextureCache::InvalidationSource::Draw);
        ++stats.gpuLocalCopies;
        return true;
    }

    // A write to local memory invalidates both caches: a render target holding
    // that region is now stale, and so is any texture built from it.
    void invalidatePages(const GsPageSet &pages, uint32_t psm) {
        if (!patchingHostWrite)
            targets->invalidate(pages, false, gsByteLanes(psm));
        if (textures)
            textures->invalidate(pages, GsTextureCache::InvalidationSource::HostWrite, gsByteLanes(psm));
    }

    // -----------------------------------------------------------------
    // Primitive assembly
    // -----------------------------------------------------------------

    static GsGpuVertex makeVertex(const GSVertex &vertex,
                                  const GSDrawState &state,
                                  float offsetX,
                                  float offsetY,
                                  float depthScale) {
        GsGpuVertex out{};
        out.x = vertex.x - offsetX;
        out.y = vertex.y - offsetY;
        out.z = std::clamp(static_cast<float>(vertex.z * depthScale), 0.0f, 1.0f);
        out.q = vertex.q;
        if (state.prim.fst) {
            // UV is a 1/16-texel fixed-point pair.
            out.s = static_cast<float>(vertex.u) / 16.0f;
            out.t = static_cast<float>(vertex.v) / 16.0f;
        } else {
            out.s = vertex.s;
            out.t = vertex.t;
        }
        out.r = static_cast<float>(vertex.r) / 255.0f;
        out.g = static_cast<float>(vertex.g) / 255.0f;
        out.b = static_cast<float>(vertex.b) / 255.0f;
        out.a = static_cast<float>(vertex.a) / 255.0f;
        out.fog = static_cast<float>(vertex.fog) / 255.0f;
        return out;
    }

    // Expands one GS primitive into triangles. Points and lines become thin
    // quads rather than host points and lines, whose rasterisation rules and
    // width limits vary by driver. `thickness` is theirs in GS pixels: one, or
    // a whole pixel of a reduced target, which would lose thinner ones.
    void appendPrimitive(const GSPrimitiveBatch &batch,
                         float offsetX,
                         float offsetY,
                         float depthScale,
                         float thickness) {
        const GSDrawState &state = batch.state;
        auto convert = [&](const GSVertex &vertex) {
            return makeVertex(vertex, state, offsetX, offsetY, depthScale);
        };
        auto quad = [&](GsGpuVertex a, GsGpuVertex b, GsGpuVertex c, GsGpuVertex d) {
            vertices.push_back(a);
            vertices.push_back(b);
            vertices.push_back(c);
            vertices.push_back(a);
            vertices.push_back(c);
            vertices.push_back(d);
        };

        switch (state.prim.type) {
        case GS_PRIM_POINT: {
            const GsGpuVertex v = convert(batch.vertices[0]);
            GsGpuVertex a = v, b = v, c = v, d = v;
            a.x = std::floor(v.x);
            a.y = std::floor(v.y);
            b.x = a.x + thickness;
            b.y = a.y;
            c.x = a.x + thickness;
            c.y = a.y + thickness;
            d.x = a.x;
            d.y = a.y + thickness;
            quad(a, b, c, d);
            break;
        }
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP: {
            const GsGpuVertex v0 = convert(batch.vertices[0]);
            const GsGpuVertex v1 = convert(batch.vertices[1]);
            float dx = v1.x - v0.x;
            float dy = v1.y - v0.y;
            const float length = std::sqrt(dx * dx + dy * dy);
            if (length < 1.0e-6f) {
                GsGpuVertex a = v0, b = v0, c = v0, d = v0;
                b.x += thickness;
                c.x += thickness;
                c.y += thickness;
                d.y += thickness;
                quad(a, b, c, d);
                break;
            }
            // Half a pixel either side of the centre line.
            const float nx = -dy / length * 0.5f * thickness;
            const float ny = dx / length * 0.5f * thickness;
            GsGpuVertex a = v0, b = v0, c = v1, d = v1;
            a.x = v0.x + nx;
            a.y = v0.y + ny;
            b.x = v0.x - nx;
            b.y = v0.y - ny;
            c.x = v1.x - nx;
            c.y = v1.y - ny;
            d.x = v1.x + nx;
            d.y = v1.y + ny;
            quad(a, b, c, d);
            break;
        }
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
            vertices.push_back(convert(batch.vertices[0]));
            vertices.push_back(convert(batch.vertices[1]));
            vertices.push_back(convert(batch.vertices[2]));
            break;
        case GS_PRIM_SPRITE: {
            const GsGpuVertex v0 = convert(batch.vertices[0]);
            const GsGpuVertex v1 = convert(batch.vertices[1]);
            // A sprite takes its colour, depth and fog from the second vertex;
            // only position and texture coordinates come from both.
            GsGpuVertex corner = v1;
            const float x0 = std::min(v0.x, v1.x);
            const float x1 = std::max(v0.x, v1.x);
            const float y0 = std::min(v0.y, v1.y);
            const float y1 = std::max(v0.y, v1.y);
            const float s0 = (v0.x <= v1.x) ? v0.s : v1.s;
            const float s1 = (v0.x <= v1.x) ? v1.s : v0.s;
            const float t0 = (v0.y <= v1.y) ? v0.t : v1.t;
            const float t1 = (v0.y <= v1.y) ? v1.t : v0.t;

            GsGpuVertex a = corner, b = corner, c = corner, d = corner;
            a.x = x0; a.y = y0; a.s = s0; a.t = t0;
            b.x = x1; b.y = y0; b.s = s1; b.t = t0;
            c.x = x1; c.y = y1; c.s = s1; c.t = t1;
            d.x = x0; d.y = y1; d.s = s0; d.t = t1;
            quad(a, b, c, d);
            break;
        }
        default:
            break;
        }
    }

    // -----------------------------------------------------------------
    // Batching
    // -----------------------------------------------------------------

    SDL_GPUTexture *feedbackTextureFor(uint32_t width, uint32_t height, std::string &error) {
        for (const FeedbackTexture &feedback : feedbackTextures)
            if (feedback.width == width && feedback.height == height)
                return feedback.texture;
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        SDL_GPUTexture *texture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!texture) {
            error = std::string("SDL_CreateGPUTexture(feedback): ") + SDL_GetError();
            return nullptr;
        }
        feedbackTextures.push_back({width, height, texture});
        return texture;
    }

    // True when the snapshot the batch before this one draws from serves this
    // draw too.
    bool sharesSnapshot(const DrawBatch &draw, const GsRegion &reads, const FeedbackPadding &padding,
                        const GsRegion &writes) const {
        if (batches.empty())
            return false;
        const DrawBatch &previous = batches.back();
        if (previous.snapshotOf != draw.snapshotOf || previous.clampedTail != draw.clampedTail ||
            previous.color != draw.color)
            return false;
        // Nothing draws into another target meanwhile.
        if (draw.snapshotOf != draw.color)
            return true;
        // The padding column repeats the target's first one.
        if (!reads.intersects(feedbackWritten) && !(padding.rightColumn && !feedbackWritten.empty()))
            return true;
        return sameBlurLayer(draw, previous, reads, writes);
    }

    // DQ8 blurs by drawing a buffer over itself a few pixels off, one layer
    // after another, each layer cut into strips. A strip samples a few columns
    // of the strip before it, already blended on the GS; taking a copy of the
    // buffer per strip for those cost the forest over a hundred render passes a
    // frame. All strips of a layer read the buffer as the layer found it
    // instead. Exact copies through a CT16 view keep the strict order.
    bool sameBlurLayer(const DrawBatch &draw, const DrawBatch &previous, const GsRegion &reads,
                       const GsRegion &writes) const {
        constexpr uint32_t kMaxOffset = 12u;
        if (exactFeedback() || draw.color->psm != GS_PSM_CT32 || writes.intersects(feedbackWritten) ||
            draw.pipeline.blendEnabled == 0u)
            return false;
        GsPipelineKey pipeline = previous.pipeline;
        pipeline.shaderVariant = draw.pipeline.shaderVariant;
        if (!(pipeline == draw.pipeline) || previous.usesBlendConstant != draw.usesBlendConstant ||
            previous.blendConstant != draw.blendConstant)
            return false;
        const uint32_t width = std::min(reads.x1, feedbackWritten.x1) - std::max(reads.x0, feedbackWritten.x0);
        const uint32_t height = std::min(reads.y1, feedbackWritten.y1) - std::max(reads.y0, feedbackWritten.y0);
        return !reads.intersects(feedbackWritten) || width <= kMaxOffset || height <= kMaxOffset;
    }

    // DQ8_GFX_EXACT_FEEDBACK=1: draws that sample their own target see every
    // earlier draw into it, and texels past its edge always come from memory.
    static bool exactFeedback() {
        static const bool exact = std::getenv("DQ8_GFX_EXACT_FEEDBACK") != nullptr;
        return exact;
    }

    // The texels of a surface a draw samples from its snapshot, without the
    // padding past its edge.
    static GsRegion snapshotTexels(const GSPrimitiveBatch &batch, const GsSurface &surface) {
        GsRegion taps;
        samplesFitSurface(batch, surface, &taps);
        taps.x1 = std::min(taps.x1, surface.width);
        taps.y1 = std::min(taps.y1, surface.height);
        return taps.empty() ? surface.wholeRegion() : taps;
    }

    static GsPageSet paddingPages(const GsSurface &surface, const FeedbackPadding &padding) {
        GsPageSet pages;
        for (const auto &region : padding.uploads)
            gsMarkPages(pages, surface.base, surface.bufferWidth, surface.psm,
                        region.width(), region.height(), region.x0, region.y0);
        return pages;
    }

    // Can the flush find the texels past a target's edge without waiting for
    // the GPU? They come from local memory, or from the CT32 target holding
    // those pages. `clamped`: neither, but the draw is a CT16 channel shuffle
    // that weighs the row past the last by an eighth at most; the edge row
    // stands in, instead of a readback of the pages after it.
    bool prepareTail(GsSurface &surface, FeedbackPadding &padding, bool &clamped, GsPageSet &tailPages) {
        tailPages = paddingPages(surface, padding);
        if (tailPages.none())
            return true;
        if (pendingDrawsTouch(tailPages) && !flushDraws())
            return false;
        for (uint32_t page = 0u; page < kGsPageCount; ++page) {
            if (!tailPages.test(page))
                continue;
            GsPageSet one;
            one.set(page);
            if (!targets->ownsAny(one))
                continue;
            GsSurface *owner = targets->nativeOwner(one, true);
            if (surface.psm == GS_PSM_CT32 && owner && owner->scale == surface.scale) {
                std::string error;
                if (owner->cpuPatches.empty() && owner->needsUpload.empty())
                    continue;
                if (!flushDraws() || !targets->refresh(*owner, error))
                    return false;
            } else if (surface.psm != GS_PSM_CT32 && padding.bottomWeight <= 0.125 && !exactFeedback()) {
                clamped = true;
            } else {
                return false;
            }
        }
        if (clamped) {
            padding = {};
            tailPages.reset();
        }
        return true;
    }

    // Copies a surface into its snapshot texture, after everything recorded so
    // far: the texels in `region` (all of them when empty) and the padding.
    // Padding regions are in GS pixels; a scaled snapshot holds them at the
    // target's own scale.
    SDL_GPUTexture *recordSnapshot(const GsSurface &surface, const GsRegion &region,
                                   const FeedbackPadding &padding, std::string &error) {
        const GsScale scale = surface.scale;
        const uint32_t sourceWidth = scale.size(surface.width), sourceHeight = scale.size(surface.height);
        const auto scaled = [scale](const GsRegion &gs) {
            return GsRegion{scale.edge(gs.x0), scale.edge(gs.y0), scale.edge(gs.x1), scale.edge(gs.y1)};
        };
        uint32_t width = sourceWidth, height = sourceHeight;

        // The padding in pieces of one page, from the target that holds the
        // page or from local memory.
        struct Piece {
            GsRegion region, texels;
            const GsSurface *owner = nullptr;
            uint32_t ownerX = 0u, ownerY = 0u;
            uint32_t offset = 0u;
        };
        std::vector<Piece> pieces;
        uint32_t uploadBytes = 0u;
        const GsPageExtent extent = gsPageExtent(surface.psm);
        for (const auto &tail : padding.uploads) {
            if (tail.empty())
                continue;
            width = std::max(width, scale.edge(tail.x1));
            height = std::max(height, scale.edge(tail.y1));
            for (uint32_t y = tail.y0; y < tail.y1;) {
                const uint32_t endY = std::min(tail.y1, (y / extent.height + 1u) * extent.height);
                for (uint32_t x = tail.x0; x < tail.x1;) {
                    const uint32_t endX = std::min(tail.x1, (x / extent.width + 1u) * extent.width);
                    Piece piece{{x, y, endX, endY}};
                    piece.texels = scaled(piece.region);
                    // Thinner than a reduced target's pixel: the shader keeps
                    // to the edge row or column instead.
                    if (piece.texels.empty()) {
                        x = endX;
                        continue;
                    }
                    GsPageSet page;
                    gsMarkPages(page, surface.base, surface.bufferWidth, surface.psm, endX - x, endY - y, x, y);
                    if (surface.psm == GS_PSM_CT32 && page.count() == 1u) {
                        const GsSurface *owner = targets->nativeOwner(page, true);
                        if (owner && owner->scale == surface.scale) {
                            uint32_t number = 0u;
                            while (!page.test(number))
                                ++number;
                            const uint32_t relative = (number + kGsPageCount - (owner->base >> 5u)) % kGsPageCount;
                            piece.owner = owner;
                            piece.ownerX = (relative % owner->bufferWidth) * 64u + x % 64u;
                            piece.ownerY = (relative / owner->bufferWidth) * 32u + y % 32u;
                        }
                    }
                    if (!piece.owner) {
                        piece.offset = uploadBytes;
                        uploadBytes += (piece.texels.width() * piece.texels.height() * 4u + 255u) & ~255u;
                    }
                    pieces.push_back(piece);
                    x = endX;
                }
                y = endY;
            }
        }
        SdlGpuDevice::Staging upload;
        if (uploadBytes != 0u) {
            if (!device.beginStaging(uploadBytes, upload)) {
                error = std::string("upload staging(feedback tail): ") + SDL_GetError();
                return nullptr;
            }
            std::vector<uint32_t> wide;
            for (const Piece &piece : pieces) {
                if (piece.owner)
                    continue;
                wide.resize(piece.texels.width());
                for (uint32_t y = piece.texels.y0; y < piece.texels.y1; ++y) {
                    for (uint32_t x = piece.texels.x0; x < piece.texels.x1; ++x) {
                        uint32_t color = vram.read(surface.psm, surface.base, surface.bufferWidth,
                                                   scale.gsPixel(x), scale.gsPixel(y));
                        if (surface.psm != GS_PSM_CT32) {
                            const uint32_t r = color & 31u, g = (color >> 5u) & 31u, b = (color >> 10u) & 31u;
                            color = ((r << 3u) | (r >> 2u)) | (((g << 3u) | (g >> 2u)) << 8u) |
                                    (((b << 3u) | (b >> 2u)) << 16u) | ((color & 0x8000u) << 16u);
                        }
                        wide[x - piece.texels.x0] = color;
                    }
                    // Built aside and only written out: the upload buffer is
                    // write-combined, and reading a row back out of it is slow.
                    std::memcpy(upload.data + piece.offset + size_t(y - piece.texels.y0) * wide.size() * 4u,
                                wide.data(), wide.size() * 4u);
                }
            }
            device.endStaging(upload);
        }

        SDL_GPUTexture *snapshot = feedbackTextureFor(width, height, error);
        SDL_GPUCommandBuffer *commands = snapshot ? device.commands() : nullptr;
        SDL_GPUCopyPass *copy = commands ? SDL_BeginGPUCopyPass(commands) : nullptr;
        if (!copy) {
            if (snapshot)
                error = std::string("SDL_BeginGPUCopyPass(snapshot): ") + SDL_GetError();
            if (upload.buffer)
                device.releaseStaging(upload);
            return nullptr;
        }
        SDL_GPUTextureLocation source{}, destination{};
        source.texture = surface.texture;
        destination.texture = snapshot;
        // Only the texels the sharing draws sample (DQ8's blur strips read a
        // band of the frame, and the whole target was copied for each pass:
        // ~25 MB of copies per frame in the forest). The rest of the snapshot
        // is never read. DQ8_GFX_FEEDBACK_WHOLE=1 copies the whole target.
        static const bool whole = std::getenv("DQ8_GFX_FEEDBACK_WHOLE") != nullptr;
        uint32_t x0 = 0u, y0 = 0u, x1 = sourceWidth, y1 = sourceHeight;
        if (!whole && !region.empty()) {
            // A filtered draw reaches one texel of a reduced target further.
            const uint32_t margin = scale.reduced() ? 1u : 0u;
            const GsRegion read = scaled(region);
            x0 = std::min(read.x0 - std::min(read.x0, margin), sourceWidth);
            y0 = std::min(read.y0 - std::min(read.y0, margin), sourceHeight);
            x1 = std::min(read.x1 + margin, sourceWidth);
            y1 = std::min(read.y1 + margin, sourceHeight);
        }
        if (x0 >= x1 || y0 >= y1) {
            x0 = y0 = 0u;
            x1 = sourceWidth;
            y1 = sourceHeight;
        }
        source.x = destination.x = x0;
        source.y = destination.y = y0;
        // Cycled, so draws already recorded keep the snapshot they read; the
        // copies after it add to the same version.
        SDL_CopyGPUTextureToTexture(copy, &source, &destination, x1 - x0, y1 - y0, 1u, true);
        const uint32_t pageHeight = scale.size(32u);
        if (padding.rightColumn && !scale.reduced() && sourceHeight > pageHeight) {
            source.x = 0u;
            source.y = pageHeight;
            destination.x = sourceWidth;
            destination.y = 0u;
            SDL_CopyGPUTextureToTexture(copy, &source, &destination, scale.whole(), sourceHeight - pageHeight, 1u, false);
        }
        for (const Piece &piece : pieces) {
            const GsRegion &tail = piece.texels;
            if (piece.owner) {
                SDL_GPUTextureLocation from{};
                from.texture = piece.owner->texture;
                from.x = scale.edge(piece.ownerX);
                from.y = scale.edge(piece.ownerY);
                destination.x = tail.x0;
                destination.y = tail.y0;
                SDL_CopyGPUTextureToTexture(copy, &from, &destination, tail.width(), tail.height(), 1u, false);
                continue;
            }
            SDL_GPUTextureTransferInfo from{};
            from.transfer_buffer = upload.buffer;
            from.offset = upload.offset + piece.offset;
            from.pixels_per_row = tail.width();
            from.rows_per_layer = tail.height();
            SDL_GPUTextureRegion to{};
            to.texture = snapshot;
            to.x = tail.x0;
            to.y = tail.y0;
            to.w = tail.width();
            to.h = tail.height();
            to.d = 1u;
            SDL_UploadToGPUTexture(copy, &from, &to, false);
        }
        SDL_EndGPUCopyPass(copy);
        if (upload.buffer)
            device.releaseStaging(upload);
        ++stats.feedbackCopies;
        return snapshot;
    }

    // A snapshot for one draw, taken now: for sources the queue cannot wait on
    // because their texels past the edge need a readback.
    SDL_GPUTexture *snapshotFeedback(GsSurface &surface, std::string &error,
                                     const FeedbackPadding &padding, const GsRegion &reads) {
        if (!flushDraws() || !targets->refresh(surface, error))
            return nullptr;
        if (!targets->resolve(paddingPages(surface, padding), error))
            return nullptr;
        return recordSnapshot(surface, reads, padding, error);
    }

    bool rescale(GsSurface &surface, GsScale wanted, bool wiped = false) {
        std::string error;
        if (!flushDraws())
            return false;
        const bool late = wiped && surface.cpuPatches.empty() && surface.needsUpload.empty() && !surface.undefined;
        if (!targets->rescale(surface, wanted, !late, error))
            return setError(std::move(error));
        if (late)
            unfilled = &surface;
        return true;
    }

    // Before each draw while the 3D is reduced: gives the picture the size this
    // draw should find.
    void followPicture(const GSPrimitiveBatch &batch) {
        const GSContext &context = batch.state.context;
        const uint32_t base = context.frame.fbp << 5u;
        const bool fromTarget = batch.state.prim.tme && !gsIsIndexedPsm(context.tex0.psm);
        if (displayKnown && base == displayBase) {
            GsSurface *const picture = fromTarget
                ? targets->sampleCandidate(context.tex0.tbp0, context.tex0.psm, context.tex0.tbw) : nullptr;
            if (!picture || picture->base == base)
                return;
            if (!pictureShown) {
                frameBefore = frameNow;
                frameNow = {};
                pictureShown = true;
                after3d = false;
            }
            pictureKnown = true;
            pictureBase = picture->base;
            GsSurface *const display = targets->findColorSurface(base, context.frame.psm);
            if (display && display->scale != picture->scale)
                rescale(*display, picture->scale);
            return;
        }
        if (!pictureKnown || base != pictureBase)
            return;
        GsSurface *const picture = targets->findColorSurface(base, context.frame.psm);
        if (!picture)
            return;
        if (pictureShown) {
            pictureShown = false;
            if (frameBefore.had3d && picture->scale != scale)
                rescale(*picture, scale, true);
        }
        const GsTestState test = gsDecodeTest(context.test);
        if (gsIsDepthPsm(context.zbuf.psm) && test.depthTestEnabled && test.depthTest > kDepthAlways) {
            frameNow.had3d = after3d = true;
            frameNow.pieces = 0u;
            if (picture->scale != scale)
                rescale(*picture, scale);
            return;
        }
        // A piece of 2D: a sprite with a texture of its own, not a copy of
        // something drawn.
        if (!batch.state.prim.tme || batch.state.prim.type != GS_PRIM_SPRITE ||
            (fromTarget && targets->sampleCandidate(context.tex0.tbp0, context.tex0.psm, context.tex0.tbw)))
            return;
        if (after3d) {
            ++frameNow.starts;
            after3d = false;
        }
        ++frameNow.pieces;
        // The forest ends in a lone 6x6 sprite without any text.
        if (picture->scale == scale && frameNow.starts >= frameBefore.starts && frameBefore.pieces > 2u)
            rescale(*picture, GsScale{});
    }

    void submit(const GSPrimitiveBatch &batch) {
        ++stats.primitivesSubmitted;
        noteTransferInterrupted();
        if (!device.valid() || !vram.attached() || batch.vertexCount == 0u)
            return;

        const GSDrawState &state = batch.state;
        const GSContext &context = state.context;
        if (context.scissor.x0 > context.scissor.x1 ||
            context.scissor.y0 > context.scissor.y1)
            return;
        if (!gsIsColorFramePsm(context.frame.psm))
            return;

        if (sharp2d && scale.reduced())
            followPicture(batch);
        const GsSurface *const existing = targets->findColorSurface(context.frame.fbp << 5u, context.frame.psm);
        const GsRegion written = drawnPixels(batch, existing ? existing->scale : targets->scale());
        if (written.empty())
            return;

        // DQ8 sets some scissors one pixel past the buffer (0..512) without
        // drawing there. That pixel lies in other pages, and a target holding
        // it could not be tracked page by page.
        const auto needed = [](uint32_t scissorEnd, uint32_t drawnEnd) {
            return scissorEnd % 32u == 1u && drawnEnd < scissorEnd && scissorEnd > 1u ? scissorEnd - 1u : scissorEnd;
        };
        const uint32_t neededWidth = needed(static_cast<uint32_t>(context.scissor.x1) + 1u, written.x1);
        const uint32_t neededHeight = needed(static_cast<uint32_t>(context.scissor.y1) + 1u, written.y1);

        std::string error;
        GsSurface *color = targets->acquire(context.frame.fbp << 5u, context.frame.fbw,
                                            context.frame.psm, false, neededWidth,
                                            neededHeight, error);
        if (!color) {
            setError(std::move(error));
            return;
        }

        // Distinct FRAME views can name the same GS pages. Finish the old
        // view before importing its pixels into the new one.
        const bool pendingAlias = pendingDrawsTouchOthers(color->pages, color);
        if (pendingAlias && !flushDraws())
            return;
        if (!targets->prepareColorView(*color, error)) {
            setError(std::move(error));
            return;
        }

        const GsTestState test = gsDecodeTest(context.test);
        // Inactive depth must not grow/discard a live surface during colour-only passes.
        const bool wantsDepth = gsIsDepthPsm(context.zbuf.psm) && test.depthTestEnabled &&
            (!context.zbuf.zmask || test.depthTest != kDepthAlways);
        GsSurface *depth = nullptr;
        if (wantsDepth) {
            depth = targets->acquire(context.zbuf.zbp << 5u, context.frame.fbw,
                                     context.zbuf.psm, true, neededWidth,
                                     neededHeight, error);
            if (!depth) {
                setError(std::move(error));
                return;
            }
            if (depth->scale != color->scale) {
                // Only the 2D over a full-size picture gets here, and it passes
                // every test. What it would store is of use to nobody, but it
                // may be wiping the depth for 3D still to come.
                if (test.depthTest == kDepthAlways) {
                    if (!frameNow.had3d)
                        depth->undefined = true;
                    depth = nullptr;
                } else if (!rescale(*depth, color->scale)) {
                    return;
                }
            }
        }

        DrawBatch draw{};
        draw.color = color;
        draw.depth = depth;
        draw.written = written;
        draw.overwritten = opaqueSpriteBounds(batch, *color, test);
        gsMarkPages(draw.writtenPages, color->base, color->bufferWidth, color->psm,
                    written.width(), written.height(), written.x0, written.y0);

        GsAlphaState alpha = gsDecodeAlpha(context.alpha);
        // A constant factor leaves the shader free to store the original alpha.
        if (!device.framebufferFetch() && state.prim.abe && alpha.c == kBlendAlphaSource &&
            (!state.prim.tme || !context.tex0.tcc)) {
            const uint8_t a = batch.vertices[batch.vertexCount - 1u].a;
            const bool constant = !state.prim.iip || state.prim.type == GS_PRIM_SPRITE ||
                std::all_of(batch.vertices.begin(), batch.vertices.begin() + batch.vertexCount,
                            [a](const GSVertex &v) { return v.a == a; });
            if (constant && a <= 0x80u) {
                alpha.c = kBlendAlphaFixed;
                alpha.fix = a;
            }
        }
        const GsBlendTranslation blend = gsTranslateBlend(alpha, state.prim.abe);
        const bool framebufferFetch = device.framebufferFetch();
        if (!framebufferFetch && blend.enabled && !blend.exact)
            ++stats.inexactBlends;
        if (!framebufferFetch && state.colclamp == 0u)
            ++stats.disabledColorClamps;
        if (!framebufferFetch && test.destinationAlphaTestEnabled)
            ++stats.destinationAlphaTests;
        if (test.alphaTestEnabled && test.alphaFail != kAfailKeep)
            ++stats.alphaFailModes;

        bool partialMask = false;
        uint8_t writeMask = colorWriteMaskFromFbmsk(context.frame.fbmsk, partialMask);
        if (!framebufferFetch && partialMask)
            ++stats.partialChannelMasks;

        // The GS blend factor is A/128 while the host reads the emitted alpha
        // as A/255, so the shader scales it. That makes the stored alpha wrong,
        // which only matters if the alpha channel is written at all -- so it is
        // dropped from the write mask instead. Framebuffer fetch avoids this
        // fallback limitation, including later effects which sample alpha.
        if (!framebufferFetch && blend.enabled && alpha.c == kBlendAlphaDest)
            ++stats.destinationAlphaFactors;
        const bool scaleAlpha = !framebufferFetch && blend.enabled && alpha.c == kBlendAlphaSource;
        // Those draws still write their alpha on the GS, and games read it
        // back: DQ8 draws its characters into a layer whose alpha becomes the
        // shadow mask. A second pass over the same primitives stores it.
        const bool alphaPass = scaleAlpha && (writeMask & SDL_GPU_COLORCOMPONENT_A) != 0u;
        if (scaleAlpha) {
            writeMask &= static_cast<uint8_t>(~SDL_GPU_COLORCOMPONENT_A);
            // Alpha above 0x80 asks for a blend factor greater than one, which
            // a fixed-point attachment cannot carry.
            for (uint8_t index = 0u; index < batch.vertexCount; ++index) {
                if (batch.vertices[index].a > 0x80u) {
                    ++stats.saturatedBlendFactors;
                    break;
                }
            }
        }

        draw.pipeline.colorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        draw.pipeline.depthFormat = device.depthFormat();
        draw.pipeline.hasDepth = depth != nullptr ? 1u : 0u;
        draw.pipeline.depthCompare =
            static_cast<uint8_t>(gsTranslateDepthCompare(test.depthTest, test.depthTestEnabled));
        draw.pipeline.depthWrite = (depth != nullptr && !context.zbuf.zmask) ? 1u : 0u;
        draw.pipeline.colorWriteMask = writeMask;
        draw.pipeline.blendEnabled = !framebufferFetch && blend.enabled ? 1u : 0u;
        draw.pipeline.sourceFactor = static_cast<uint8_t>(blend.sourceFactor);
        draw.pipeline.destinationFactor = static_cast<uint8_t>(blend.destinationFactor);
        draw.pipeline.blendOperation = static_cast<uint8_t>(blend.operation);
        draw.usesBlendConstant = !framebufferFetch && blend.usesConstant;
        draw.blendConstant = framebufferFetch ? 0.0f : blend.constant;
        draw.fragmentUniforms.blend[0] = uint32_t(context.alpha & 0xffu) |
            (uint32_t((context.alpha >> 32u) & 0xffu) << 8u);
        draw.fragmentUniforms.blend[1] = context.frame.fbmsk;
        draw.fragmentUniforms.blend[2] = uint32_t(context.test);
        draw.fragmentUniforms.blend[3] = (state.prim.abe ? 1u : 0u) |
            (state.colclamp ? 2u : 0u) | (state.pabe ? 4u : 0u) |
            ((context.fba & 1u) ? 8u : 0u) | (uint32_t(context.frame.psm) << 8u);

        draw.vertexUniforms.targetSize[0] = static_cast<float>(color->width);
        draw.vertexUniforms.targetSize[1] = static_cast<float>(color->height);
        draw.vertexUniforms.targetSize[2] = 1.0f / static_cast<float>(color->width);
        draw.vertexUniforms.targetSize[3] = 1.0f / static_cast<float>(color->height);
        // In GS pixels, before the viewport scales them: half a host pixel,
        // so GS pixel p covers exactly host pixels [p*scale, (p+1)*scale) and
        // its sample point lands on the first of them. Half a GS pixel would
        // be right only at 1x; above it every primitive, and every copy DQ8
        // makes of the frame, sat half a native pixel off. Below 1x it is
        // half a GS pixel again: a host pixel is then sampled in the middle
        // of the GS samples it stands for, which leaves a copy between two
        // reduced targets exact, filtered or not.
        const float sampleOffset = kSampleOffset / static_cast<float>(color->scale.whole());
        draw.vertexUniforms.adjust[0] = sampleOffset;
        draw.vertexUniforms.adjust[1] = sampleOffset;
        draw.vertexUniforms.adjust[2] = kClipYDirection;

        uint32_t control = 0u;
        if (state.prim.fge)
            control |= kFragFlagFge;
        if (test.alphaTestEnabled)
            control |= kFragFlagAte;

        float textureWidth = 1.0f;
        float textureHeight = 1.0f;
        bool feedbackCopied = false;
        GsClampState clampState{};
        draw.texture = dummyTexture;
        draw.sampler = device.sampler();
        GsPageSet tailPages;
        bool hardwareSampling = false;
        // A CT16 target takes bit-exact copies of reinterpreted pixels, which
        // filtering would blend. Any other 2D draw into a reduced target is
        // filtered even when the GS would not: point sampling would drop whole
        // columns of the text.
        const bool reducedCopy = color->scale.reduced() &&
            (color->psm == GS_PSM_CT16 || color->psm == GS_PSM_CT16S);
        const bool linearFilter = color->scale.reduced() && state.prim.fst ? !reducedCopy : state.linearFilter;
        float textureScale = 1.0f;
        if (state.prim.tme) {
            ++stats.texturedPrimitives;

            // A texture read of a region a render target already holds can
            // bind that target instead of resolving it to local memory and
            // rebuilding a native-resolution copy. It is the common case for
            // render-to-texture, and at a render scale above 1 it is also the
            // more accurate one: the copy would be downsampled.
            //
            // Not when it is the target being drawn into -- reading and
            // writing one attachment in a single draw is undefined.
            SDL_GPUTexture *texture = nullptr;
            GsSurface *sampled = nullptr;
            FeedbackPadding feedbackPadding;
            const GsPageSet sourcePages = textures->sourcePagesFor(state);
            // A live target that owes nothing to local memory needs no flush:
            // draws queued into it stay ahead of this one within the flush. The
            // target being drawn into is read through a snapshot taken there.
            GsSurface *const candidate = gsIsIndexedPsm(context.tex0.psm) ? nullptr
                : targets->sampleCandidate(context.tex0.tbp0, context.tex0.psm, context.tex0.tbw);
            // Judged by the texels it samples: a texture's declared size often
            // reaches past the target into the next one, where DQ8 draws.
            const auto othersTouch = [&] {
                if (!pendingDrawsTouchOthers(sourcePages, candidate))
                    return false;
                GsRegion taps;
                if (!samplesFitSurface(batch, *candidate, &taps) || taps.empty())
                    return true;
                GsPageSet pages;
                gsMarkPages(pages, candidate->base, candidate->bufferWidth, candidate->psm,
                            taps.width(), taps.height(), taps.x0, taps.y0);
                return pendingDrawsTouchOthers(pages, candidate);
            };
            const bool inOrder = candidate && candidate->cpuPatches.empty() && candidate->needsUpload.empty() &&
                                 !othersTouch();
            if (inOrder && candidate != color && samplesFitSurface(batch, *candidate)) {
                sampled = candidate;
            } else if (inOrder && canSnapshotFeedback(batch, *candidate, feedbackPadding) &&
                       prepareTail(*candidate, feedbackPadding, draw.clampedTail, tailPages)) {
                draw.snapshotOf = candidate;
            } else {
                if (pendingDrawsTouch(sourcePages) && !flushDraws())
                    return;
                if (!gsIsIndexedPsm(context.tex0.psm)) {
                    sampled = targets->findSampleSource(context.tex0.tbp0, context.tex0.psm,
                                                        context.tex0.tbw);
                }
            }
            const bool directSample = sampled && sampled != color && samplesFitSurface(batch, *sampled);
            // Current now, so the queue can take its snapshot as well.
            if (sampled && !directSample && sampled->cpuPatches.empty() && sampled->needsUpload.empty() &&
                canSnapshotFeedback(batch, *sampled, feedbackPadding) &&
                prepareTail(*sampled, feedbackPadding, draw.clampedTail, tailPages)) {
                draw.snapshotOf = sampled;
                sampled = nullptr;
            }
            const bool copyFeedback = sampled && !directSample &&
                canSnapshotFeedback(batch, *sampled, feedbackPadding);
            // Live targets have not passed through texture-cache TEXA expansion.
            const auto liveTargetTexa = [&] {
                if (context.tex0.psm == GS_PSM_CT24 || context.tex0.psm == GS_PSM_CT16 ||
                    context.tex0.psm == GS_PSM_CT16S) {
                    draw.fragmentUniforms.misc[2] = context.tex0.psm == GS_PSM_CT24 ? 1.0f : 2.0f;
                    draw.fragmentUniforms.misc[3] = static_cast<float>(
                        uint32_t(state.texa.ta0) | (uint32_t(state.texa.ta1) << 8u) |
                        (state.texa.aem ? 0x10000u : 0u));
                }
            };
            if (draw.snapshotOf) {
                if (draw.snapshotOf == color)
                    ++stats.textureFeedbackHazards;
                else
                    ++stats.texturesFromLiveTargets;
                // Bound at the flush, once the snapshot is taken.
                texture = dummyTexture;
                // The strips of one blur or channel-shuffle pass mostly read
                // pixels no earlier strip of the pass has drawn, so they can
                // share one snapshot, and then one draw call.
                const GsRegion reads = snapshotTexels(batch, *draw.snapshotOf);
                draw.snapshot = !sharesSnapshot(draw, reads, feedbackPadding, written);
                DrawBatch *taker = &draw;
                if (!draw.snapshot) {
                    size_t index = batches.size() - 1u;
                    while (!batches[index].snapshot)
                        --index;
                    taker = &batches[index];
                }
                taker->snapshotRegion.merge(reads);
                taker->snapshotPadding.merge(feedbackPadding);
                textureScale = static_cast<float>(draw.snapshotOf->scale.shaderCode());
                liveTargetTexa();
            } else if (directSample) {
                texture = sampled->texture;
                draw.source = sampled;
                if (!samplesFitSurface(batch, *sampled, &draw.sourceReads) || draw.sourceReads.empty())
                    draw.sourceReads = sampled->wholeRegion();
                textureScale = static_cast<float>(sampled->scale.shaderCode());
                ++stats.texturesFromLiveTargets;
                liveTargetTexa();
            } else if (copyFeedback) {
                if (sampled == color)
                    ++stats.textureFeedbackHazards;
                else
                    ++stats.texturesFromLiveTargets;
                texture = snapshotFeedback(*sampled, error, feedbackPadding,
                                           snapshotTexels(batch, *sampled));
                if (!texture) {
                    if (!error.empty())
                        setError(std::move(error));
                    return;
                }
                feedbackCopied = true;
                textureScale = static_cast<float>(sampled->scale.shaderCode());
                liveTargetTexa();
            } else {
                if (sampled == color && sampled != nullptr)
                    ++stats.textureFeedbackHazards;

                // Two reasons a queued batch has to land before a texture is
                // built. Building one reads local memory, so anything still
                // queued that draws into the region it reads owes it content.
                // And a full cache clears itself on the next miss, which would
                // leave every queued batch holding a released texture.
                // Nor may a texture the queue holds take new contents.
                std::string textureError;
                if (!batches.empty() &&
                    (textures->evictionImminent() || pendingDrawsTouch(textures->sourcePagesFor(state)) ||
                     textures->changeAffectsQueue(state, queueSerial, textureError))) {
                    if (!flushDraws())
                        return;
                }

                texture = textures->acquire(state, queueSerial, textureError);
                if (!texture && !textureError.empty())
                    setError(std::move(textureError));
                // A cached texture is exactly the GS's (a power of two each
                // way), so a host sampler wraps and filters it like the GS.
                // Region wrap modes and scaled 2D draws stay in the shader.
                const GsClampState wrap = gsDecodeClamp(context.clamp);
                hardwareSampling = texture && device.specialisedShaders() && linearFilter &&
                    wrap.wrapU <= kWrapClamp && wrap.wrapV <= kWrapClamp &&
                    !(state.prim.fst && color->scale.whole() > 1u);
                if (hardwareSampling)
                    draw.sampler = device.filteringSampler(wrap.wrapU == kWrapRepeat, wrap.wrapV == kWrapRepeat);
            }

            if (texture) {
                control |= kFragFlagTme;
                if (state.prim.fst)
                    control |= kFragFlagFst;
                if (context.tex0.tcc != 0u)
                    control |= kFragFlagTcc;
                if (linearFilter)
                    control |= kFragFlagLinear;
                // A sprite's UVs can span a texel more than its pixels (DQ8's
                // font: 23 texels over 22 pixels), so the GS never reaches the
                // last one. Sampling between native pixels would, and pull in
                // the neighbouring glyph as thin lines and dots.
                // Draws into a CT16 view are channel shuffles: bit-exact
                // copies of reinterpreted pixels. Filtering between native
                // pixels would blend neighbouring halfwords, so they sample
                // on the native grid too, bilinear or not.
                if (state.prim.fst && color->scale.whole() > 1u &&
                    (!state.linearFilter || color->psm == GS_PSM_CT16 || color->psm == GS_PSM_CT16S))
                    control |= kFragFlagNativeGrid |
                               (color->scale.shaderCode() << kFragTargetScaleShift);
                textureWidth = static_cast<float>(std::max<uint16_t>(state.textureWidth, 1u));
                textureHeight = static_cast<float>(std::max<uint16_t>(state.textureHeight, 1u));
                clampState = gsDecodeClamp(context.clamp);
                draw.texture = texture;
            } else {
                // A texture that cannot be built leaves the primitive drawing
                // with vertex colour alone rather than dropping it, so the
                // geometry stays visible and the count says how often.
                ++stats.untranslatedTextures;
            }
        }

        draw.fragmentUniforms.control[0] = control;
        draw.fragmentUniforms.control[1] = static_cast<uint32_t>(test.alphaTest);
        draw.fragmentUniforms.control[2] = context.tex0.tfx;
        draw.fragmentUniforms.control[3] = static_cast<uint32_t>(clampState.wrapU) |
                                           (static_cast<uint32_t>(clampState.wrapV) << 2u);
        draw.fragmentUniforms.fog[0] = static_cast<float>(state.fogR) / 255.0f;
        draw.fragmentUniforms.fog[1] = static_cast<float>(state.fogG) / 255.0f;
        draw.fragmentUniforms.fog[2] = static_cast<float>(state.fogB) / 255.0f;
        draw.fragmentUniforms.fog[3] = static_cast<float>(test.alphaReference) / 255.0f;
        draw.fragmentUniforms.textureSize[0] = textureWidth;
        draw.fragmentUniforms.textureSize[1] = textureHeight;
        draw.fragmentUniforms.textureSize[2] = 1.0f / textureWidth;
        draw.fragmentUniforms.textureSize[3] = 1.0f / textureHeight;
        draw.fragmentUniforms.region[0] = static_cast<float>(clampState.minU);
        draw.fragmentUniforms.region[1] = static_cast<float>(clampState.maxU);
        draw.fragmentUniforms.region[2] = static_cast<float>(clampState.minV);
        draw.fragmentUniforms.region[3] = static_cast<float>(clampState.maxV);
        draw.fragmentUniforms.misc[0] = scaleAlpha ? (255.0f / 128.0f) : 1.0f;
        draw.fragmentUniforms.misc[1] = textureScale;
        if (device.specialisedShaders())
            draw.pipeline.shaderVariant = gsShaderVariant(draw.fragmentUniforms, hardwareSampling);

        const GsScale targetScale = color->scale;
        draw.scissor.x = static_cast<int>(targetScale.edge(context.scissor.x0));
        draw.scissor.y = static_cast<int>(targetScale.edge(context.scissor.y0));
        draw.scissor.w = static_cast<int>(targetScale.edge(context.scissor.x1 + 1u)) - draw.scissor.x;
        draw.scissor.h = static_cast<int>(targetScale.edge(context.scissor.y1 + 1u)) - draw.scissor.y;
        if (draw.scissor.w == 0 || draw.scissor.h == 0)
            return;

        const float offsetX = static_cast<float>(context.xyoffset.ofx) / 16.0f;
        const float offsetY = static_cast<float>(context.xyoffset.ofy) / 16.0f;
        const float depthScale =
            1.0f / static_cast<float>(depthMaximumForPsm(context.zbuf.psm));

        const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());
        appendPrimitive(batch, offsetX, offsetY, depthScale,
                        static_cast<float>(1.0 / std::min(color->scale.factor(), 1.0)));
        const uint32_t addedVertices = static_cast<uint32_t>(vertices.size()) - firstVertex;
        if (addedVertices == 0u)
            return;

        ++stats.primitivesDrawn;
        stats.trianglesDrawn += addedVertices / 3u;

        // The alpha half of a source-alpha blend: the same primitives with
        // blending off, writing exact alpha only, where the colour pass wrote.
        // Colour blending here never reads destination alpha, so drawing all
        // the colour and then all the alpha matches the GS's per-primitive
        // order; with depth write off and the test widened to equality, each
        // pixel takes the alpha of the primitive that won it.
        DrawBatch alphaDraw;
        if (alphaPass) {
            alphaDraw = draw;
            alphaDraw.pipeline.blendEnabled = 0u;
            alphaDraw.pipeline.colorWriteMask = SDL_GPU_COLORCOMPONENT_A;
            alphaDraw.pipeline.depthWrite = 0u;
            if (alphaDraw.pipeline.depthCompare == SDL_GPU_COMPAREOP_GREATER) {
                alphaDraw.pipeline.depthCompare = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
                ++stats.widenedAlphaReplays;
            } else if (alphaDraw.pipeline.depthCompare == SDL_GPU_COMPAREOP_LESS) {
                alphaDraw.pipeline.depthCompare = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
                ++stats.widenedAlphaReplays;
            }
            alphaDraw.usesBlendConstant = false;
            alphaDraw.blendConstant = 0.0f;
            alphaDraw.fragmentUniforms.misc[0] = 1.0f;
            alphaDraw.overwritten = {};
            alphaDraw.snapshot = false;
        }

        pendingSurfacePages |= color->pages;
        if (depth)
            pendingSurfacePages |= depth->pages;
        if (draw.source)
            pendingSurfacePages |= draw.source->pages;
        if (draw.snapshotOf)
            pendingSurfacePages |= draw.snapshotOf->pages | tailPages;

        // Merge into the open batch when nothing about the state changed. The
        // frontend hands over one primitive at a time, so without this every
        // triangle would be its own draw call. A colour/alpha pair grows as a
        // pair.
        const size_t open = batches.size();
        if (alphaPass && open >= 2u && batches[open - 2u].sameStateAs(draw) &&
            batches[open - 1u].sameStateAs(alphaDraw)) {
            for (size_t index = open - 2u; index < open; ++index) {
                batches[index].vertexCount += addedVertices;
                batches[index].written.merge(draw.written);
                batches[index].sourceReads.merge(draw.sourceReads);
                batches[index].writtenPages |= draw.writtenPages;
            }
            notePending(draw.color, draw.writtenPages);
        } else if (!alphaPass && open >= 1u && batches.back().sameStateAs(draw)) {
            batches.back().vertexCount += addedVertices;
            batches.back().written.merge(draw.written);
            batches.back().sourceReads.merge(draw.sourceReads);
            batches.back().writtenPages |= draw.writtenPages;
            notePending(draw.color, draw.writtenPages);
        } else {
            notePending(draw.color, draw.writtenPages);
            draw.firstVertex = firstVertex;
            draw.vertexCount = addedVertices;
            batches.push_back(draw);
            ++stats.batches;
            if (alphaPass) {
                alphaDraw.firstVertex = firstVertex;
                alphaDraw.vertexCount = addedVertices;
                batches.push_back(alphaDraw);
                ++stats.batches;
            }
        }
        if (draw.snapshot)
            feedbackWritten.clear();
        if (draw.snapshotOf == color)
            feedbackWritten.merge(written);
        // Copy and consume the snapshot before another submission can change its source.
        if (feedbackCopied)
            flushDraws();
    }

    // -----------------------------------------------------------------
    // Submission
    // -----------------------------------------------------------------

    // Puts the queued vertices in the vertex buffer and says where they start.
    // They go up before everything the open command buffer holds, so a flush
    // needs no copy between its render passes.
    bool uploadVertices(uint32_t &firstByte) {
        const uint32_t bytes = static_cast<uint32_t>(vertices.size() * sizeof(GsGpuVertex));
        if (vertexBuffer && vertexBufferCapacity < bytes) {
            SDL_ReleaseGPUBuffer(device.handle(), vertexBuffer);
            vertexBuffer = nullptr;
        }
        if (!vertexBuffer) {
            SDL_GPUBufferCreateInfo info{};
            info.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
            info.size = std::max<uint32_t>(bytes, 2u * 1024u * 1024u);
            vertexBuffer = SDL_CreateGPUBuffer(device.handle(), &info);
            if (!vertexBuffer)
                return setError(std::string("SDL_CreateGPUBuffer(vertices): ") + SDL_GetError());
            vertexBufferCapacity = info.size;
            vertexBufferUsed = 0u;
        }
        // A full buffer starts over in fresh storage; draws recorded or in
        // flight keep the storage they were bound to.
        const bool full = vertexBufferUsed + bytes > vertexBufferCapacity;
        if (full)
            vertexBufferUsed = 0u;
        firstByte = vertexBufferUsed;
        vertexBufferUsed += bytes;

        SdlGpuDevice::Staging staging;
        if (!device.beginStaging(bytes, staging))
            return setError(std::string("upload staging(vertices): ") + SDL_GetError());
        std::memcpy(staging.data, vertices.data(), bytes);
        device.endStaging(staging);
        SDL_GPUCopyPass *copy = device.earlyUploads();
        if (!copy) {
            device.releaseStaging(staging);
            return setError(std::string("SDL_BeginGPUCopyPass(vertices): ") + SDL_GetError());
        }
        const SDL_GPUTransferBufferLocation source{staging.buffer, staging.offset};
        const SDL_GPUBufferRegion destination{vertexBuffer, firstByte, bytes};
        SDL_UploadToGPUBuffer(copy, &source, &destination, full);
        device.releaseStaging(staging);
        return true;
    }

    // One render pass of a flush: batches [first, end) into `color`.
    struct PassPlan {
        size_t first = 0u, end = 0u;
        GsSurface *color = nullptr;
        GsSurface *depth = nullptr;
        // Everything the batches can touch, in GS pixels.
        GsRegion area;
        // More targets of the same size: all or none.
        std::array<SDL_GPUTexture *, GsPipelineKey::kPassAttachments - 1u> others{};
        // What they hold matters; else they start empty.
        bool keepsOthers = false;
    };
    std::vector<PassPlan> passes;

    // Targets that live for one flush, all the same to the GS.
    struct SpareTarget {
        uint32_t width, height;
        SDL_GPUTexture *texture;
        bool taken;
    };
    std::vector<SpareTarget> spareTargets;

    SDL_GPUTexture *spareTarget(uint32_t width, uint32_t height) {
        for (SpareTarget &spare : spareTargets) {
            if (!spare.taken && spare.width == width && spare.height == height) {
                spare.taken = true;
                return spare.texture;
            }
        }
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        SDL_GPUTexture *texture = SDL_CreateGPUTexture(device.handle(), &info);
        if (texture)
            spareTargets.push_back({width, height, texture, true});
        return texture;
    }

    // The GS pixels a pass wipes before it draws anything else into them:
    // plain sprites side by side, at the start of its first batch.
    GsRegion wipedFirst(const PassPlan &plan) const {
        const DrawBatch &batch = batches[plan.first];
        const GsPipelineKey &key = batch.pipeline;
        if (batch.blur != 0u || (batch.fragmentUniforms.control[0] & (kFragFlagTme | kFragFlagFge | kFragFlagAte)) != 0u ||
            key.blendEnabled != 0u || key.colorWriteMask != 0xfu ||
            (key.hasDepth != 0u && key.depthCompare != SDL_GPU_COMPAREOP_ALWAYS))
            return {};
        double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
        for (uint32_t i = 0u; i + 6u <= batch.vertexCount; i += 6u) {
            const GsGpuVertex *v = &vertices[batch.firstVertex + i];
            // As quad() lays out a sprite.
            if (v[1].x != v[2].x || v[1].y != v[0].y || v[5].x != v[0].x || v[5].y != v[2].y)
                break;
            if (i == 0u)
                x0 = v[0].x, y0 = v[0].y, x1 = v[2].x, y1 = v[2].y;
            else if (v[0].x == x1 && v[0].y == y0 && v[2].y == y1)
                x1 = v[2].x;
            else
                break;
        }
        const double factor = batch.color->scale.factor();
        const SDL_Rect &clip = batch.scissor;
        x0 = std::max(x0, clip.x / factor), x1 = std::min(x1, (clip.x + clip.w) / factor);
        y0 = std::max(y0, clip.y / factor), y1 = std::min(y1, (clip.y + clip.h) / factor);
        if (!(x1 > x0) || !(y1 > y0))
            return {};
        return {uint32_t(std::ceil(x0)), uint32_t(std::ceil(y0)), uint32_t(std::ceil(x1)), uint32_t(std::ceil(y1))};
    }

    // Fewer passes through several targets at once. DQ8 draws each character
    // into one layer, copies it onto the picture and wipes the layer for the
    // next one: two passes each, eleven times over in the forest. The
    // characters test each other's depth but read nothing of the picture, so
    // they are drawn first, three to a pass, each into the layer as ever and
    // also into a target of its own; then all the copies, each from its own.
    // The other case is a row of small targets drawn one after another.
    // DQ8_GFX_ONE_TARGET=1: none of this.
    bool gatherLayers() {
        static const bool off = std::getenv("DQ8_GFX_ONE_TARGET") != nullptr;
        if (off || !device.specialisedShaders() || exactFeedback() || passes.size() < 2u)
            return true;
        constexpr size_t kOthers = GsPipelineKey::kPassAttachments - 1u;
        for (SpareTarget &spare : spareTargets)
            spare.taken = false;

        std::vector<DrawBatch> ordered;
        std::vector<PassPlan> plans;
        ordered.reserve(batches.size());
        const auto take = [&](const PassPlan &plan) {
            ordered.insert(ordered.end(), batches.begin() + plan.first, batches.begin() + plan.end);
        };
        const auto plain = [&](const PassPlan &plan) {
            return plan.color->texture != nullptr &&
                   std::all_of(batches.begin() + plan.first, batches.begin() + plan.end, [](const DrawBatch &batch) {
                       return batch.blur == 0u && !batch.snapshotOf &&
                              batch.pipeline.colorFormat == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
                   });
        };
        const auto reads = [&](const PassPlan &plan, const GsSurface *surface) {
            return std::any_of(batches.begin() + plan.first, batches.begin() + plan.end,
                               [surface](const DrawBatch &batch) { return batch.source == surface; });
        };
        const auto sameSize = [](const GsSurface *a, const GsSurface *b) {
            return a->width == b->width && a->height == b->height && a->scale == b->scale;
        };

        for (size_t at = 0u; at < passes.size();) {
            const PassPlan &first = passes[at];
            // Layer and copy, layer and copy... `pairs` of them.
            size_t pairs = 0u;
            if (at + 3u < passes.size() && passes[at + 1u].color != first.color) {
                GsSurface *const layer = first.color, *const picture = passes[at + 1u].color;
                const GsSurface *depth = nullptr;
                for (size_t i = at; i + 1u < passes.size(); i += 2u) {
                    const PassPlan &draws = passes[i], &copies = passes[i + 1u];
                    if (draws.color != layer || copies.color != picture || !plain(draws) || !plain(copies) ||
                        reads(draws, layer) || reads(draws, picture) || reads(copies, picture) || !reads(copies, layer) ||
                        (draws.depth && depth && draws.depth != depth))
                        break;
                    if (draws.depth)
                        depth = draws.depth;
                    ++pairs;
                    // The next characters may change the depth this tests, or
                    // the copy reads more of the layer than was drawn anew.
                    const GsRegion wiped = wipedFirst(draws);
                    if (copies.depth || !std::all_of(batches.begin() + copies.first, batches.begin() + copies.end,
                                                     [&](const DrawBatch &batch) {
                                                         return batch.source != layer || wiped.contains(batch.sourceReads);
                                                     }))
                        break;
                }
            }
            if (pairs >= 2u) {
                std::vector<SDL_GPUTexture *> own(pairs);
                // The last one can be read where it was drawn.
                for (size_t i = 0u; i + 1u < pairs; i += kOthers) {
                    PassPlan plan{ordered.size(), 0u, first.color, nullptr, {}};
                    plan.keepsOthers = false;
                    for (size_t k = 0u; k < kOthers; ++k) {
                        plan.others[k] = spareTarget(first.color->scale.size(first.color->width),
                                                     first.color->scale.size(first.color->height));
                        if (!plan.others[k])
                            return setError(std::string("SDL_CreateGPUTexture(layer): ") + SDL_GetError());
                        if (i + k + 1u < pairs)
                            own[i + k] = plan.others[k];
                    }
                    const size_t end = i + kOthers + 1u >= pairs ? pairs : i + kOthers;
                    for (size_t pair = i; pair < end; ++pair) {
                        const PassPlan &draws = passes[at + 2u * pair];
                        const size_t from = ordered.size();
                        take(draws);
                        for (size_t k = from; k < ordered.size(); ++k) {
                            ordered[k].pipeline.manyTargets = 1u;
                            ordered[k].pipeline.secondTarget = own[pair] ? uint8_t(pair - i + 1u) : uint8_t(0u);
                        }
                        if (draws.depth)
                            plan.depth = draws.depth;
                        plan.area.merge(draws.area);
                    }
                    plan.end = ordered.size();
                    plans.push_back(plan);
                }
                PassPlan plan{ordered.size(), 0u, passes[at + 1u].color, nullptr, {}};
                for (size_t pair = 0u; pair < pairs; ++pair) {
                    const PassPlan &copies = passes[at + 2u * pair + 1u];
                    const size_t from = ordered.size();
                    take(copies);
                    for (size_t k = from; k < ordered.size(); ++k)
                        if (ordered[k].source == first.color)
                            ordered[k].sourceCopy = own[pair];
                    if (copies.depth)
                        plan.depth = copies.depth;
                    plan.area.merge(copies.area);
                }
                plan.end = ordered.size();
                plans.push_back(plan);
                at += 2u * pairs;
                continue;
            }

            size_t row = 0u;
            while (row < GsPipelineKey::kPassAttachments && at + row < passes.size()) {
                const PassPlan &plan = passes[at + row];
                if (plan.depth || !plain(plan) || !sameSize(plan.color, first.color))
                    break;
                bool apart = true;
                for (size_t k = 0u; k < row; ++k)
                    apart = apart && passes[at + k].color != plan.color && !reads(plan, passes[at + k].color) &&
                            !reads(passes[at + k], plan.color);
                if (!apart)
                    break;
                ++row;
            }
            PassPlan plan = first;
            plan.first = ordered.size();
            take(first);
            if (row >= 2u) {
                plan.keepsOthers = true;
                for (size_t k = 0u; k < kOthers; ++k) {
                    plan.others[k] = k + 1u < row ? passes[at + k + 1u].color->texture
                                                  : spareTarget(first.color->scale.size(first.color->width),
                                                                first.color->scale.size(first.color->height));
                    if (!plan.others[k])
                        return setError(std::string("SDL_CreateGPUTexture(layer): ") + SDL_GetError());
                }
                for (DrawBatch *batch = &ordered[plan.first]; batch != ordered.data() + ordered.size(); ++batch)
                    batch->pipeline.manyTargets = 1u;
                for (size_t k = 1u; k < row; ++k) {
                    const size_t from = ordered.size();
                    take(passes[at + k]);
                    for (size_t b = from; b < ordered.size(); ++b) {
                        ordered[b].pipeline.manyTargets = 1u;
                        ordered[b].pipeline.secondTarget = uint8_t(k);
                        ordered[b].pipeline.firstTarget = 0u;
                    }
                    plan.area.merge(passes[at + k].area);
                }
                at += row;
            } else {
                ++at;
            }
            plan.end = ordered.size();
            plans.push_back(plan);
        }
        batches = std::move(ordered);
        passes = std::move(plans);
        return true;
    }

    // Cuts the queue into as few passes as its order allows. A batch without
    // depth joins one that has it (testing nothing, writing nothing): DQ8
    // clears a layer without depth and then draws into it with depth.
    void planPasses() {
        passes.clear();
        const auto depthFits = [](const GsSurface *depth, const GsSurface *color) {
            return !depth || (depth->width >= color->width && depth->height >= color->height);
        };
        for (size_t i = 0u; i < batches.size(); ++i) {
            const DrawBatch &batch = batches[i];
            PassPlan *open = passes.empty() ? nullptr : &passes.back();
            const bool joins = open && !batch.snapshot && open->color == batch.color &&
                (open->depth == batch.depth ||
                 ((!open->depth || !batch.depth) &&
                  depthFits(open->depth ? open->depth : batch.depth, batch.color)));
            if (!joins) {
                passes.push_back({i, i, batch.color, batch.depth, {}});
                open = &passes.back();
            }
            if (batch.depth)
                open->depth = batch.depth;
            open->end = i + 1u;
            open->area.merge(batch.written);
        }
    }

    // DQ8 counts shadow volumes into a layer's colour: a triangle adds one, the
    // next takes one away, hundreds of times over. Neither kind reads anything
    // the other changes but the count itself, so runs of them are gathered into
    // one draw of each. A 0..255 count that starts mid-range could only come
    // out different by reaching an end of the range, so a run adds or takes no
    // more than kMaxRun at a time.
    static bool countsInto(const DrawBatch &batch) {
        const GsPipelineKey &key = batch.pipeline;
        return key.blendEnabled != 0u && key.depthWrite == 0u && !batch.source && !batch.snapshotOf &&
               (batch.fragmentUniforms.control[0] & (kFragFlagTme | kFragFlagFge)) == 0u &&
               key.sourceFactor != SDL_GPU_BLENDFACTOR_ZERO &&
               key.destinationFactor == SDL_GPU_BLENDFACTOR_ONE &&
               (key.blendOperation == SDL_GPU_BLENDOP_ADD || key.blendOperation == SDL_GPU_BLENDOP_REVERSE_SUBTRACT);
    }

    void gatherCounts() {
        constexpr uint32_t kMaxRun = 64u * 3u;
        size_t out = 0u;
        for (size_t i = 0u; i < batches.size();) {
            // A run: batches of exactly two states, nothing else between them.
            // The alpha they store must be the same throughout, since the last
            // one drawn is the one that stays.
            size_t end = i;
            const float alpha = countsInto(batches[i]) ? vertices[batches[i].firstVertex].a : 0.0f;
            const auto sameAlpha = [&](const DrawBatch &batch) {
                for (uint32_t v = 0u; v < batch.vertexCount; ++v)
                    if (vertices[batch.firstVertex + v].a != alpha)
                        return false;
                return true;
            };
            const DrawBatch *kinds[2] = {};
            uint32_t vertexCounts[2] = {};
            const auto kindOf = [&](const DrawBatch &batch) {
                for (int kind = 0; kind < 2; ++kind) {
                    if (!kinds[kind] || kinds[kind]->sameStateAs(batch))
                        return kind;
                }
                return -1;
            };
            for (; end < batches.size() && countsInto(batches[end]) && sameAlpha(batches[end]); ++end) {
                const int kind = kindOf(batches[end]);
                if (kind < 0 || vertexCounts[kind] + batches[end].vertexCount > kMaxRun)
                    break;
                if (!kinds[kind])
                    kinds[kind] = &batches[end];
                vertexCounts[kind] += batches[end].vertexCount;
            }
            if (end - i <= 2u) {
                const size_t keep = std::max(end, i + 1u);
                for (; i < keep; ++i, ++out)
                    if (out != i)
                        batches[out] = batches[i];
                continue;
            }
            DrawBatch gathered[2];
            for (int kind = 0; kind < 2 && kinds[kind]; ++kind) {
                gathered[kind] = *kinds[kind];
                gathered[kind].firstVertex = static_cast<uint32_t>(vertices.size());
                gathered[kind].vertexCount = 0u;
                gathered[kind].writtenPages.reset();
                gathered[kind].written.clear();
                for (size_t k = i; k < end; ++k) {
                    if (!kinds[kind]->sameStateAs(batches[k]))
                        continue;
                    for (uint32_t v = 0u; v < batches[k].vertexCount; ++v)
                        vertices.push_back(vertices[batches[k].firstVertex + v]);
                    gathered[kind].vertexCount += batches[k].vertexCount;
                    gathered[kind].written.merge(batches[k].written);
                    gathered[kind].writtenPages |= batches[k].writtenPages;
                }
            }
            const int count = kinds[1] ? 2 : 1;
            for (int kind = 0; kind < count; ++kind)
                batches[out++] = gathered[kind];
            i = end;
        }
        batches.resize(out);
    }

    // One layer of a blur (see sameBlurLayer): sprites side by side that add
    // the target to itself, all moved and dimmed alike.
    struct BlurLayer {
        double x0, y0, x1, y1;     // of the sprites, before the scissor
        double s0, t0, s1, t1;     // texels at those corners
        float color[4];
        SDL_Rect clip;             // in texture pixels

        // The sprite goes on where the layer ends. Corners are given to a
        // sixteenth of a texel.
        bool extend(const BlurLayer &sprite) {
            const double slope = (s1 - s0) / (x1 - x0), next = (sprite.s1 - sprite.s0) / (sprite.x1 - sprite.x0);
            if (sprite.x0 != x1 || sprite.s0 != s1 || sprite.y0 != y0 || sprite.y1 != y1 || sprite.t0 != t0 ||
                sprite.t1 != t1 || std::abs(slope - next) * (sprite.x1 - sprite.x0) > 0.13 ||
                !std::equal(color, color + 4, sprite.color) || !SDL_RectsEqual(&clip, &sprite.clip))
                return false;
            x1 = sprite.x1;
            s1 = sprite.s1;
            return true;
        }

        GsBlurUniforms::Layer uniforms(double factor) const {
            const double scaleX = (s1 - s0) / (x1 - x0), scaleY = (t1 - t0) / (y1 - y0);
            // A position is the middle of a texture pixel, in GS pixels.
            return {{float(scaleX), float(scaleY), float(s0 - scaleX * x0), float(t0 - scaleY * y0)},
                    {float(std::max(x0, clip.x / factor - 0.5)), float(std::max(y0, clip.y / factor - 0.5)),
                     float(std::min(x1, (clip.x + clip.w) / factor - 0.5)),
                     float(std::min(y1, (clip.y + clip.h) / factor - 0.5))},
                    {color[0], color[1], color[2], color[3]}};
        }
    };

    // Adds a batch's sprites to the layers before it, or to new ones. False:
    // it is something else.
    bool readBlurLayers(const DrawBatch &batch, std::vector<BlurLayer> &layers) const {
        const GsPipelineKey &key = batch.pipeline;
        const uint32_t *control = batch.fragmentUniforms.control;
        constexpr uint32_t kFlags = kFragFlagTme | kFragFlagFst | kFragFlagTcc | kFragFlagLinear;
        if (!batch.color || batch.snapshotOf != batch.color || batch.clampedTail || batch.color->psm != GS_PSM_CT32 ||
            batch.color->scale.whole() != 1u || batch.depth || key.blendEnabled == 0u || key.colorWriteMask != 0xfu ||
            key.blendOperation != SDL_GPU_BLENDOP_ADD || key.destinationFactor != SDL_GPU_BLENDFACTOR_ONE ||
            (key.sourceFactor != SDL_GPU_BLENDFACTOR_ONE && key.sourceFactor != SDL_GPU_BLENDFACTOR_CONSTANT_COLOR) ||
            (control[0] & 127u) != kFlags || control[2] != kTexModulate || batch.fragmentUniforms.misc[2] != 0.0f ||
            batch.vertexCount == 0u || batch.vertexCount % 6u != 0u)
            return false;
        const float dim = (batch.usesBlendConstant ? batch.blendConstant : 1.0f) * 255.0f / 128.0f;
        const size_t before = layers.size();
        BlurLayer open = layers.empty() ? BlurLayer{} : layers.back();
        for (uint32_t i = 0u; i < batch.vertexCount; i += 6u) {
            const GsGpuVertex &a = vertices[batch.firstVertex + i], &b = vertices[batch.firstVertex + i + 2u];
            const BlurLayer sprite{a.x, a.y, b.x, b.y, a.s, a.t, b.s, b.t,
                                   {b.r * dim, b.g * dim, b.b * dim, b.a * 255.0f / 128.0f}, batch.scissor};
            // A triangle pair of something else has its corners elsewhere.
            if (vertices[batch.firstVertex + i + 1u].x != b.x || vertices[batch.firstVertex + i + 1u].y != a.y ||
                !(b.x - a.x >= 1.0f) || !(b.y - a.y >= 1.0f)) {
                layers.resize(before);
                if (before != 0u)
                    layers.back() = open;
                return false;
            }
            if (layers.empty() || !layers.back().extend(sprite))
                layers.push_back(sprite);
        }
        return true;
    }

    // Draws up to GsBlurUniforms::kMaxLayers layers of a blur in one pass
    // (gs_blur_taps.frag) instead of one pass and one copy of the target each:
    // the forest's glow has twenty and its shadows six. DQ8_GFX_BLUR_LAYERS=n:
    // at most n in a pass, 1 for the passes one by one.
    void gatherBlurs() {
        static const uint32_t most = [] {
            const char *value = std::getenv("DQ8_GFX_BLUR_LAYERS");
            return value ? static_cast<uint32_t>(std::clamp(std::atoi(value), 1, int(GsBlurUniforms::kMaxLayers)))
                         : GsBlurUniforms::kMaxLayers;
        }();
        if (!device.specialisedShaders() || exactFeedback() || most < 2u)
            return;
        size_t out = 0u;
        std::vector<BlurLayer> layers;
        for (size_t i = 0u; i < batches.size();) {
            layers.clear();
            size_t end = i;
            const DrawBatch &first = batches[i];
            while (end < batches.size() && batches[end].color == first.color && readBlurLayers(batches[end], layers))
                ++end;
            // Their passes take the batches' place. Shared evenly, every pass has two layers or more, except three
            // layers two at a time.
            const size_t passCount = (layers.size() + most - 1u) / most;
            if (layers.size() < 2u || passCount > end - i || (most == 2u && layers.size() % 2u != 0u)) {
                const size_t keep = std::max(end, i + 1u);
                for (; i < keep; ++i, ++out)
                    if (out != i)
                        batches[out] = batches[i];
                continue;
            }
            // One batch stands for them all until they are told apart.
            DrawBatch whole = first;
            whole.snapshot = true;
            whole.snapshotRegion = first.color->wholeRegion();
            for (size_t k = i + 1u; k < end; ++k) {
                whole.written.merge(batches[k].written);
                whole.writtenPages |= batches[k].writtenPages;
                whole.snapshotPadding.merge(batches[k].snapshotPadding);
            }
            // What follows may have shared the last layer's copy.
            if (end < batches.size() && !batches[end].snapshot && batches[end].snapshotOf == whole.snapshotOf) {
                batches[end].snapshot = true;
                batches[end].snapshotRegion = whole.snapshotRegion;
                batches[end].snapshotPadding = whole.snapshotPadding;
            }
            size_t next = 0u;
            for (size_t pass = 0u; pass < passCount; ++pass) {
                const size_t count = (layers.size() - next + passCount - pass - 1u) / (passCount - pass);
                DrawBatch merged = whole;
                merged.fragmentUniforms = {};
                GsBlurUniforms uniforms;
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (size_t k = 0u; k < count; ++k) {
                    const auto &layer = uniforms.layers[k] = layers[next + k].uniforms(whole.color->scale.factor());
                    x0 = std::min(x0, layer.area[0]), y0 = std::min(y0, layer.area[1]);
                    x1 = std::max(x1, layer.area[2]), y1 = std::max(y1, layer.area[3]);
                }
                next += count;
                blurLayers.push_back(uniforms);
                merged.blur = static_cast<uint32_t>(blurLayers.size());
                merged.pipeline = {};
                merged.pipeline.colorFormat = whole.pipeline.colorFormat;
                merged.pipeline.depthFormat = whole.pipeline.depthFormat;
                merged.pipeline.depthCompare = SDL_GPU_COMPAREOP_ALWAYS;
                merged.pipeline.sourceFactor = SDL_GPU_BLENDFACTOR_ONE;
                merged.pipeline.destinationFactor = SDL_GPU_BLENDFACTOR_ZERO;
                merged.pipeline.blendOperation = SDL_GPU_BLENDOP_ADD;
                merged.pipeline.shaderVariant = GsShaderVariant::kBlurTaps | static_cast<uint32_t>(count) |
                    (merged.color->scale.shaderCode() << GsShaderVariant::kSourceScaleShift);
                merged.usesBlendConstant = false;
                merged.sampler = device.filteringSampler(false, false);
                merged.firstVertex = static_cast<uint32_t>(vertices.size());
                merged.vertexCount = 6u;
                const float corners[6][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y0}, {x1, y1}, {x0, y1}};
                for (const auto &corner : corners) {
                    GsGpuVertex vertex{};
                    vertex.x = vertex.s = corner[0];
                    vertex.y = vertex.t = corner[1];
                    vertices.push_back(vertex);
                }
                batches[out++] = merged;
            }
            i = end;
        }
        batches.resize(out);
    }

    // The picture gets its pixels back after all.
    bool fillPicture() {
        GsSurface *const surface = std::exchange(unfilled, nullptr);
        std::string error;
        return !surface || targets->fillFromOther(*surface, error) || setError(std::move(error));
    }

    bool flushDraws() {
        if (batches.empty()) {
            vertices.clear();
            return fillPicture();
        }
        if (!device.valid())
            return setError("SDL GPU device is not available");

        // Every target must agree with local memory before it is drawn into.
        std::string error;
        for (DrawBatch &batch : batches) {
            // The first queued primitive can replace every pixel an upload would supply.
            if (batch.color && batch.overwritten.contains(batch.color->needsUpload))
                batch.color->needsUpload.clear();
            if (batch.color && !targets->refresh(*batch.color, error))
                return setError(std::move(error));
            // A sampled target that grew since the batch was queued reloads here too.
            for (GsSurface *sampled : {batch.source, batch.snapshotOf})
                if (sampled && !targets->refresh(*sampled, error))
                return setError(std::move(error));
        }

        SDL_GPUCommandBuffer *commands = device.commands();
        if (!commands)
            return setError(std::string("SDL_AcquireGPUCommandBuffer(draw): ") + SDL_GetError());
        gatherCounts();
        gatherBlurs();
        planPasses();
        // The queue was empty when the picture lost its pixels.
        if (unfilled && passes.front().color == unfilled && wipedFirst(passes.front()).contains(unfilled->wholeRegion()))
            unfilled = nullptr;
        if (!fillPicture())
            return false;
        if (!gatherLayers())
            return false;
        uint32_t firstVertexByte = 0u;
        if (!uploadVertices(firstVertexByte))
            return false;

        SDL_GPURenderPass *pass = nullptr;
        GsPageSet drawnPages, drawnColorPages;

        auto endPass = [&]() {
            if (pass) {
                SDL_EndGPURenderPass(pass);
                pass = nullptr;
            }
        };

        // The snapshot the batches of a pass share.
        SDL_GPUTexture *snapshotTexture = nullptr;
        for (const PassPlan &plan : passes)
        for (size_t index = plan.first; index < plan.end; ++index) {
            const DrawBatch &batch = batches[index];
            if (index == plan.first) {
                endPass();
                if (batch.snapshot) {
                    snapshotTexture = recordSnapshot(*batch.snapshotOf, batch.snapshotRegion,
                                                     batch.snapshotPadding, error);
                    if (!snapshotTexture)
                        return setError(std::move(error));
                }
                SDL_GPUColorTargetInfo colorInfo[GsPipelineKey::kPassAttachments]{};
                colorInfo[0].texture = plan.color->texture;
                colorInfo[0].load_op = SDL_GPU_LOADOP_LOAD;
                colorInfo[0].store_op = SDL_GPU_STOREOP_STORE;
                for (size_t k = 0u; k < plan.others.size(); ++k) {
                    colorInfo[k + 1u].texture = plan.others[k];
                    colorInfo[k + 1u].load_op = plan.keepsOthers ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
                    colorInfo[k + 1u].store_op = SDL_GPU_STOREOP_STORE;
                }

                SDL_GPUDepthStencilTargetInfo depthInfo{};
                const bool clearsDepth = plan.depth && plan.depth->undefined;
                if (plan.depth) {
                    depthInfo.texture = plan.depth->texture;
                    // A depth surface is never read back from local memory, so
                    // the first pass that touches one starts it at the far
                    // plane: GS Z counts up towards the viewer.
                    depthInfo.load_op = clearsDepth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                    depthInfo.clear_depth = 0.0f;
                    depthInfo.store_op = SDL_GPU_STOREOP_STORE;
                    depthInfo.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                    depthInfo.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                    plan.depth->undefined = false;
                }

                // A clear has to reach the whole surface.
                const GsScale targetScale = plan.color->scale;
                if (!clearsDepth)
                    device.limitNextPass(targetScale.edge(plan.area.x0), targetScale.edge(plan.area.y0),
                                         targetScale.edge(plan.area.x1), targetScale.edge(plan.area.y1));
                pass = SDL_BeginGPURenderPass(commands, colorInfo,
                                              plan.others[0] ? GsPipelineKey::kPassAttachments : 1u, plan.depth ? &depthInfo : nullptr);
                if (!pass) {
                    return setError(std::string("SDL_BeginGPURenderPass: ") + SDL_GetError());
                }
                ++stats.renderPasses;
                if (batchTraceEnabled())
                    std::fprintf(stderr, "[pass] target=%05x psm=%02x depth=%s area=(%u,%u %ux%u) batches=%zu%s\n",
                                 plan.color->base, plan.color->psm, plan.depth ? "yes" : "no", plan.area.x0,
                                 plan.area.y0, plan.area.width(), plan.area.height(), plan.end - plan.first,
                                 batch.snapshot ? " snapshot" : "");

                SDL_GPUViewport viewport{};
                viewport.x = 0.0f;
                viewport.y = 0.0f;
                viewport.w = static_cast<float>(batch.color->width * targetScale.factor());
                viewport.h = static_cast<float>(batch.color->height * targetScale.factor());
                viewport.min_depth = 0.0f;
                viewport.max_depth = 1.0f;
                SDL_SetGPUViewport(pass, &viewport);

                const SDL_GPUBufferBinding binding{vertexBuffer, firstVertexByte};
                SDL_BindGPUVertexBuffers(pass, 0u, &binding, 1u);
            }
            SDL_GPUTexture *sampledTexture = batch.snapshotOf ? snapshotTexture
                : batch.sourceCopy ? batch.sourceCopy
                : batch.source ? batch.source->texture : batch.texture;
            GsPipelineKey pipelineKey = batch.pipeline;
            if (plan.depth && !batch.depth) {
                pipelineKey.hasDepth = 1u;
                pipelineKey.depthCompare = SDL_GPU_COMPAREOP_ALWAYS;
                pipelineKey.depthWrite = 0u;
            }

            SDL_GPUGraphicsPipeline *pipeline = device.pipeline(pipelineKey, error);
            if (!pipeline) {
                endPass();
                return setError(std::move(error));
            }
            SDL_BindGPUGraphicsPipeline(pass, pipeline);
            SDL_SetGPUScissor(pass, &batch.scissor);
            if (batch.usesBlendConstant) {
                const SDL_FColor constant{batch.blendConstant, batch.blendConstant,
                                          batch.blendConstant, batch.blendConstant};
                SDL_SetGPUBlendConstants(pass, constant);
            }

            const SDL_GPUTextureSamplerBinding textureBinding{
                sampledTexture ? sampledTexture : dummyTexture, batch.sampler};
            SDL_BindGPUFragmentSamplers(pass, 0u, &textureBinding, 1u);

            SDL_PushGPUVertexUniformData(commands, 0u, &batch.vertexUniforms,
                                         sizeof(batch.vertexUniforms));
            if (batch.blur != 0u)
                SDL_PushGPUFragmentUniformData(commands, 0u, &blurLayers[batch.blur - 1u], sizeof(GsBlurUniforms));
            else
                SDL_PushGPUFragmentUniformData(commands, 0u, &batch.fragmentUniforms,
                                               sizeof(batch.fragmentUniforms));
            SDL_DrawGPUPrimitives(pass, batch.vertexCount, 1u, batch.firstVertex, 0u);
            ++stats.drawCalls;

            if (batchTraceEnabled()) {
                std::fprintf(
                    stderr,
                    "[batch] target=%05x psm=%02x %ux%u depth=%s verts=%u tme=%d "
                    "ate=%d atst=%u aref=%.0f tfx=%u blend=%d src=%u dst=%u op=%u "
                    "mask=%x zcmp=%u zwrite=%d scissor=(%d,%d %dx%d)\n",
                    batch.color->base, batch.color->psm, batch.color->width,
                    batch.color->height, batch.depth ? "yes" : "no", batch.vertexCount,
                    (batch.fragmentUniforms.control[0] & kFragFlagTme) != 0u,
                    (batch.fragmentUniforms.control[0] & kFragFlagAte) != 0u,
                    batch.fragmentUniforms.control[1],
                    batch.fragmentUniforms.fog[3] * 255.0f,
                    batch.fragmentUniforms.control[2], batch.pipeline.blendEnabled,
                    batch.pipeline.sourceFactor, batch.pipeline.destinationFactor,
                    batch.pipeline.blendOperation, batch.pipeline.colorWriteMask,
                    batch.pipeline.depthCompare, batch.pipeline.depthWrite,
                    batch.scissor.x, batch.scissor.y, batch.scissor.w, batch.scissor.h);
            }

            targets->markDrawn(*batch.color, batch.written);
            (gsByteLanes(batch.color->psm) == kGsColorBytes ? drawnColorPages : drawnPages) |= batch.writtenPages;
        }

        endPass();
        if (!device.finishCommands())
            return setError(std::string("SDL_SubmitGPUCommandBuffer(draw): ") + SDL_GetError());
        clearBatches();
        vertices.clear();

        // Drawing into a render target changes what a texture built from that
        // region should contain. Without this the cache keeps serving the copy
        // it made earlier, which is how a render-to-texture blit ends up
        // showing the frame before last -- or, on the first frame, nothing.
        if (textures && drawnPages.any())
            textures->invalidate(drawnPages, GsTextureCache::InvalidationSource::Draw);
        if (textures && drawnColorPages.any())
            textures->invalidate(drawnColorPages, GsTextureCache::InvalidationSource::Draw, kGsColorBytes);
        return true;
    }

    bool clearSurface(GsSurface &surface, float r, float g, float b, float a) {
        SDL_GPUCommandBuffer *commands = device.commands();
        if (!commands)
            return setError(std::string("SDL_AcquireGPUCommandBuffer(clear): ") + SDL_GetError());
        SDL_GPUColorTargetInfo info{};
        info.texture = surface.texture;
        info.load_op = SDL_GPU_LOADOP_CLEAR;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = SDL_FColor{r, g, b, a};
        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &info, 1u, nullptr);
        if (!pass) {
            return setError(std::string("SDL_BeginGPURenderPass(clear): ") + SDL_GetError());
        }
        SDL_EndGPURenderPass(pass);
        if (!device.finishCommands())
            return setError(std::string("SDL_SubmitGPUCommandBuffer(clear): ") + SDL_GetError());
        // A clear covers the whole surface and supersedes any pending upload.
        surface.needsUpload.clear();
        surface.cpuPatches.clear();
        targets->markDrawn(surface, surface.wholeRegion());
        return true;
    }

    // -----------------------------------------------------------------
    // Presentation
    // -----------------------------------------------------------------

    // Reads one CRT read circuit into a tightly packed RGBA8 image at `factor`
    // times its GS size. Preferring the render target over local memory is
    // what makes 4K real: nothing is downsampled on the way to the screen.
    void readCircuit(const GSPresentationRequest &request,
                     const GsDisplaySetup &setup,
                     bool halfHeightSource,
                     bool allowPreferred,
                     GsScale factor,
                     std::vector<uint8_t> &out,
                     uint32_t &sourceFbp,
                     bool &usedPreferred) {
        const uint32_t width = factor.size(setup.width);
        const uint32_t height = factor.size(setup.height);
        out.assign(static_cast<size_t>(width) * height * 4u, 0u);

        uint32_t sourceBase = setup.fbp << 5u;
        uint32_t sourceWidth = setup.fbw;
        uint32_t sourcePsm = setup.psm;
        uint32_t originX = setup.originX;
        uint32_t originY = setup.originY;
        sourceFbp = setup.fbp;
        usedPreferred = false;

        // The frontend can point at the context frame that actually holds the
        // image when the CRTC's own DISPFB has not caught up.
        if (allowPreferred && request.hasPreferredSource &&
            request.preferredDestFbp == setup.fbp &&
            gsIsColorFramePsm(request.preferredSource.psm)) {
            sourceBase = request.preferredSource.fbp;
            sourceWidth = std::max<uint32_t>(request.preferredSource.fbw, 1u);
            sourcePsm = request.preferredSource.psm;
            originX = 0u;
            originY = 0u;
            sourceFbp = request.preferredSource.fbp;
            usedPreferred = true;
        }
        if (!gsIsColorFramePsm(sourcePsm))
            return;

        // FFMD=1 reads a half-height buffer, so each source row covers two
        // output rows.
        auto nativeRowFor = [&](uint32_t y) {
            const uint32_t nativeY = factor.gsPixel(y);
            return originY + (halfHeightSource ? nativeY / 2u : nativeY);
        };
        // Output row y maps to native row y/factor; the sub-row index is kept
        // so an enlarged source contributes all of its detail.
        auto sourceRowFor = [&](uint32_t y) {
            return factor.reduced() ? factor.holder(nativeRowFor(y))
                                    : nativeRowFor(y) * factor.times + y % factor.times;
        };

        // DQ8_GFX_PRESENT_FROM_MEMORY forces the local-memory path, which is
        // what the software backend reads. It answers "is the difference in
        // what was drawn, or in how it was read back for display" in one run.
        static const bool forceMemoryPath = [] {
            const char *value = std::getenv("DQ8_GFX_PRESENT_FROM_MEMORY");
            return value != nullptr && *value != '\0';
        }();

        GsSurface *surface = forceMemoryPath
                                 ? nullptr
                                 : targets->findColorSurface(sourceBase, sourcePsm);
        // Host transfers can replace a cached target without another draw.
        // Read local memory until that target has consumed the new pixels.
        if (surface && !surface->undefined && surface->scale == factor &&
            surface->needsUpload.empty()) {
            std::vector<uint8_t> scaled;
            std::string error;
            if (downloadSurfaceScaled(*surface, scaled, error)) {
                const uint32_t scaledWidth = factor.size(surface->width);
                const uint32_t scaledHeight = factor.size(surface->height);
                for (uint32_t y = 0u; y < height; ++y) {
                    const uint32_t sourceRow = sourceRowFor(y);
                    if (sourceRow >= scaledHeight)
                        break;
                    uint8_t *destination = out.data() + static_cast<size_t>(y) * width * 4u;
                    const uint8_t *source =
                        scaled.data() + static_cast<size_t>(sourceRow) * scaledWidth * 4u;
                    for (uint32_t x = 0u; x < width; ++x) {
                        const uint32_t sourceColumn = factor.edge(originX) + x;
                        if (sourceColumn >= scaledWidth)
                            break;
                        std::memcpy(destination + x * 4u, source + sourceColumn * 4u, 4u);
                        // A render target is RGBA8 whatever it represents, so
                        // it still carries the alpha the draws wrote. The GS
                        // buffer it stands for may have nowhere to keep that:
                        // CT24 has no alpha at all, and CT16 has one bit. The
                        // PCRTC blends the two circuits using this value, so
                        // handing it the leftover would tint every pixel the
                        // buffer's own format would have discarded.
                        destination[x * 4u + 3u] =
                            displayAlphaForPsm(sourcePsm, destination[x * 4u + 3u]);
                    }
                }
                return;
            }
            setError(std::move(error));
        }

        // Nothing owns the buffer on the GPU -- it was filled by transfers,
        // which is exactly how DQ8 shows a movie frame. Make sure any target
        // that owns part of it has resolved, then read local memory.
        GsPageSet pages;
        gsMarkPages(pages, sourceBase, sourceWidth, sourcePsm,
                    originX + setup.width, originY + setup.height);
        std::string error;
        if (!targets->resolve(pages, error, gsByteLanes(sourcePsm)))
            setError(std::move(error));

        for (uint32_t y = 0u; y < height; ++y) {
            const uint32_t sourceRow = nativeRowFor(y);
            uint8_t *destination = out.data() + static_cast<size_t>(y) * width * 4u;
            for (uint32_t x = 0u; x < width; ++x) {
                const uint32_t value =
                    vram.read(sourcePsm, sourceBase, sourceWidth, originX + factor.gsPixel(x), sourceRow);
                unpackDisplayColor(sourcePsm, value, destination + x * 4u);
            }
        }
    }

    // What alpha a display buffer of this PSM can actually hold.
    static uint8_t displayAlphaForPsm(uint32_t psm, uint8_t stored) {
        switch (psm & 0x3fu) {
        case GS_PSM_CT24:
            return 0u;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            // One bit, expanded the way the GS reads it back.
            return (stored >= 0x80u) ? 0x80u : 0u;
        case GS_PSM_CT32:
        default:
            return stored;
        }
    }

    // Alpha is kept, not forced opaque: the PCRTC blends the two read circuits
    // using circuit 1's alpha, so it is still live data at this point.
    static void unpackDisplayColor(uint32_t psm, uint32_t value, uint8_t *rgba) {
        if ((psm & 0x3fu) == GS_PSM_CT16 || (psm & 0x3fu) == GS_PSM_CT16S) {
            const uint32_t r = value & 31u;
            const uint32_t g = (value >> 5u) & 31u;
            const uint32_t b = (value >> 10u) & 31u;
            rgba[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
            rgba[1] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
            rgba[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
            rgba[3] = ((value & 0x8000u) != 0u) ? 0x80u : 0u;
        } else {
            rgba[0] = static_cast<uint8_t>(value);
            rgba[1] = static_cast<uint8_t>(value >> 8u);
            rgba[2] = static_cast<uint8_t>(value >> 16u);
            rgba[3] = (psm & 0x3fu) == GS_PSM_CT24
                          ? 0u
                          : static_cast<uint8_t>(value >> 24u);
        }
    }

    static uint8_t blendCircuitChannel(uint8_t source, uint8_t destination, uint32_t factor) {
        const int delta = static_cast<int>(source) - static_cast<int>(destination);
        const int result = static_cast<int>(destination) +
                           (delta * static_cast<int>(factor)) / 255;
        return static_cast<uint8_t>(std::clamp(result, 0, 255));
    }

    bool downloadSurfaceScaled(GsSurface &surface,
                               std::vector<uint8_t> &out,
                               std::string &error) {
        return targets->download(surface, out, error);
    }

    // DQ8_GFX_STATS_EVERY=N prints a counter delta every N presented frames.
    // The movie path is transfer-dominated rather than draw-dominated, so
    // "how many transfers per frame and how long did the frame take" is the
    // question a profile of the whole process answers badly.
    void reportStats() {
        const uint32_t interval = statsInterval();
        if (interval == 0u || (stats.presents % interval) != 0u)
            return;

        using Clock = std::chrono::steady_clock;
        static Clock::time_point last = Clock::now();
        static SdlGpuStats previous{};
        static bool primed = false;
        const Clock::time_point now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - last).count();
        last = now;
        // The first call establishes the baseline; reporting it would divide by
        // the time since this function was first entered, which is zero.
        if (!primed) {
            primed = true;
            previous = stats;
            return;
        }

        const auto delta = [](uint64_t a, uint64_t b) { return a - b; };
        static uint64_t previousBackendNanos = 0u;
        const uint64_t totalBackendNanos = backendNanos + displayNanos.load(std::memory_order_relaxed);
        const double backendSeconds =
            static_cast<double>(totalBackendNanos - previousBackendNanos) / 1e9;
        previousBackendNanos = totalBackendNanos;

        // The frontend's total includes the backend calls it makes, so its own
        // share is the difference.
        static uint64_t previousFrontendNanos = 0u;
        static uint64_t previousFrontendPackets = 0u;
        const uint64_t frontendNanos =
            g_gsFrontendPacketNanos.load(std::memory_order_relaxed);
        const uint64_t frontendPackets =
            g_gsFrontendPacketCount.load(std::memory_order_relaxed);
        // The two totals are accumulated on different threads, so the
        // subtraction can land slightly negative on a quiet interval.
        const double frontendSeconds = std::max(
            0.0, static_cast<double>(frontendNanos - previousFrontendNanos) / 1e9 - backendSeconds);
        previousFrontendNanos = frontendNanos;

        // The native image-upload path is where DQ8's movie tiles arrive: one
        // DMA chain per 16x16 tile, never touching processGIFPacket.
        static uint64_t previousUploadNanos = 0u;
        static uint64_t previousUploadCount = 0u;
        const uint64_t uploadNanos = g_gsUploadNativeNanos.load(std::memory_order_relaxed);
        const uint64_t uploadCount = g_gsUploadNativeCount.load(std::memory_order_relaxed);
        const double uploadSeconds =
            static_cast<double>(uploadNanos - previousUploadNanos) / 1e9;
        previousUploadNanos = uploadNanos;

        // The movie path. get-picture contains write-frame, so the difference
        // is decode; demux is the ring feed that precedes both.
        auto sample = [&seconds](std::atomic<uint64_t> &nanos, std::atomic<uint64_t> &count,
                                 uint64_t &previousNanos, uint64_t &outCount) {
            (void)seconds;
            const uint64_t currentNanos = nanos.load(std::memory_order_relaxed);
            outCount = count.load(std::memory_order_relaxed);
            const double elapsed = static_cast<double>(currentNanos - previousNanos) / 1e9;
            previousNanos = currentNanos;
            return elapsed;
        };
        static uint64_t previousGetPictureNanos = 0u, previousGetPictureCount = 0u;
        static uint64_t previousWriteFrameNanos = 0u, previousWriteFrameCount = 0u;
        static uint64_t previousDemuxNanos = 0u, previousDemuxCount = 0u;
        uint64_t getPictureCount = 0u, writeFrameCount = 0u, demuxCount = 0u;
        const double getPictureSeconds =
            sample(g_mpegGetPictureNanos, g_mpegGetPictureCount, previousGetPictureNanos, getPictureCount);
        const double writeFrameSeconds =
            sample(g_mpegWriteFrameNanos, g_mpegWriteFrameCount, previousWriteFrameNanos, writeFrameCount);
        const double demuxSeconds =
            sample(g_mpegDemuxNanos, g_mpegDemuxCount, previousDemuxNanos, demuxCount);
        static uint64_t previousRefusedCount = 0u;
        const uint64_t refusedCount = g_mpegDemuxRefusedCount.load(std::memory_order_relaxed);
        static uint64_t previousDispatchCount = 0u;
        const uint64_t dispatchCount = g_eeGuestDispatchCount.load(std::memory_order_relaxed);
        static uint64_t previousThrowCount = 0u;
        const uint64_t throwCount = g_eeTransferThrowCount.load(std::memory_order_relaxed);
        static uint64_t previousSuspendCount = 0u;
        const uint64_t suspendCount = g_eeTransferSuspendCount.load(std::memory_order_relaxed);
        static uint64_t previousRunLoopCount = 0u;
        const uint64_t runLoopCount = g_eeRunLoopIterations.load(std::memory_order_relaxed);
        static uint64_t previousRunLoopResumeCount = 0u;
        const uint64_t runLoopResumeCount = g_eeRunLoopResumeCount.load(std::memory_order_relaxed);
        static uint64_t previousPumpCount = 0u;
        const uint64_t pumpCount = g_eeProcessPendingEventsCount.load(std::memory_order_relaxed);
        static uint64_t previousEnterGuestCount = 0u;
        const uint64_t enterGuestCount = g_eeEnterGuestCount.load(std::memory_order_relaxed);

        std::fprintf(stderr,
                     "[gfx] %.1f fps (backend %.0f%% of wall) over %u frames | transfers=%llu (%llu KiB, "
                     "%llu forced flushes) draws=%llu passes=%llu | resolves=%llu "
                     "(%llu Kpx) refreshes=%llu (%llu Kpx) | tex builds=%llu "
                     "(%llu Ktexels) bound-live=%llu feedback-copies=%llu | tex-inval draw=%llu write=%llu | "
                     "partial-updates=%llu (%llu Ktexels) | gif packets=%llu frontend=%.0f%% | "
                     "native-uploads=%llu upload-path=%.0f%%\n"
                     "  movie: get-picture=%llu (%.0f%%) write-frame=%llu (%.0f%%) "
                     "demux=%llu (%.0f%%) refused=%llu es-buffer-peak=%lluKiB | threads: demux=%u get-picture=%u"
                     " | ee-dispatches=%llu (%llu/frame) throws=%llu\n"
                     "  sched: loop=%llu (%.0f/s) resumes=%llu pumps=%llu enter-guest=%llu suspends=%llu"
                     " | presents native=%llu composed=%llu gpu-composed=%llu dual-circuit=%llu"
                     " | widened-alpha-replays=%llu interrupted-covered-transfers=%llu\n",
                     seconds > 0.0 ? static_cast<double>(interval) / seconds : 0.0,
                     seconds > 0.0 ? (backendSeconds / seconds) * 100.0 : 0.0,
                     interval,
                     static_cast<unsigned long long>(delta(stats.transfersBegun, previous.transfersBegun)),
                     static_cast<unsigned long long>(delta(stats.transferBytes, previous.transferBytes) / 1024u),
                     static_cast<unsigned long long>(delta(stats.transferFlushes, previous.transferFlushes)),
                     static_cast<unsigned long long>(delta(stats.drawCalls, previous.drawCalls)),
                     static_cast<unsigned long long>(delta(stats.renderPasses, previous.renderPasses)),
                     static_cast<unsigned long long>(delta(targetStats().colorResolves, previous.colorResolves)),
                     static_cast<unsigned long long>(delta(targetStats().resolvedPixels, previous.resolvedPixels) / 1024u),
                     static_cast<unsigned long long>(delta(targetStats().colorRefreshes, previous.colorRefreshes)),
                     static_cast<unsigned long long>(delta(targetStats().refreshedPixels, previous.refreshedPixels) / 1024u),
                     static_cast<unsigned long long>(delta(textureStats().builds, previous.textureBuilds)),
                     static_cast<unsigned long long>(delta(textureStats().texelsExpanded, previous.texelsExpanded) / 1024u),
                     static_cast<unsigned long long>(delta(stats.texturesFromLiveTargets, previous.texturesFromLiveTargets)),
                     static_cast<unsigned long long>(delta(stats.feedbackCopies, previous.feedbackCopies)),
                     static_cast<unsigned long long>(delta(textureStats().invalidationsFromDraw, previous.textureInvalidationsFromDraw)),
                     static_cast<unsigned long long>(delta(textureStats().invalidationsFromHostWrite, previous.textureInvalidationsFromHostWrite)),
                     static_cast<unsigned long long>(delta(textureStats().partialUpdates, previous.texturePartialUpdates)),
                     static_cast<unsigned long long>(delta(textureStats().texelsUpdated, previous.texelsUpdated) / 1024u),
                     static_cast<unsigned long long>(frontendPackets - previousFrontendPackets),
                     seconds > 0.0 ? (frontendSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(uploadCount - previousUploadCount),
                     seconds > 0.0 ? (uploadSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(getPictureCount - previousGetPictureCount),
                     seconds > 0.0 ? (getPictureSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(writeFrameCount - previousWriteFrameCount),
                     seconds > 0.0 ? (writeFrameSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(demuxCount - previousDemuxCount),
                     seconds > 0.0 ? (demuxSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(refusedCount - previousRefusedCount),
                     static_cast<unsigned long long>(
                         g_mpegPendingEsPeakBytes.load(std::memory_order_relaxed) / 1024u),
                     g_mpegDemuxThreadId.load(std::memory_order_relaxed),
                     g_mpegGetPictureThreadId.load(std::memory_order_relaxed),
                     static_cast<unsigned long long>(dispatchCount - previousDispatchCount),
                     static_cast<unsigned long long>((dispatchCount - previousDispatchCount) /
                                                     std::max<uint32_t>(1u, interval)),
                     static_cast<unsigned long long>(throwCount - previousThrowCount),
                     static_cast<unsigned long long>(runLoopCount - previousRunLoopCount),
                     seconds > 0.0 ? static_cast<double>(runLoopCount - previousRunLoopCount) / seconds : 0.0,
                     static_cast<unsigned long long>(runLoopResumeCount - previousRunLoopResumeCount),
                     static_cast<unsigned long long>(pumpCount - previousPumpCount),
                     static_cast<unsigned long long>(enterGuestCount - previousEnterGuestCount),
                     static_cast<unsigned long long>(suspendCount - previousSuspendCount),
                     static_cast<unsigned long long>(stats.nativePresents),
                     static_cast<unsigned long long>(stats.composedPresents),
                     static_cast<unsigned long long>(stats.gpuComposedPresents),
                     static_cast<unsigned long long>(stats.secondaryDisplayCircuits),
                     static_cast<unsigned long long>(stats.widenedAlphaReplays),
                     static_cast<unsigned long long>(stats.interruptedCoveredTransfers));

        previous = stats;
        previous.textureInvalidationsFromDraw = textureStats().invalidationsFromDraw;
        previous.textureInvalidationsFromHostWrite = textureStats().invalidationsFromHostWrite;
        previous.texturePartialUpdates = textureStats().partialUpdates;
        previous.texelsUpdated = textureStats().texelsUpdated;
        previousRefusedCount = refusedCount;
        previousDispatchCount = dispatchCount;
        previousThrowCount = throwCount;
        previousSuspendCount = suspendCount;
        previousRunLoopCount = runLoopCount;
        previousRunLoopResumeCount = runLoopResumeCount;
        previousPumpCount = pumpCount;
        previousEnterGuestCount = enterGuestCount;
        previousFrontendPackets = frontendPackets;
        previousUploadCount = uploadCount;
        previousGetPictureCount = getPictureCount;
        previousWriteFrameCount = writeFrameCount;
        previousDemuxCount = demuxCount;
        previous.colorResolves = targetStats().colorResolves;
        previous.resolvedPixels = targetStats().resolvedPixels;
        previous.colorRefreshes = targetStats().colorRefreshes;
        previous.refreshedPixels = targetStats().refreshedPixels;
        previous.textureBuilds = textureStats().builds;
        previous.texelsExpanded = textureStats().texelsExpanded;
    }

    const GsTargetCacheStats &targetStats() const {
        static const GsTargetCacheStats empty{};
        return targets ? targets->stats() : empty;
    }
    const GsTextureCacheStats &textureStats() const {
        static const GsTextureCacheStats empty{};
        return textures ? textures->stats() : empty;
    }

    std::shared_ptr<PreparedFrame> leasePresentation() {
        std::unique_lock lock(presentationPool->mutex);
        presentationPool->available.wait(lock, [&] {
            return presentationPool->closing || std::any_of(presentationPool->slots.begin(),
                presentationPool->slots.end(), [](const auto &slot) { return !slot.leased; });
        });
        if (presentationPool->closing)
            throw std::runtime_error("SDL GPU presentation cancelled");
        size_t selected = presentationPool->slots.size();
        for (size_t index = 0; index < presentationPool->slots.size(); ++index) {
            auto &slot = presentationPool->slots[index];
            if (slot.leased) continue;
            if (selected == presentationPool->slots.size()) selected = index;
            if ((!slot.prepared || SDL_QueryGPUFence(device.handle(), slot.prepared)) &&
                (!slot.displayed || SDL_QueryGPUFence(device.handle(), slot.displayed))) {
                selected = index;
                break;
            }
        }
        auto result = std::make_shared<PreparedFrame>(presentationPool, selected);
        presentationPool->slots[selected].leased = true;
        return result;
    }

    void retirePresentationFences(PresentationSlot &slot) {
        for (auto **fence : {&slot.prepared, &slot.displayed}) {
            if (!*fence) continue;
            if (!SDL_WaitForGPUFences(device.handle(), true, fence, 1))
                throw std::runtime_error(std::string("SDL_WaitForGPUFences(presentation): ") + SDL_GetError());
            SDL_ReleaseGPUFence(device.handle(), *fence);
            *fence = nullptr;
        }
    }

    // A leased texture cannot be overwritten until both its CPU ticket and
    // all GPU reads are finished. Live render targets are never leased.
    bool ensurePresentSource(uint32_t width, uint32_t height) {
        if (presentSource != nullptr && presentSourceWidth == width &&
            presentSourceHeight == height)
            return true;
        if (presentSource)
            SDL_ReleaseGPUTexture(device.handle(), presentSource);
        presentSource = nullptr;
        preparingSlot->texture = nullptr;

        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        presentSource = SDL_CreateGPUTexture(device.handle(), &info);
        if (!presentSource)
            return setError(std::string("SDL_CreateGPUTexture(present source): ") + SDL_GetError());
        presentSourceWidth = width;
        presentSourceHeight = height;
        preparingSlot->texture = presentSource;
        preparingSlot->width = width;
        preparingSlot->height = height;
        return true;
    }

    // GPU-side copy of a render target into the present source. No swapchain,
    // no wait, so this is safe to do while holding the backend lock.
    bool copyToPresentSource(SDL_GPUTexture *source, uint32_t width, uint32_t height) {
        if (!ensurePresentSource(width, height))
            return false;
        SDL_GPUCommandBuffer *commands = device.commands();
        if (!commands)
            return setError(std::string("SDL_AcquireGPUCommandBuffer(present copy): ") + SDL_GetError());
        SDL_GPUBlitInfo blit{};
        blit.source.texture = source;
        blit.source.w = width;
        blit.source.h = height;
        blit.destination.texture = presentSource;
        blit.destination.w = width;
        blit.destination.h = height;
        blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
        blit.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &blit);
        if (!device.submitCommands(&preparingSlot->prepared))
            return setError(std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(present copy): ") + SDL_GetError());
        return true;
    }

    bool ensureScratch(ScratchTexture &scratch, uint32_t width, uint32_t height,
                       SDL_GPUTextureFormat format) {
        if (scratch.texture && scratch.width == width && scratch.height == height &&
            scratch.format == format)
            return true;
        releaseScratch(scratch);
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        scratch.texture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!scratch.texture)
            return false;
        scratch.width = width;
        scratch.height = height;
        scratch.format = format;
        return true;
    }

    void releaseScratch(ScratchTexture &scratch) {
        if (scratch.texture)
            SDL_ReleaseGPUTexture(device.handle(), scratch.texture);
        scratch = {};
    }

    static void blitRegion(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, SdlGpuRect from,
                           SDL_GPUTexture *destination, SdlGpuRect to, SDL_GPUFilter filter,
                           SDL_GPULoadOp loadOp) {
        SDL_GPUBlitInfo blit{};
        blit.source.texture = source;
        blit.source.x = from.x;
        blit.source.y = from.y;
        blit.source.w = from.width;
        blit.source.h = from.height;
        blit.destination.texture = destination;
        blit.destination.x = to.x;
        blit.destination.y = to.y;
        blit.destination.w = to.width;
        blit.destination.h = to.height;
        blit.load_op = loadOp;
        blit.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        blit.filter = filter;
        SDL_BlitGPUTexture(commands, &blit);
    }

    // The game picture into `target` at `rect`. CLEAR, not LOAD: the bars
    // around it have to be painted, and swapchain images are recycled.
    void drawPicture(SDL_GPUCommandBuffer *commands, const PresentationSlot &slot,
                     SDL_GPUTexture *target, SdlGpuRect rect) {
        SDL_GPUTexture *source = slot.texture;
        uint32_t width = slot.width;
        uint32_t height = slot.height;
        SDL_GPUFilter filter = SDL_GPU_FILTER_LINEAR;
        if (displayOptions.filter == SdlGpuFilter::Nearest) {
            filter = SDL_GPU_FILTER_NEAREST;
        } else if (displayOptions.filter == SdlGpuFilter::Sharp) {
            if (rect.width % width == 0u && rect.height % height == 0u) {
                filter = SDL_GPU_FILTER_NEAREST;
            } else if (rect.width > width || rect.height > height) {
                // A fractional nearest scale duplicates some columns and not
                // others, which shreds one-pixel font stems. Nearest to the
                // whole multiple above the output, then bilinear down to it.
                // Per axis: with one factor, a picture stretched more across
                // than down has its bilinear pass shrink rows below half.
                constexpr uint32_t kLimit = 8192u;
                const auto factorFor = [](uint32_t output, uint32_t size) {
                    return std::max(1u, static_cast<uint32_t>(std::ceil(double(output) / size)));
                };
                const uint32_t factorX = factorFor(rect.width, width);
                const uint32_t factorY = factorFor(rect.height, height);
                if (width * factorX <= kLimit && height * factorY <= kLimit &&
                    ensureScratch(sharpTexture, width * factorX, height * factorY,
                                  SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
                    blitRegion(commands, source, {0u, 0u, width, height}, sharpTexture.texture,
                               {0u, 0u, width * factorX, height * factorY}, SDL_GPU_FILTER_NEAREST,
                               SDL_GPU_LOADOP_DONT_CARE);
                    source = sharpTexture.texture;
                    width *= factorX;
                    height *= factorY;
                }
            }
        }
        blitRegion(commands, source, {0u, 0u, width, height}, target, rect, filter,
                   SDL_GPU_LOADOP_CLEAR);
    }

    void clearTarget(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *target) {
        SDL_GPUColorTargetInfo info{};
        info.texture = target;
        info.load_op = SDL_GPU_LOADOP_CLEAR;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &info, 1u, nullptr))
            SDL_EndGPURenderPass(pass);
    }

    int gameWidescreen() const { return widescreenQuery ? widescreenQuery() : -1; }

    void applyPresentMode() {
        if (displayOptions.presentMode == appliedPresentMode)
            return;
        SDL_GPUPresentMode mode = displayOptions.presentMode;
        if (!SDL_WindowSupportsGPUPresentMode(device.handle(), window, mode))
            mode = SDL_GPU_PRESENTMODE_VSYNC;
        if (SDL_SetGPUSwapchainParameters(device.handle(), window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode))
            appliedPresentMode = displayOptions.presentMode;
    }

    // Fits a frame into the window, draws the overlay over it, and serves any
    // pending capture. A null slot shows the overlay over black.
    //
    // Called with the backend lock released: acquiring a swapchain texture
    // waits for the display, and holding the lock across that wait blocks
    // every Submit and transfer the EE thread makes for the whole frame.
    bool showInWindow(PresentationSlot *slot, std::string &error) {
        if (!window || (slot && !slot->texture))
            return true;
        const auto fail = [&](const char *context) {
            error = std::string(context) + SDL_GetError();
            return false;
        };
        if (slot && slot->displayed) {
            if (!SDL_WaitForGPUFences(device.handle(), true, &slot->displayed, 1))
                return fail("SDL_WaitForGPUFences(previous display): ");
            SDL_ReleaseGPUFence(device.handle(), slot->displayed);
            slot->displayed = nullptr;
        }
        applyPresentMode();

        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
        if (!commands)
            return fail("SDL_AcquireGPUCommandBuffer(present): ");

        SDL_GPUTexture *swapchain = nullptr;
        uint32_t swapchainWidth = 0u;
        uint32_t swapchainHeight = 0u;
        if (!SDL_WaitAndAcquireGPUSwapchainTexture(commands, window, &swapchain,
                                                   &swapchainWidth, &swapchainHeight)) {
            SDL_CancelGPUCommandBuffer(commands);
            return fail("SDL_WaitAndAcquireGPUSwapchainTexture: ");
        }
        // Also when minimised, so an idle overlay does not retry every pump.
        lastShown = std::chrono::steady_clock::now();
        if (!swapchain || swapchainWidth == 0u || swapchainHeight == 0u) {
            // Minimised or otherwise unavailable this frame; nothing to show.
            if (!SDL_SubmitGPUCommandBuffer(commands))
                return fail("SDL_SubmitGPUCommandBuffer(minimized): ");
            return true;
        }
        const SdlGpuRect whole{0u, 0u, swapchainWidth, swapchainHeight};

        // A capture composes off screen first, since a swapchain image cannot
        // be read back.
        SDL_GPUTexture *target = swapchain;
        std::optional<CaptureRequest> capture;
        if (!captureRequests.empty() &&
            ensureScratch(compositeTexture, swapchainWidth, swapchainHeight,
                          SDL_GetGPUSwapchainTextureFormat(device.handle(), window))) {
            capture = std::move(captureRequests.front());
            captureRequests.erase(captureRequests.begin());
            target = compositeTexture.texture;
        }

        SdlGpuRect rect{};
        if (slot) {
            rect = sdlGpuDisplayRect(displayOptions, slot->width, slot->height, swapchainWidth,
                                     swapchainHeight, gameWidescreen());
            drawPicture(commands, *slot, target, rect);
        } else {
            clearTarget(commands, target);
        }
        lastRect = rect;

        SdlGpuRect captured{};
        const auto copyOut = [&](SdlGpuRect from) {
            if (from.width != 0u && ensureScratch(captureTexture, from.width, from.height,
                                                  SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
                captured = {0u, 0u, from.width, from.height};
                blitRegion(commands, target, from, captureTexture.texture, captured,
                           SDL_GPU_FILTER_NEAREST, SDL_GPU_LOADOP_DONT_CARE);
            }
        };
        if (capture && !capture->withOverlay)
            copyOut(rect);
        if (overlay)
            overlay->render(commands, target, swapchainWidth, swapchainHeight);
        if (capture && capture->withOverlay)
            copyOut(whole);
        if (target != swapchain)
            blitRegion(commands, target, whole, swapchain, whole, SDL_GPU_FILTER_NEAREST,
                       SDL_GPU_LOADOP_DONT_CARE);

        SDL_GPUFence *displayed = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        if (!displayed)
            return fail("SDL_SubmitGPUCommandBufferAndAcquireFence(present): ");
        if (slot)
            slot->displayed = displayed;
        else
            SDL_ReleaseGPUFence(device.handle(), displayed);

        if (capture) {
            SdlGpuCapture result;
            std::string captureError;
            if (captured.width != 0u &&
                device.downloadTexture(captureTexture.texture, captured.width, captured.height,
                                       result.rgba, captureError)) {
                result.width = captured.width;
                result.height = captured.height;
            } else {
                std::fprintf(stderr, "[gfx] capture failed: %s\n",
                             captureError.empty() ? "nothing on screen" : captureError.c_str());
                result.rgba.clear();
            }
            if (capture->done)
                capture->done(std::move(result));
        }
        return true;
    }

    // Shows the last frame again under a fresh overlay, while the game shows
    // none: paused, loading, or not started yet.
    void refreshWindow() {
        PresentationSlot *slot = nullptr;
        {
            std::lock_guard lock(presentationPool->mutex);
            if (presentationPool->closing)
                return;
            if (lastDisplayedSlot < presentationPool->slots.size()) {
                PresentationSlot &candidate = presentationPool->slots[lastDisplayedSlot];
                // Leased means a new frame is on its way into it.
                if (candidate.leased)
                    return;
                if (candidate.texture) {
                    candidate.leased = true;
                    slot = &candidate;
                }
            }
        }
        std::string error;
        const bool shown = showInWindow(slot, error);
        if (slot) {
            std::lock_guard lock(presentationPool->mutex);
            slot->leased = false;
            presentationPool->available.notify_one();
        }
        if (!shown && error != lastWindowError)
            std::fprintf(stderr, "[gfx] window refresh: %s\n", error.c_str());
        lastWindowError = shown ? std::string() : error;
    }

    // Applied at the start of a presentation, an ordered point in the GS
    // command stream, so no draw of the frame in progress sees half a change.
    // Depth is never read back, so depth targets start clean at the new size.
    void applyRequestedScale() {
        const uint32_t requested = requestedScale.exchange(0u, std::memory_order_acq_rel);
        const GsScale wanted = GsScale::fromPercent(requested);
        if (requested == 0u || !targets || wanted == scale)
            return;
        if (!flushDraws())
            return;
        std::string error;
        if (!targets->resolveAll(error)) {
            std::fprintf(stderr, "[gfx] internal resolution stays at %u%%: %s\n", scale.percent(), error.c_str());
            return;
        }
        targets->setScale(wanted);
        scale = targets->scale();
        device.prepareKnownPipelines(scale);
        activeScale.store(scale.percent(), std::memory_order_release);
        std::fprintf(stderr, "[gfx] internal resolution %u%%\n", scale.percent());
    }

    // Uploads a CPU-composed frame into the present source. Only used when the
    // frame could not be taken straight from a render target.
    bool showHostPixels(const PresentationFrame &frame) {
        if (frame.pixels.empty() || frame.width == 0u || frame.height == 0u)
            return true;
        if (!ensurePresentSource(frame.width, frame.height))
            return false;

        SDL_GPUDevice *handle = device.handle();
        if (presentUpload == nullptr || presentUploadWidth != frame.width ||
            presentUploadHeight != frame.height) {
            if (presentUpload)
                SDL_ReleaseGPUTexture(handle, presentUpload);
            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.width = frame.width;
            info.height = frame.height;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            presentUpload = SDL_CreateGPUTexture(handle, &info);
            if (!presentUpload)
                return setError(std::string("SDL_CreateGPUTexture(present): ") + SDL_GetError());
            presentUploadWidth = frame.width;
            presentUploadHeight = frame.height;
        }

        const size_t bytes = static_cast<size_t>(frame.width) * frame.height * 4u;
        SdlGpuDevice::Staging staging;
        if (!device.beginStaging(static_cast<uint32_t>(bytes), staging))
            return setError(std::string("upload staging(present): ") + SDL_GetError());
        std::memcpy(staging.data, frame.pixels.data(), bytes);
        device.endStaging(staging);

        SDL_GPUCommandBuffer *commands = device.commands();
        SDL_GPUCopyPass *copy = commands ? SDL_BeginGPUCopyPass(commands) : nullptr;
        if (!copy) {
            device.releaseStaging(staging);
            return setError(std::string("SDL_BeginGPUCopyPass(present): ") + SDL_GetError());
        }
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = staging.buffer;
        source.offset = staging.offset;
        source.pixels_per_row = frame.width;
        source.rows_per_layer = frame.height;
        SDL_GPUTextureRegion destination{};
        destination.texture = presentUpload;
        destination.w = frame.width;
        destination.h = frame.height;
        destination.d = 1u;
        SDL_UploadToGPUTexture(copy, &source, &destination, false);
        SDL_EndGPUCopyPass(copy);
        device.releaseStaging(staging);
        if (!device.finishCommands())
            return setError(std::string("SDL_SubmitGPUCommandBuffer(present upload): ") + SDL_GetError());

        return copyToPresentSource(presentUpload, frame.width, frame.height);
    }

    // Both composition stages run on the producer; window presentation only
    // reads the completed slot and never touches mutable GS state.
    struct PresentStage {
        bool haveFrame = false;
        bool gsActive = false;
        bool native = false;
        bool download = false;
        bool dualCircuit = false;
        GsPmodeState pmode{};
        GsDisplaySetup circuit1{}, circuit2{};
        uint32_t bgcolor = 0u;
        std::vector<uint8_t> crt1;
        std::vector<uint8_t> crt2;
        PresentationFrame frame{};
        GsScale scale; // of the frame
    };

    bool acquireGpuComposition(const GSPresentationRequest &request, const GsPmodeState &pmode,
                               const GsDisplaySetup &circuit1, const GsDisplaySetup &circuit2,
                               bool halfHeightSource, GsScale factor, PresentStage &stage) {
        const char *disabled = std::getenv("DQ8_GFX_DISABLE_GPU_COMPOSE");
        const char *fromMemory = std::getenv("DQ8_GFX_PRESENT_FROM_MEMORY");
        if ((disabled && *disabled && std::strcmp(disabled, "0") != 0) ||
            (fromMemory && *fromMemory) || !gsIsColorFramePsm(circuit1.psm) ||
            !gsIsColorFramePsm(circuit2.psm))
            return false;
        GsSurface *surface1 = targets->findColorSurface(circuit1.fbp << 5u, circuit1.psm);
        GsSurface *surface2 = targets->findColorSurface(circuit2.fbp << 5u, circuit2.psm);
        const auto valid = [factor](const GsSurface *surface) {
            return surface && !surface->undefined && surface->scale == factor &&
                   surface->needsUpload.empty() && surface->cpuPatches.empty();
        };
        // Mirror readCircuit's valid texture view without changing ownership or
        // importing CPU pixels. Pending transfers and aliases use its fallback.
        if (!valid(surface1) || !valid(surface2) || !device.ensureDisplayComposition())
            return false;
        const uint32_t width = factor.size(std::max(circuit1.width, circuit2.width));
        const uint32_t height = factor.size(std::max(circuit1.height, circuit2.height));
        if (!ensurePresentSource(width, height))
            return false;
        GsDisplayUniforms uniforms{};
        uniforms.control[0] = factor.shaderCode();
        uniforms.control[1] = halfHeightSource;
        uniforms.control[2] = pmode.useFixedAlpha;
        uniforms.control[3] = pmode.blendWithBackground;
        const auto configure = [factor](uint32_t (&out)[4], const GsDisplaySetup &circuit) {
            out[0] = circuit.originX;
            out[1] = circuit.originY;
            out[2] = factor.size(circuit.width);
            out[3] = factor.size(circuit.height);
        };
        configure(uniforms.circuit1, circuit1);
        configure(uniforms.circuit2, circuit2);
        uniforms.format[0] = circuit1.psm;
        uniforms.format[1] = circuit2.psm;
        uniforms.format[2] = pmode.fixedAlpha;
        uniforms.format[3] = static_cast<uint32_t>(request.bgcolor);
        uniforms.sizes[0] = factor.size(surface1->width);
        uniforms.sizes[1] = factor.size(surface1->height);
        uniforms.sizes[2] = factor.size(surface2->width);
        uniforms.sizes[3] = factor.size(surface2->height);
        std::string error;
        if (!device.composeDisplay(surface1->texture, surface2->texture, presentSource,
                                   width, height, uniforms, preparingSlot->prepared, error)) {
            setError(std::move(error));
            return false;
        }
        PresentationFrame &frame = stage.frame;
        frame.width = width;
        frame.height = height;
        frame.displayFbp = frame.sourceFbp = circuit1.fbp;
        if (!window || gsScreenshotEnabled()) {
            // The display consumer can read its immutable slot after later GS
            // work has started, without observing either live display circuit.
            stage.download = true;
            frame.mode = GSPresentationMode::HostPixels;
            frame.rowPitchBytes = width * 4u;
        } else {
            frame.mode = GSPresentationMode::BackendNative;
            frame.rowPitchBytes = 0u;
            ++stats.nativePresents;
        }
        ++stats.gpuComposedPresents;
        stage.native = true;
        stage.haveFrame = true;
        return true;
    }

    void acquirePresentation(const GSPresentationRequest &request, PresentStage &stage) {
        PresentationFrame &frame = stage.frame;
        ++stats.presents;
        if (!flushDraws() || !device.valid())
            return;
        stage.gsActive = stats.drawCalls != previousPresentDraws ||
                         stats.transferBytes != previousPresentTransfers;
        previousPresentDraws = stats.drawCalls;
        previousPresentTransfers = stats.transferBytes;

        const GsPmodeState pmode = gsDecodePmode(request.pmode);
        const GsSmode2State smode2 = gsDecodeSmode2(request.smode2);
        const bool halfHeightSource = smode2.interlaced && smode2.frameMode;

        GsDisplaySetup circuit1 =
            gsDecodeDisplay(request.dispfb1, request.display1, pmode.enableCircuit1);
        const GsDisplaySetup circuit2 =
            gsDecodeDisplay(request.dispfb2, request.display2, pmode.enableCircuit2);
        // DQ8 shows the same buffer on both circuits a line apart and blends
        // them 50/50, which hid interlace flicker on a TV. On a progressive
        // display it only blurs, by a native line at every internal scale.
        // Reading both at one origin leaves the blend a no-op. A reduced target
        // has no line to spare: the next one is two of the GS's away.
        if ((removeLineBlend.load(std::memory_order_relaxed) || scale.reduced()) && circuit1.valid && circuit2.valid &&
            circuit1.fbp == circuit2.fbp && circuit1.psm == circuit2.psm &&
            circuit1.fbw == circuit2.fbw && circuit1.originX == circuit2.originX &&
            (circuit1.originY == circuit2.originY + 1u || circuit2.originY == circuit1.originY + 1u))
            circuit1.originY = circuit2.originY;
        if (!circuit1.valid && !circuit2.valid)
            return;
        if (circuit1.valid && circuit2.valid)
            ++stats.secondaryDisplayCircuits;

        const GsDisplaySetup &shown = circuit1.valid ? circuit1 : circuit2;
        displayKnown = true;
        displayBase = shown.fbp << 5u;
        const GsSurface *const shownSurface = targets->findColorSurface(displayBase, shown.psm);
        const GsScale factor = stage.scale = shownSurface ? shownSurface->scale : scale;
        frame.mode = GSPresentationMode::HostPixels;

        if (circuit1.valid && circuit2.valid &&
            acquireGpuComposition(request, pmode, circuit1, circuit2, halfHeightSource, factor, stage))
            return;

        // The path that makes owning the window worth it: when a single read
        // circuit is showing a buffer a render target still holds, the frame is
        // already on the GPU at full scale and goes straight to the swapchain.
        // No readback, no CPU compose, no upload.
        // Screenshots read the CPU-composed frame, which this path skips.
        if (window != nullptr && !gsScreenshotEnabled() && circuit1.valid != circuit2.valid) {
            const GsDisplaySetup &only = circuit1.valid ? circuit1 : circuit2;
            GsSurface *surface = targets->findColorSurface(only.fbp << 5u, only.psm);
            if (surface != nullptr && !surface->undefined && surface->scale == factor &&
                surface->needsUpload.empty() && surface->cpuPatches.empty() &&
                only.originX == 0u && only.originY == 0u &&
                !halfHeightSource) {
                frame.width = factor.size(only.width);
                frame.height = factor.size(only.height);
                frame.rowPitchBytes = 0u;
                frame.displayFbp = only.fbp;
                frame.sourceFbp = only.fbp;
                frame.mode = GSPresentationMode::BackendNative;
                ++stats.nativePresents;
                copyToPresentSource(surface->texture, factor.size(surface->width),
                                    factor.size(surface->height));
                stage.native = true;
                stage.haveFrame = true;
                return;
            }
        }

        if (circuit1.valid && circuit2.valid) {
            uint32_t fbp1 = 0u, fbp2 = 0u;
            bool preferred1 = false, preferred2 = false;
            // Neither circuit takes the preferred-source override when both are
            // live; it exists to rescue a single stale DISPFB.
            readCircuit(request, circuit1, halfHeightSource, false, factor, stage.crt1, fbp1, preferred1);
            readCircuit(request, circuit2, halfHeightSource, false, factor, stage.crt2, fbp2, preferred2);

            frame.width = factor.size(std::max(circuit1.width, circuit2.width));
            frame.height = factor.size(std::max(circuit1.height, circuit2.height));
            frame.rowPitchBytes = frame.width * 4u;
            frame.displayFbp = circuit1.fbp;
            frame.sourceFbp = fbp1;
        } else {
            const GsDisplaySetup &primary = circuit1.valid ? circuit1 : circuit2;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            readCircuit(request, primary, halfHeightSource, true, factor, frame.pixels,
                        sourceFbp, usedPreferred);
            frame.width = factor.size(primary.width);
            frame.height = factor.size(primary.height);
            frame.rowPitchBytes = frame.width * 4u;
            frame.displayFbp = primary.fbp;
            frame.sourceFbp = sourceFbp;
            frame.usedPreferred = usedPreferred;
        }

        stage.pmode = pmode;
        stage.circuit1 = circuit1;
        stage.circuit2 = circuit2;
        stage.bgcolor = request.bgcolor;
        stage.dualCircuit = circuit1.valid && circuit2.valid;
        stage.haveFrame = true;
    }

    void updatePerformanceTitle(bool gsActive) {
        static const bool enabled = [] {
            const char *value = std::getenv("DQ8_GFX_SHOW_FPS");
            return value && std::strcmp(value, "0") != 0;
        }();
        if (!enabled || !window)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (titleSampleStart == std::chrono::steady_clock::time_point{}) {
            titleSampleStart = now;
            titleCompletedStart = completedRenderCounter ? completedRenderCounter() : 0u;
            return;
        }
        ++titlePresents;
        titleActiveFrames += gsActive ? 1u : 0u;
        const double seconds = std::chrono::duration<double>(now - titleSampleStart).count();
        if (seconds < 2.0)
            return;
        char title[128];
        double renders = -1.0;
        if (completedRenderCounter) {
            const uint64_t completed = completedRenderCounter();
            renders = completed >= titleCompletedStart
                ? (completed - titleCompletedStart) / seconds : 0.0;
            std::snprintf(title, sizeof(title), "DQ8Recomp | %.1f render FPS | SDL GPU %.1f presents/s",
                          renders, titlePresents / seconds);
            titleCompletedStart = completed;
        } else {
            std::snprintf(title, sizeof(title), "DQ8Recomp | SDL GPU: %.1f presents/s (%.1f active/s)",
                          titlePresents / seconds, titleActiveFrames / seconds);
        }
        SDL_SetWindowTitle(window, title);
        if (renders >= 0.0) {
            std::fprintf(stderr, "[present] %.2f fps, %.2f GS-active/s, %.2f renders/s over %.3f s\n",
                         titlePresents / seconds, titleActiveFrames / seconds, renders, seconds);
        } else {
            std::fprintf(stderr, "[present] %.2f fps, %.2f GS-active/s over %.3f s\n",
                         titlePresents / seconds, titleActiveFrames / seconds, seconds);
        }
        titleSampleStart = now;
        titlePresents = titleActiveFrames = 0u;
    }

    void capturePresentedFrame(const PresentationSlot &slot, uint64_t tick) {
        static const char *path = std::getenv("DQ8_GFX_NATIVE_CAPTURE");
        static const bool series = std::getenv("DQ8_GFX_NATIVE_CAPTURE_SERIES") != nullptr;
        if (!path || !*path || (nativeCaptureAttempted && !series) || !slot.texture)
            return;
        const std::string trigger = std::string(path) + ".trigger";
        FILE *request = std::fopen(trigger.c_str(), "rb");
        if (!request)
            return;
        std::fclose(request);
        nativeCaptureAttempted = true;
        std::string output = path;
        if (series) {
            // Consume each request before readback so it cannot capture every frame.
            if (std::remove(trigger.c_str()) != 0)
                return;
            output += "." + std::to_string(++nativeCaptureNumber) + ".bmp";
        }

        // Read the leased snapshot that was actually displayed, after submission.
        // A one-shot request keeps readback stalls outside steady FPS measurements.
        std::vector<uint8_t> pixels;
        std::string error;
        if (device.downloadTexture(slot.texture, slot.width, slot.height, pixels, error)) {
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
                SDL_CreateSurfaceFrom(slot.width, slot.height, SDL_PIXELFORMAT_RGBA32,
                                      pixels.data(), slot.width * 4u), SDL_DestroySurface);
            if (surface && SDL_SaveBMP(surface.get(), output.c_str())) {
                std::fprintf(stderr, "[native-capture] %s %ux%u tick=%llu completed=%llu\n",
                             output.c_str(), slot.width, slot.height,
                             static_cast<unsigned long long>(tick),
                             static_cast<unsigned long long>(completedRenderCounter ? completedRenderCounter() : 0u));
                return;
            }
            error = SDL_GetError();
        }
        std::fprintf(stderr, "[native-capture] failed: %s\n", error.c_str());
    }

    void finishPresentation(PresentStage &stage) {
        PresentationFrame &frame = stage.frame;
        if (!stage.haveFrame || stage.native)
            return;

        if (stage.dualCircuit) {
            const GsPmodeState &pmode = stage.pmode;
            const GsDisplaySetup &circuit1 = stage.circuit1;
            const GsDisplaySetup &circuit2 = stage.circuit2;
            const GsScale factor = stage.scale;

            // Background, then circuit 2, then circuit 1 blended over the top.
            const uint8_t background[3] = {static_cast<uint8_t>(stage.bgcolor),
                                           static_cast<uint8_t>(stage.bgcolor >> 8u),
                                           static_cast<uint8_t>(stage.bgcolor >> 16u)};
            frame.pixels.assign(static_cast<size_t>(frame.rowPitchBytes) * frame.height, 0u);
            for (uint32_t y = 0u; y < frame.height; ++y) {
                uint8_t *row = frame.pixels.data() + static_cast<size_t>(y) * frame.rowPitchBytes;
                for (uint32_t x = 0u; x < frame.width; ++x) {
                    row[x * 4u] = background[0];
                    row[x * 4u + 1u] = background[1];
                    row[x * 4u + 2u] = background[2];
                    row[x * 4u + 3u] = pmode.fixedAlpha;
                }
            }

            const uint32_t width2 = factor.size(circuit2.width);
            const uint32_t height2 = factor.size(circuit2.height);
            if (!pmode.blendWithBackground) {
                for (uint32_t y = 0u; y < std::min(height2, frame.height); ++y) {
                    std::memcpy(frame.pixels.data() + static_cast<size_t>(y) * frame.rowPitchBytes,
                                stage.crt2.data() + static_cast<size_t>(y) * width2 * 4u,
                                std::min(width2, frame.width) * 4u);
                }
            }

            const uint32_t width1 = factor.size(circuit1.width);
            const uint32_t height1 = factor.size(circuit1.height);
            for (uint32_t y = 0u; y < std::min(height1, frame.height); ++y) {
                const uint8_t *source = stage.crt1.data() + static_cast<size_t>(y) * width1 * 4u;
                uint8_t *destination = frame.pixels.data() +
                                       static_cast<size_t>(y) * frame.rowPitchBytes;
                for (uint32_t x = 0u; x < std::min(width1, frame.width); ++x) {
                    // MMOD picks ALP over circuit 1's own alpha; the doubling
                    // is the GS's /128 alpha convention again.
                    const uint32_t blendFactor =
                        pmode.useFixedAlpha
                            ? pmode.fixedAlpha
                            : std::min<uint32_t>(255u, static_cast<uint32_t>(source[x * 4u + 3u]) * 2u);
                    for (int channel = 0; channel < 3; ++channel) {
                        destination[x * 4u + channel] = blendCircuitChannel(
                            source[x * 4u + channel], destination[x * 4u + channel], blendFactor);
                    }
                    if (!pmode.alphaFromCircuit2)
                        destination[x * 4u + 3u] = source[x * 4u + 3u];
                }
            }
        }

        // The screen has no alpha channel; everything above needed it live.
        for (size_t offset = 3u; offset < frame.pixels.size(); offset += 4u)
            frame.pixels[offset] = 0xffu;

        // Composed on the CPU, but this backend still owns the window, so it
        // shows the frame itself rather than handing it back.
        if (window != nullptr) {
            ++stats.composedPresents;
            showHostPixels(frame);
            // Normally the pixels are dead once shown. While screenshots are on
            // the runtime wants them too, and it is this path -- not the native
            // one -- that it latches from.
            if (!gsScreenshotEnabled()) {
                frame.pixels.clear();
                frame.rowPitchBytes = 0u;
                frame.mode = GSPresentationMode::BackendNative;
            }
        }
    }

    bool pumpEvents() {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT ||
                event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                windowCloseRequested = true;
            if (overlay && overlay->handleEvent(event))
                continue;
            // Hotplug always reaches the pad; input only while the game has it.
            const bool hotplug = event.type == SDL_EVENT_GAMEPAD_ADDED ||
                                 event.type == SDL_EVENT_GAMEPAD_REMOVED;
            if (hotplug || !overlay || !overlay->capturesInput())
                pad.handleEvent(event);
        }
        const bool captured = overlay && overlay->capturesInput();
        if (overlayCaptured && !captured)
            pad.suppressHeld();
        overlayCaptured = captured;
        pad.poll(SDL_GetKeyboardState(nullptr), SDL_GetKeyboardFocus() == window && !captured);
        // Only once the game has stopped presenting: between its own frames a
        // refresh would double the presents and could hold the next one up.
        const auto now = std::chrono::steady_clock::now();
        if (overlay && overlay->wantsFrames() && now - lastGameFrame >= std::chrono::milliseconds(50) &&
            now - lastShown >= std::chrono::milliseconds(15))
            refreshWindow();
        return !windowCloseRequested;
    }

    bool createDummyTexture() {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = 1u;
        info.height = 1u;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        dummyTexture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!dummyTexture)
            return setError(std::string("SDL_CreateGPUTexture(placeholder): ") + SDL_GetError());
        return true;
    }
};

SdlGpuBackend::SdlGpuBackend() : m_impl(std::make_unique<Impl>()) {}

SdlGpuBackend::~SdlGpuBackend() {
    CancelPreparedPresentations();
    if (m_impl->device.valid()) {
        m_impl->device.submitCommands();
        for (auto &slot : m_impl->presentationPool->slots) {
            for (auto *fence : {slot.prepared, slot.displayed}) {
                if (!fence) continue;
                SDL_WaitForGPUFences(m_impl->device.handle(), true, &fence, 1);
                SDL_ReleaseGPUFence(m_impl->device.handle(), fence);
            }
            if (slot.texture) SDL_ReleaseGPUTexture(m_impl->device.handle(), slot.texture);
            slot.texture = nullptr;
            slot.prepared = slot.displayed = nullptr;
        }
        m_impl->textures.reset();
        m_impl->targets.reset();
        if (m_impl->vertexBuffer)
            SDL_ReleaseGPUBuffer(m_impl->device.handle(), m_impl->vertexBuffer);
        if (m_impl->dummyTexture)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->dummyTexture);
        for (const auto &spare : m_impl->spareTargets)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), spare.texture);
        m_impl->spareTargets.clear();
        for (const auto &feedback : m_impl->feedbackTextures)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), feedback.texture);
        if (m_impl->presentUpload)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->presentUpload);
        for (auto *scratch : {&m_impl->sharpTexture, &m_impl->compositeTexture, &m_impl->captureTexture})
            m_impl->releaseScratch(*scratch);
        if (m_impl->window) {
            SDL_ReleaseWindowFromGPUDevice(m_impl->device.handle(), m_impl->window);
            SDL_DestroyWindow(m_impl->window);
            m_impl->window = nullptr;
        }
    }
    m_impl->device.destroy();
}

void SdlGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->vram.attach(vram, vramSize);
    m_impl->transferCommand = {};
    m_impl->patchingHostWrite = false;
    m_impl->blockWrite = false;
    m_impl->blockPayload.clear();
    m_impl->transfer = std::make_unique<GsTransferEngine>(m_impl->vram);
    m_impl->transfer->setResolveHook([impl = m_impl.get()](const GsPageSet &pages) {
        // A local copy also asks for the pages it writes: every byte of them
        // when its two formats differ.
        const GSBitBltBuf &blt = impl->transferCommand.bitbltbuf;
        const bool oneFormat = impl->transferCommand.direction != 2u || blt.spsm == blt.dpsm;
        impl->settleFor(pages, oneFormat ? blt.spsm : uint32_t(GS_PSM_CT32));
    });
    m_impl->transfer->setInvalidateHook([impl = m_impl.get()](const GsPageSet &pages) {
        impl->invalidatePages(pages, impl->transferCommand.bitbltbuf.dpsm);
    });
    if (!m_impl->targets)
        m_impl->targets = std::make_unique<GsTargetCache>(m_impl->device, m_impl->vram);
    if (!m_impl->textures)
        m_impl->textures = std::make_unique<GsTextureCache>(m_impl->device, m_impl->vram,
                                                            *m_impl->targets);
    m_impl->targets->setScale(m_impl->scale);
    m_impl->unfilled = nullptr;
    m_impl->targets->reset();
    m_impl->textures->reset();
}

void SdlGpuBackend::Reset() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->clearBatches();
    m_impl->vertices.clear();
    m_impl->transferCommand = {};
    m_impl->patchingHostWrite = false;
    m_impl->blockWrite = false;
    m_impl->blockPayload.clear();
    if (m_impl->transfer)
        m_impl->transfer->reset();
    if (m_impl->textures)
        m_impl->textures->reset();
    m_impl->unfilled = nullptr;
    if (m_impl->targets)
        m_impl->targets->reset();
}

void SdlGpuBackend::Submit(const GSPrimitiveBatch &batch) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->submit(batch);
}

void SdlGpuBackend::SubmitMany(const GSPrimitiveBatch *const *batches, size_t count) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    for (size_t i = 0; i < count; ++i)
        m_impl->submit(*batches[i]);
}

void SdlGpuBackend::BeginTransfer(const GSTransferCommand &command) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->transfer)
        return;
    Impl::ScopedTimer timer(m_impl->backendNanos);
    ++m_impl->stats.transfersBegun;
    m_impl->noteTransferInterrupted();
    if (command.direction == 2u) {
        GsPageSet sourcePages;
        gsMarkPages(sourcePages, command.bitbltbuf.sbp,
                    std::max<uint32_t>(command.bitbltbuf.sbw, 1u), command.bitbltbuf.spsm,
                    command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.ssax, command.trxpos.ssay);
        GsPageSet pages = sourcePages;
        gsMarkPages(pages, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u), command.bitbltbuf.dpsm,
                    command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        if (!m_impl->flushDrawsUsing(pages)) return;
        if (m_impl->gpuLocalCopy(command)) {
            m_impl->transferCommand = command;
            return;
        }
    }
    if (command.direction == 0u || command.direction == 2u) {
        GsPageSet pages;
        gsMarkPages(pages, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                    command.bitbltbuf.dpsm,
                    command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        if ((m_impl->pendingSurfacePages & pages).any())
            ++m_impl->stats.transferFlushes;
        if (!m_impl->flushDrawsUsing(pages)) return;
        m_impl->blockWrite = command.direction == 0u &&
            m_impl->targets->canPatchHostBlocks(pages, command.bitbltbuf.dpsm, command.bitbltbuf.dbp,
                                                command.bitbltbuf.dbw, Impl::writtenRegion(command));
        if (!m_impl->blockWrite &&
            (command.direction != 0u || command.bitbltbuf.dpsm != GS_PSM_CT32 ||
             !m_impl->targets->canPatchHostWrite(pages))) {
            GsPageSet covered;
            gsMarkCoveredPages(covered, command.bitbltbuf.dbp,
                               std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                               command.bitbltbuf.dpsm, command.trxreg.rrw, command.trxreg.rrh,
                               command.trxpos.dsax, command.trxpos.dsay);
            if (!m_impl->settleFor(pages, command.bitbltbuf.dpsm, true, covered)) return;
            m_impl->coveredTransferOpen = command.direction == 0u && covered.any();
        }
    }
    m_impl->transferCommand = command;
    m_impl->transfer->begin(command);
}

void SdlGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->stats.transferBytes += sizeBytes;
    if (!m_impl->transfer) return;
    if (m_impl->blockWrite) {
        if (data && sizeBytes != 0u)
            m_impl->receiveBlockWrite(data, sizeBytes);
        return;
    }
    const auto before = m_impl->transfer->snapshot();
    const auto &command = m_impl->transferCommand;
    GsPageSet pages;
    if (before.direction == 0u && before.totalPixels != 0u &&
        command.bitbltbuf.dpsm == GS_PSM_CT32 && data && sizeBytes != 0u) {
        gsMarkPages(pages, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u), GS_PSM_CT32,
                    command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        // Draws can occur between IMAGE fragments, so recheck ownership at
        // each payload before any CPU bytes change.
        if (!m_impl->flushDrawsUsing(pages)) return;
        m_impl->patchingHostWrite = m_impl->targets->canPatchHostWrite(pages);
        GsPageSet covered;
        gsMarkCoveredPages(covered, command.bitbltbuf.dbp,
                           std::max<uint32_t>(command.bitbltbuf.dbw, 1u), GS_PSM_CT32,
                           command.trxreg.rrw, command.trxreg.rrh,
                           command.trxpos.dsax, command.trxpos.dsay);
        if (!m_impl->patchingHostWrite) {
            if (!m_impl->settleFor(pages, GS_PSM_CT32, true, covered)) return;
            m_impl->coveredTransferOpen = m_impl->coveredTransferOpen || covered.any();
        }
    }
    m_impl->transfer->upload(data, sizeBytes);
    if (m_impl->coveredTransferOpen) {
        const auto state = m_impl->transfer->snapshot();
        m_impl->coveredTransferOpen = state.direction == 0u && state.copiedPixels < state.totalPixels;
    }
    if (m_impl->patchingHostWrite) {
        const auto after = m_impl->transfer->snapshot();
        if (after.copiedPixels > before.copiedPixels)
            m_impl->targets->patchHostWrite(pages, command.bitbltbuf.dbp,
                std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw,
                before.copiedPixels, after.copiedPixels);
        m_impl->patchingHostWrite = false;
    }
}

void SdlGpuBackend::Flush() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->flushDraws();
}

void SdlGpuBackend::TextureFlush() {
    // The texture cache is keyed on local-memory ranges and invalidated by the
    // transfers that write them, so an explicit TEXFLUSH has nothing to do.
}

void SdlGpuBackend::Sync(GSSyncReason reason) {
    std::lock_guard lock(m_impl->mutex);
    switch (reason) {
    case GSSyncReason::LocalToHost:
    case GSSyncReason::DebugReadback:
    case GSSyncReason::Reset:
        m_impl->settleAll();
        break;
    case GSSyncReason::Finish:
    case GSSyncReason::Presentation:
    default:
        m_impl->flushDraws();
        break;
    }
}

PresentationFrame SdlGpuBackend::Present(const GSPresentationRequest &request) {
    return DisplayPreparedPresentation(PreparePresentation(request));
}

GSPresentationTicket SdlGpuBackend::PreparePresentation(const GSPresentationRequest &request) {
    auto prepared = m_impl->leasePresentation();
    prepared->sourceVsyncTick = request.vsyncTick;
    auto &slot = prepared->pool->slots[prepared->slot];
    Impl::PresentStage stage;
    {
        std::lock_guard lock(m_impl->mutex);
        Impl::ScopedTimer timer(m_impl->backendNanos);
        m_impl->retirePresentationFences(slot);
        m_impl->preparingSlot = &slot;
        struct ClearPreparingSlot {
            Impl &impl;
            ~ClearPreparingSlot() { impl.preparingSlot = nullptr; }
        } clearPreparingSlot{*m_impl};
        m_impl->presentSource = slot.texture;
        m_impl->presentSourceWidth = slot.width;
        m_impl->presentSourceHeight = slot.height;
        m_impl->reportStats();
        m_impl->lastError.clear();
        m_impl->finishBlockWrite();
        m_impl->applyRequestedScale();
        m_impl->acquirePresentation(request, stage);
        m_impl->finishPresentation(stage);
        // Whatever the presentation itself did not submit; a frame's work
        // never waits for the next one.
        if (m_impl->device.valid() && !m_impl->device.submitCommands())
            m_impl->setError(std::string("SDL_SubmitGPUCommandBuffer(frame): ") + SDL_GetError());
        m_impl->device.keepPipelines();
        if (m_impl->textures && m_impl->batches.empty())
            m_impl->textures->endFrame();
        if (!m_impl->lastError.empty())
            throw std::runtime_error(m_impl->lastError);
    }
    prepared->haveFrame = stage.haveFrame;
    prepared->gsActive = stage.gsActive;
    prepared->download = stage.download;
    prepared->frame = std::move(stage.frame);
    return prepared;
}

PresentationFrame SdlGpuBackend::DisplayPreparedPresentation(const GSPresentationTicket &ticket) {
    const auto *prepared = dynamic_cast<const Impl::PreparedFrame *>(ticket.get());
    if (!prepared || prepared->pool != m_impl->presentationPool)
        throw std::invalid_argument("SDL GPU presentation ticket belongs to another backend");
    Impl::DisplayTimer timer(m_impl->displayNanos);
    {
        std::lock_guard lock(prepared->pool->mutex);
        if (prepared->pool->closing)
            throw std::runtime_error("SDL GPU presentation cancelled");
    }
    auto &slot = prepared->pool->slots[prepared->slot];
    if (prepared->haveFrame && m_impl->window != nullptr) {
        if (slot.prepared && !SDL_WaitForGPUFences(m_impl->device.handle(), true, &slot.prepared, 1))
            throw std::runtime_error(std::string("SDL_WaitForGPUFences(snapshot): ") + SDL_GetError());
        std::string error;
        if (!m_impl->showInWindow(&slot, error))
            throw std::runtime_error(error);
        m_impl->lastDisplayedSlot = prepared->slot;
        m_impl->lastGameFrame = m_impl->lastShown;
        m_impl->updatePerformanceTitle(prepared->gsActive);
    }
    PresentationFrame frame = prepared->frame;
    if (prepared->download) {
        std::string error;
        if (!m_impl->device.downloadTexture(slot.texture, slot.width, slot.height, frame.pixels, error))
            throw std::runtime_error(error);
    }
    if (prepared->haveFrame)
        m_impl->capturePresentedFrame(slot, prepared->sourceVsyncTick);
    return frame;
}

void SdlGpuBackend::CancelPreparedPresentations() noexcept {
    std::lock_guard lock(m_impl->presentationPool->mutex);
    m_impl->presentationPool->closing = true;
    m_impl->presentationPool->available.notify_all();
}

bool SdlGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->device.valid() || !gsIsColorFramePsm(context.frame.psm))
        return false;
    if (!m_impl->flushDraws())
        return false;

    std::string error;
    GsSurface *surface = m_impl->targets->acquire(
        context.frame.fbp << 5u, context.frame.fbw, context.frame.psm, false,
        static_cast<uint32_t>(context.scissor.x1) + 1u,
        static_cast<uint32_t>(context.scissor.y1) + 1u, error);
    if (!surface || !m_impl->targets->prepareColorView(*surface, error)) {
        m_impl->setError(std::move(error));
        return false;
    }
    return m_impl->clearSurface(*surface,
                                static_cast<float>(rgba & 0xffu) / 255.0f,
                                static_cast<float>((rgba >> 8u) & 0xffu) / 255.0f,
                                static_cast<float>((rgba >> 16u) & 0xffu) / 255.0f,
                                static_cast<float>((rgba >> 24u) & 0xffu) / 255.0f);
}

uint32_t SdlGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->transfer)
        return 0u;
    return m_impl->transfer->consumeLocalToHost(dst, maxBytes);
}

uint32_t SdlGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw,
                                 uint32_t x, uint32_t y) const {
    std::lock_guard lock(m_impl->mutex);
    GsPageSet pages;
    gsMarkPages(pages, base, bw, psm, x + 1u, y + 1u);
    m_impl->finishBlockWrite();
    m_impl->settleFor(pages, psm);
    return m_impl->vram.read(psm, base, bw, x, y);
}

void SdlGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw,
                              uint32_t x, uint32_t y, uint32_t value) {
    std::lock_guard lock(m_impl->mutex);
    GsPageSet pages;
    gsMarkPages(pages, base, bw, psm, x + 1u, y + 1u);
    m_impl->finishBlockWrite();
    m_impl->settleFor(pages, psm, true);
    m_impl->vram.write(psm, base, bw, x, y, value);
    m_impl->invalidatePages(pages, psm);
}

void SdlGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const {
    std::lock_guard lock(m_impl->mutex);
    m_impl->settleAll();
    out.assign(m_impl->vram.data(), m_impl->vram.data() + m_impl->vram.size());
}

GSTransferSnapshot SdlGpuBackend::GetTransferSnapshot() const {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->transfer)
        return {};
    return m_impl->transfer->snapshot();
}

void SdlGpuBackend::setCompletedRenderCounter(CompletedRenderCounter counter) {
    m_impl->completedRenderCounter = counter;
    m_impl->titleSampleStart = {};
    m_impl->titlePresents = m_impl->titleActiveFrames = 0u;
}

void SdlGpuBackend::setResolutionPercent(uint32_t percent) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->flushDraws();
    std::string error;
    m_impl->scale = GsScale::fromPercent(percent);
    if (m_impl->targets) {
        m_impl->targets->resolveAll(error);
        m_impl->targets->setScale(m_impl->scale);
    }
    if (m_impl->device.valid())
        m_impl->device.prepareKnownPipelines(m_impl->scale);
    m_impl->activeScale.store(m_impl->scale.percent(), std::memory_order_release);
}

uint32_t SdlGpuBackend::resolutionPercent() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->scale.percent();
}

void SdlGpuBackend::requestResolutionPercent(uint32_t percent) {
    m_impl->requestedScale.store(std::max(percent, 1u), std::memory_order_release);
}

uint32_t SdlGpuBackend::activeResolutionPercent() const {
    return m_impl->activeScale.load(std::memory_order_acquire);
}

void SdlGpuBackend::setGameWidescreenQuery(GameWidescreenQuery query) {
    m_impl->widescreenQuery = query;
}

int SdlGpuBackend::gameWidescreen() const {
    return m_impl->gameWidescreen();
}

void SdlGpuBackend::setOverlay(SdlGpuOverlay *overlay) {
    m_impl->overlay = overlay;
    m_impl->overlayCaptured = false;
}

void SdlGpuBackend::setDisplayOptions(const SdlGpuDisplayOptions &options) {
    m_impl->displayOptions = options;
    m_impl->removeLineBlend.store(options.removeLineBlend, std::memory_order_relaxed);
}

const SdlGpuDisplayOptions &SdlGpuBackend::displayOptions() const {
    return m_impl->displayOptions;
}

bool SdlGpuBackend::supportsPresentMode(SDL_GPUPresentMode mode) const {
    return m_impl->window &&
           SDL_WindowSupportsGPUPresentMode(m_impl->device.handle(), m_impl->window, mode);
}

SDL_Window *SdlGpuBackend::window() const {
    return m_impl->window;
}

SDL_GPUDevice *SdlGpuBackend::gpuDevice() const {
    return m_impl->device.handle();
}

SDL_GPUTextureFormat SdlGpuBackend::windowTextureFormat() const {
    return m_impl->window ? SDL_GetGPUSwapchainTextureFormat(m_impl->device.handle(), m_impl->window)
                          : SDL_GPU_TEXTUREFORMAT_INVALID;
}

SdlPadInput &SdlGpuBackend::padInput() {
    return m_impl->pad;
}

SdlGpuRect SdlGpuBackend::displayRect() const {
    return m_impl->lastRect;
}

void SdlGpuBackend::requestCapture(bool withOverlay, SdlGpuCaptureCallback done) {
    m_impl->captureRequests.push_back({withOverlay, std::move(done)});
}

bool SdlGpuBackend::openWindow(const char *title, uint32_t width, uint32_t height,
                               std::string &error) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }
    if (m_impl->window != nullptr)
        return true;

    if (width == 0u || height == 0u) {
        // 4:3, at the largest whole multiple of the GS height that leaves
        // room on the desktop.
        SDL_Rect usable{0, 0, 1280, 960};
        SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable);
        const uint32_t multiple = std::max<uint32_t>(
            1u, static_cast<uint32_t>(usable.h * 0.85 / 448.0));
        height = 448u * multiple;
        width = height * 4u / 3u;
    }
    // High pixel density: on a scaled desktop the swapchain is then as many
    // pixels as the window covers, rather than its logical size stretched by
    // the compositor, which would shrink a high internal resolution and blur
    // what is left.
    m_impl->window = SDL_CreateWindow(title, static_cast<int>(width), static_cast<int>(height),
                                      SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!m_impl->window) {
        error = std::string("SDL_CreateWindow: ") + SDL_GetError();
        return false;
    }
    setWindowIcon(m_impl->window);
    // Handhelds (PS2X_FULLSCREEN=1, as the software window uses): the whole
    // screen from the start.
    if (const char *full = std::getenv("PS2X_FULLSCREEN"); full && full[0] == '1')
        SDL_SetWindowFullscreen(m_impl->window, true);
    if (!SDL_ClaimWindowForGPUDevice(m_impl->device.handle(), m_impl->window)) {
        error = std::string("SDL_ClaimWindowForGPUDevice: ") + SDL_GetError();
        SDL_DestroyWindow(m_impl->window);
        m_impl->window = nullptr;
        return false;
    }
    SDL_ShowWindow(m_impl->window);
    SDL_RaiseWindow(m_impl->window);
    std::string inputError;
    if (!m_impl->pad.initialize(inputError))
        std::fprintf(stderr, "[pad] %s; keyboard remains available\n", inputError.c_str());
    return true;
}

bool SdlGpuBackend::hasWindow() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->window != nullptr;
}

// Window thread only, like everything the window and pad touch, so neither
// takes the backend lock: the overlay calls back into the backend from here.
bool SdlGpuBackend::pumpEvents() {
    if (!m_impl->window)
        return true;
    return m_impl->pumpEvents();
}

void SdlGpuBackend::hostPadState(uint32_t &held, uint32_t &pressed, uint32_t &sticks) const {
    m_impl->pad.read(held, pressed, sticks);
}

bool SdlGpuBackend::deviceReady() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->device.valid();
}

std::string SdlGpuBackend::driverName() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->device.driverName();
}

std::string SdlGpuBackend::videoDriverName() const {
    const char *driver = SDL_GetCurrentVideoDriver();
    return driver != nullptr ? driver : "none";
}

std::string SdlGpuBackend::lastError() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->lastError;
}

SdlGpuStats SdlGpuBackend::stats() const {
    std::lock_guard lock(m_impl->mutex);
    SdlGpuStats result = m_impl->stats;
    if (m_impl->targets) {
        const GsTargetCacheStats &cache = m_impl->targets->stats();
        result.colorResolves = cache.colorResolves;
        result.colorRefreshes = cache.colorRefreshes;
        result.resolvedPixels = cache.resolvedPixels;
        result.refreshedPixels = cache.refreshedPixels;
        result.surfacesCreated = cache.surfacesCreated;
    }
    if (m_impl->textures) {
        const GsTextureCacheStats &cache = m_impl->textures->stats();
        result.textureLookups = cache.lookups;
        result.textureHits = cache.hits;
        result.textureBuilds = cache.builds;
        result.textureInvalidations = cache.invalidations;
        result.textureEvictions = cache.evictions;
        result.texelsExpanded = cache.texelsExpanded;
        result.texturePartialUpdates = cache.partialUpdates;
        result.texelsUpdated = cache.texelsUpdated;
        result.textureContentHits = cache.contentHits;
        result.texelsUploaded = cache.texelsUploaded;
        result.texturesFromRenderTargets = cache.renderTargetSources;
    }
    result.pipelinesCreated = m_impl->device.pipelineCount();
    return result;
}

void SdlGpuBackend::resetStats() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->stats = {};
    if (m_impl->targets)
        m_impl->targets->resetStats();
    if (m_impl->textures)
        m_impl->textures->resetStats();
}

std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        error = std::string("SDL_InitSubSystem(video): ") + SDL_GetError();
        return nullptr;
    }
    auto backend = std::make_unique<SdlGpuBackend>();
    if (!backend->m_impl->device.create(error))
        return nullptr;
    if (!backend->m_impl->createDummyTexture()) {
        error = backend->m_impl->lastError;
        return nullptr;
    }
    backend->m_impl->targets = std::make_unique<GsTargetCache>(
        backend->m_impl->device, backend->m_impl->vram);
    backend->m_impl->textures = std::make_unique<GsTextureCache>(
        backend->m_impl->device, backend->m_impl->vram, *backend->m_impl->targets);
    return backend;
}

} // namespace dq8::gfx
