#include "gfx/backends/sdlgpu/sdlgpu_backend.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_draws.h"
#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_stream.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "gfx/backends/sdlgpu/sdlgpu_textures.h"
#include "gfx/gs/gs_state.h"
#include "gfx/gs/gs_transfer.h"
#include "gfx/gs/gs_vram.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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

// DQ8_GFX_SCREENSHOT_DIR makes the runtime latch the pixels of each frame, so
// they have to be read back even when a window shows them.
bool gsScreenshotEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_SCREENSHOT_DIR");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

// DQ8_GFX_PRESENT_FROM_MEMORY shows what local memory has, which is what the
// software backend reads. It answers "is the difference in what was drawn, or
// in how it was read back for display" in one run.
bool presentsFromMemory() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_PRESENT_FROM_MEMORY");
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

GsRegion regionOf(const GsRect &rect) {
    return {rect.x, rect.y, rect.x + rect.width, rect.y + rect.height};
}

// Alpha is kept, not forced opaque: the PCRTC blends the two read circuits
// using circuit 1's alpha.
void unpackDisplayColor(uint32_t psm, uint32_t value, uint8_t *rgba) {
    if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) {
        const uint32_t r = value & 31u;
        const uint32_t g = (value >> 5u) & 31u;
        const uint32_t b = (value >> 10u) & 31u;
        rgba[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
        rgba[1] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
        rgba[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
        rgba[3] = (value & 0x8000u) != 0u ? 0x80u : 0u;
        return;
    }
    rgba[0] = static_cast<uint8_t>(value);
    rgba[1] = static_cast<uint8_t>(value >> 8u);
    rgba[2] = static_cast<uint8_t>(value >> 16u);
    rgba[3] = psm == GS_PSM_CT24 ? 0u : static_cast<uint8_t>(value >> 24u);
}

// What alpha a display buffer of this PSM can actually hold. A render target
// is RGBA8 whatever it represents, and still has the alpha the draws wrote.
uint8_t displayAlphaForPsm(uint32_t psm, uint8_t stored) {
    if (psm == GS_PSM_CT24)
        return 0u;
    if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
        return stored >= 0x80u ? 0x80u : 0u;
    return stored;
}

} // namespace

struct SdlGpuBackend::Impl {
    mutable std::mutex mutex;
    SdlGpuStats stats{};
    std::string lastError;

    // Each of these uses the ones before it, also while it is torn down.
    const std::shared_ptr<SdlGpuDevice> sharedDevice;
    SdlGpuDevice &device = *sharedDevice;
    // The backend whose window shows this one's pictures, if that is another.
    Impl *const owner;
    GsVram vram;
    GsGpuStream stream{device, owner ? SdlGpuWork::Extra : SdlGpuWork::Game};
    GsTargetCache targets{device, stream, vram};
    GsTextureCache textures{device, stream, vram, targets};
    GsDrawRecorder recorder{device, stream, targets, textures, stats};
    GsTransferEngine transfer{vram};

    // Set when this backend owns the window. Present() then composes into the
    // swapchain instead of handing pixels back through host memory.
    SDL_Window *window = nullptr;
    struct PresentationSlot {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        SdlGpuFence prepared;
        SDL_GPUFence *displayed = nullptr;
        bool leased = false;
    };
    struct PresentationPool {
        const std::shared_ptr<SdlGpuDevice> device;
        std::mutex mutex;
        std::condition_variable available;
        // A slot has no texture until it is first needed.
        std::vector<PresentationSlot> slots;
        bool closing = false;
        PresentationPool(std::shared_ptr<SdlGpuDevice> device, size_t slots)
            : device(std::move(device)), slots(slots) {}
    };
    struct PreparedFrame final : GSPreparedPresentation {
        std::shared_ptr<PresentationPool> pool;
        size_t slot;
        PresentationFrame frame;
        // `download`: the pixels are still to be read back from the slot.
        bool haveFrame = false, gsActive = false, download = false;
        PreparedFrame(std::shared_ptr<PresentationPool> pool, size_t slot)
            : pool(std::move(pool)), slot(slot) {}
        ~PreparedFrame() override {
            std::lock_guard lock(pool->mutex);
            pool->slots[slot].leased = false;
            pool->available.notify_one();
        }
        bool ready() const override {
            const SdlGpuFence &fence = pool->slots[slot].prepared;
            return !fence || pool->device->queue().done(fence);
        }
    };
    struct StartedWork final : GSPreparedPresentation {
        const std::shared_ptr<SdlGpuDevice> device;
        SdlGpuFence fence;
        explicit StartedWork(std::shared_ptr<SdlGpuDevice> device) : device(std::move(device)) {}
        bool ready() const override { return !fence || device->queue().done(fence); }
    };
    const std::shared_ptr<PresentationPool> presentationPool;
    bool windowCloseRequested = false;
    SdlPadInput pad;

    // Window-thread state: the overlay, how the picture is fitted, and the
    // textures the fitting and captures need.
    SdlGpuOverlay *overlay = nullptr;
    bool overlayCaptured = false;
    SdlGpuDisplayOptions displayOptions{};
    SDL_GPUPresentMode appliedPresentMode = SDL_GPU_PRESENTMODE_VSYNC;
    SdlGpuBackend::GameWidescreenQuery widescreenQuery = nullptr;
    // The picture on screen, a companion's or one of this backend's.
    std::shared_ptr<PresentationPool> lastPool;
    size_t lastDisplayedSlot = 0u;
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
    std::atomic<uint32_t> requestedScale{0u};
    std::atomic<uint32_t> activeScale{1u};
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

    // A companion draws ahead of time, so more of its pictures are waiting.
    Impl(std::shared_ptr<SdlGpuDevice> gpu, Impl *owner)
        : sharedDevice(std::move(gpu)), owner(owner),
          presentationPool(std::make_shared<PresentationPool>(sharedDevice, owner ? 8u : 3u)) {
        transfer.setReadHook([this](const GsRect &rect) {
            makeReadable(rect.base, rect.bufferWidth, rect.psm, regionOf(rect));
        });
        transfer.setWriteHook([this](const GsRect &rect) {
            targets.hostWrite(rect.base, rect.bufferWidth, rect.psm, regionOf(rect));
        });
    }

    // -----------------------------------------------------------------
    // Local memory
    // -----------------------------------------------------------------

    // Brings back from the GPU what the CPU is about to read.
    void makeReadable(uint32_t base, uint32_t bufferWidth, uint32_t psm, const GsRegion &region) {
        GsPageSet pages;
        targets.addStalePages(base, bufferWidth, psm, region, pages);
        targets.resolve(pages, lastError);
    }

    // Leaves local memory as the only copy of anything.
    void dropGpuState() {
        recorder.reset();
        textures.reset();
        targets.reset();
        transfer.reset();
        stream.discard();
    }

    // Depth is never read back, so depth targets start clean at the new size.
    bool changeScale(uint32_t requested) {
        recorder.close(lastError);
        if (!targets.resolveAll(lastError))
            return false;
        recorder.reset();
        targets.setScale(requested);
        activeScale.store(targets.scale(), std::memory_order_release);
        return true;
    }

    // Applied at the start of a presentation, an ordered point in the GS
    // command stream, so no draw of the frame in progress sees half a change.
    void applyRequestedScale() {
        const uint32_t requested = owner ? owner->activeScale.load(std::memory_order_acquire)
                                         : requestedScale.exchange(0u, std::memory_order_acq_rel);
        if (requested == 0u || requested == targets.scale())
            return;
        const bool changed = changeScale(requested);
        if (owner)
            return;
        if (changed)
            std::fprintf(stderr, "[gfx] internal resolution %ux\n", targets.scale());
        else
            std::fprintf(stderr, "[gfx] internal resolution stays %ux: %s\n", targets.scale(), lastError.c_str());
    }

    // -----------------------------------------------------------------
    // Counters
    // -----------------------------------------------------------------

    SdlGpuStats collectStats() const {
        SdlGpuStats result = stats;
        const GsGpuStreamStats &gpu = stream.stats();
        result.submissions = gpu.submissions;
        result.renderPasses = gpu.renderPasses;
        result.gpuWaits = gpu.waits;
        const GsTargetCacheStats &surfaces = targets.stats();
        result.surfacesCreated = surfaces.surfacesCreated;
        result.colorResolves = surfaces.colorResolves;
        result.colorRefreshes = surfaces.colorRefreshes;
        result.resolvedPixels = surfaces.resolvedPixels;
        result.refreshedPixels = surfaces.refreshedPixels;
        result.pageCopies = surfaces.pageCopies + surfaces.pageReinterprets;
        const GsTextureCacheStats &expanded = textures.stats();
        result.textureLookups = expanded.lookups;
        result.textureHits = expanded.hits + expanded.contentHits;
        result.textureContentHits = expanded.contentHits;
        result.textureBuilds = expanded.builds;
        result.textureEvictions = expanded.evictions;
        result.texelsExpanded = expanded.texelsExpanded;
        result.texturePartialUpdates = expanded.partialUpdates;
        result.texelsUpdated = expanded.texelsUpdated;
        result.texturesFromRenderTargets = expanded.expandedFromTargets;
        result.textureReadbacks = expanded.readbacks;
        result.pipelinesCreated = device.pipelineCount();
        return result;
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
        const SdlGpuStats current = collectStats();
        // The first call establishes the baseline; reporting it would divide by
        // the time since this function was first entered, which is zero.
        if (!primed) {
            primed = true;
            previous = current;
            return;
        }

        const auto delta = [&](uint64_t SdlGpuStats::*counter) {
            return static_cast<unsigned long long>(current.*counter - previous.*counter);
        };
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
        auto sample = [](std::atomic<uint64_t> &nanos, std::atomic<uint64_t> &count,
                         uint64_t &previousNanos, uint64_t &outCount) {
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
                     "[gfx] %.1f fps (backend %.0f%% of wall) over %u frames | transfers=%llu (%llu KiB) "
                     "draws=%llu passes=%llu submissions=%llu gpu-waits=%llu | resolves=%llu "
                     "(%llu Kpx) refreshes=%llu (%llu Kpx) page-copies=%llu | tex builds=%llu "
                     "(%llu Ktexels) same-contents=%llu readbacks=%llu bound-live=%llu feedback-copies=%llu | "
                     "partial-updates=%llu (%llu Ktexels) | gif packets=%llu frontend=%.0f%% | "
                     "native-uploads=%llu upload-path=%.0f%%\n"
                     "  movie: get-picture=%llu (%.0f%%) write-frame=%llu (%.0f%%) "
                     "demux=%llu (%.0f%%) refused=%llu es-buffer-peak=%lluKiB | threads: demux=%u get-picture=%u"
                     " | ee-dispatches=%llu (%llu/frame) throws=%llu\n"
                     "  sched: loop=%llu (%.0f/s) resumes=%llu pumps=%llu enter-guest=%llu suspends=%llu"
                     " | presents native=%llu composed=%llu gpu-composed=%llu dual-circuit=%llu"
                     " | widened-alpha-replays=%llu\n",
                     seconds > 0.0 ? static_cast<double>(interval) / seconds : 0.0,
                     seconds > 0.0 ? (backendSeconds / seconds) * 100.0 : 0.0,
                     interval,
                     delta(&SdlGpuStats::transfersBegun),
                     delta(&SdlGpuStats::transferBytes) / 1024u,
                     delta(&SdlGpuStats::drawCalls),
                     delta(&SdlGpuStats::renderPasses),
                     delta(&SdlGpuStats::submissions),
                     delta(&SdlGpuStats::gpuWaits),
                     delta(&SdlGpuStats::colorResolves),
                     delta(&SdlGpuStats::resolvedPixels) / 1024u,
                     delta(&SdlGpuStats::colorRefreshes),
                     delta(&SdlGpuStats::refreshedPixels) / 1024u,
                     delta(&SdlGpuStats::pageCopies),
                     delta(&SdlGpuStats::textureBuilds),
                     delta(&SdlGpuStats::texelsExpanded) / 1024u,
                     delta(&SdlGpuStats::textureContentHits),
                     delta(&SdlGpuStats::textureReadbacks),
                     delta(&SdlGpuStats::texturesFromLiveTargets),
                     delta(&SdlGpuStats::feedbackCopies),
                     delta(&SdlGpuStats::texturePartialUpdates),
                     delta(&SdlGpuStats::texelsUpdated) / 1024u,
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
                     static_cast<unsigned long long>(stats.widenedAlphaReplays));

        previous = current;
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
    }

    // -----------------------------------------------------------------
    // Presentation
    // -----------------------------------------------------------------

    // The buffer a CRT read circuit scans out, and the part of it on screen.
    struct Circuit {
        uint32_t base = 0u;  // 256-byte block address
        uint32_t bufferWidth = 1u, psm = 0u;
        uint32_t originX = 0u, originY = 0u, width = 0u, height = 0u;
    };

    // The picture: the background, circuit 2 in front of it unless `background`
    // says to leave it out, then circuit 1 blended over that.
    struct Picture {
        Circuit circuit1, circuit2;
        // FFMD=1 scans a half-height buffer out twice.
        bool halfHeight = false;
        bool background = false, fixedAlpha = false;
        uint32_t alpha = 0u, bgcolor = 0u;
        // Physical pixels per GS pixel, and how many of them.
        uint32_t scale = 1u, width = 0u, height = 0u;

        GsRegion shown(const Circuit &circuit) const {
            return {circuit.originX, circuit.originY, circuit.originX + circuit.width,
                    circuit.originY + (halfHeight ? (circuit.height + 1u) / 2u : circuit.height)};
        }
    };

    // Reads the display registers. False with both circuits off.
    bool decodeDisplay(const GSPresentationRequest &request, Picture &picture, PresentationFrame &frame) {
        const GsPmodeState pmode = gsDecodePmode(request.pmode);
        const GsSmode2State smode2 = gsDecodeSmode2(request.smode2);
        GsDisplaySetup circuit1 = gsDecodeDisplay(request.dispfb1, request.display1, pmode.enableCircuit1);
        const GsDisplaySetup circuit2 = gsDecodeDisplay(request.dispfb2, request.display2, pmode.enableCircuit2);
        if (!circuit1.valid && !circuit2.valid)
            return false;
        // DQ8 shows the same buffer on both circuits a line apart and blends
        // them 50/50, which hid interlace flicker on a TV. On a progressive
        // display it only blurs, by a native line at every internal scale.
        // Reading both at one origin leaves the blend a no-op.
        const Impl &settings = owner ? *owner : *this;
        if (settings.removeLineBlend.load(std::memory_order_relaxed) && circuit1.valid && circuit2.valid &&
            circuit1.fbp == circuit2.fbp && circuit1.psm == circuit2.psm &&
            circuit1.fbw == circuit2.fbw && circuit1.originX == circuit2.originX &&
            (circuit1.originY == circuit2.originY + 1u || circuit2.originY == circuit1.originY + 1u))
            circuit1.originY = circuit2.originY;

        const auto circuitOf = [](const GsDisplaySetup &setup) {
            return Circuit{setup.fbp << 5u, std::max(setup.fbw, 1u), setup.psm & 0x3fu,
                           setup.originX,   setup.originY,           setup.width, setup.height};
        };
        const GsDisplaySetup &primary = circuit1.valid ? circuit1 : circuit2;
        frame.displayFbp = frame.sourceFbp = primary.fbp;
        picture.circuit1 = circuitOf(primary);
        picture.halfHeight = smode2.interlaced && smode2.frameMode;
        picture.bgcolor = static_cast<uint32_t>(request.bgcolor);
        picture.scale = targets.scale();
        picture.width = primary.width;
        picture.height = primary.height;
        if (circuit1.valid && circuit2.valid) {
            ++stats.secondaryDisplayCircuits;
            picture.circuit2 = circuitOf(circuit2);
            picture.background = pmode.blendWithBackground;
            picture.fixedAlpha = pmode.useFixedAlpha;
            picture.alpha = pmode.fixedAlpha;
            picture.width = std::max(circuit1.width, circuit2.width);
            picture.height = std::max(circuit1.height, circuit2.height);
        } else {
            // One circuit is shown as it is: at full weight over anything.
            picture.background = picture.fixedAlpha = true;
            picture.alpha = 255u;
            // The frontend can point at the context frame that actually holds
            // the image when the CRTC's own DISPFB has not caught up.
            if (request.hasPreferredSource && request.preferredDestFbp == primary.fbp &&
                gsIsColorFramePsm(request.preferredSource.psm)) {
                picture.circuit1.base = request.preferredSource.fbp;
                picture.circuit1.bufferWidth = std::max<uint32_t>(request.preferredSource.fbw, 1u);
                picture.circuit1.psm = request.preferredSource.psm;
                picture.circuit1.originX = picture.circuit1.originY = 0u;
                frame.sourceFbp = request.preferredSource.fbp;
                frame.usedPreferred = true;
            }
        }
        picture.width *= picture.scale;
        picture.height *= picture.scale;
        return true;
    }

    // The render target a circuit shows, current over that part. This is what
    // makes 4K real: nothing is downsampled on the way to the screen. Null
    // where local memory has to be read instead.
    GsSurface *displayedTarget(const Picture &picture, const Circuit &circuit) {
        if (presentsFromMemory() || (circuit.base & 31u) != 0u || !gsIsColorFramePsm(circuit.psm))
            return nullptr;
        const GsRegion shown = picture.shown(circuit);
        // DQ8's second circuit reaches one line past the end of its buffer.
        // That line stays black: showing it would mean bringing in the pages
        // of the next buffer every frame.
        const GsSurface *drawn = targets.find(circuit.base, circuit.bufferWidth,
                                              circuit.psm == GS_PSM_CT24 ? uint32_t(GS_PSM_CT32) : circuit.psm);
        const uint32_t rows = drawn && drawn->height + 1u == shown.y1 ? drawn->height : shown.y1;
        GsSurface *surface = targets.acquire(circuit.base, circuit.bufferWidth, circuit.psm, false, rows, lastError);
        if (!surface)
            return nullptr;
        GsCells cells;
        surface->addCells(shown, cells);
        return targets.holds(*surface, cells) || targets.makeCurrent(*surface, cells, lastError) ? surface : nullptr;
    }

    bool sizeSlot(PresentationSlot &slot, uint32_t width, uint32_t height) {
        if (slot.texture && slot.width == width && slot.height == height)
            return true;
        if (slot.texture)
            SDL_ReleaseGPUTexture(device.handle(), slot.texture);
        slot.texture = device.createTexture(width, height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
                                            lastError);
        slot.width = width;
        slot.height = height;
        return slot.texture != nullptr;
    }

    // gs_display.frag; composeOnCpu is the same arithmetic.
    bool composeOnGpu(const Picture &picture, PresentationSlot &slot) {
        const char *disabled = std::getenv("DQ8_GFX_DISABLE_GPU_COMPOSE");
        if (disabled && *disabled && std::strcmp(disabled, "0") != 0)
            return false;
        const GsSurface *first = displayedTarget(picture, picture.circuit1);
        const GsSurface *second =
            !first || picture.background ? first : displayedTarget(picture, picture.circuit2);
        if (!second)
            return false;
        SDL_GPUGraphicsPipeline *pipeline = device.screenPipeline(GsScreenShader::Display, lastError);
        if (!pipeline || !sizeSlot(slot, picture.width, picture.height))
            return false;

        GsDisplayUniforms uniforms{};
        uniforms.control[0] = picture.scale;
        uniforms.control[1] = picture.halfHeight;
        uniforms.control[2] = picture.fixedAlpha;
        uniforms.control[3] = picture.background;
        const auto configure = [&](uint32_t (&out)[4], const Circuit &circuit) {
            out[0] = circuit.originX;
            out[1] = circuit.originY;
            out[2] = circuit.width * picture.scale;
            out[3] = circuit.height * picture.scale;
        };
        configure(uniforms.circuit1, picture.circuit1);
        configure(uniforms.circuit2, picture.circuit2);
        uniforms.format[0] = picture.circuit1.psm;
        uniforms.format[1] = picture.circuit2.psm;
        uniforms.format[2] = picture.alpha;
        uniforms.format[3] = picture.bgcolor;

        GsGpuStream::Pass pass{};
        pass.pipeline = pipeline;
        pass.target = slot.texture;
        pass.replacesTarget = true;
        pass.viewport = pass.scissor = {0, 0, int(picture.width), int(picture.height)};
        pass.textures = {first->texture, second->texture};
        pass.uniforms = std::bit_cast<std::array<uint32_t, 16>>(uniforms);
        pass.uniformBytes = sizeof(uniforms);
        stream.pass(pass);
        ++stats.gpuComposedPresents;
        return true;
    }

    // What a circuit shows, as RGBA8 rows of physical pixels; black where
    // there is nothing to show.
    std::vector<uint8_t> readCircuit(const Picture &picture, const Circuit &circuit) {
        const uint32_t scale = picture.scale, width = circuit.width * scale, height = circuit.height * scale;
        std::vector<uint8_t> out(size_t(width) * height * 4u);
        if (!gsIsColorFramePsm(circuit.psm))
            return out;
        GsSurface *surface = displayedTarget(picture, circuit);
        std::vector<uint8_t> pixels;
        if (surface && !targets.download(*surface, pixels, lastError))
            return out;
        if (!surface)
            makeReadable(circuit.base, circuit.bufferWidth, circuit.psm, picture.shown(circuit));
        for (uint32_t y = 0u; y < height; ++y) {
            // The row within the GS pixel is kept, so a scaled source
            // contributes all of its detail.
            const uint32_t row = circuit.originY + (picture.halfHeight ? y / scale / 2u : y / scale);
            uint8_t *rgba = out.data() + size_t(y) * width * 4u;
            for (uint32_t x = 0u; x < width; ++x, rgba += 4u) {
                if (!surface) {
                    unpackDisplayColor(circuit.psm, vram.read(circuit.psm, circuit.base, circuit.bufferWidth,
                                                              circuit.originX + x / scale, row), rgba);
                    continue;
                }
                const uint32_t sourceX = circuit.originX * scale + x, sourceY = row * scale + y % scale;
                if (sourceX >= surface->width * scale || sourceY >= surface->height * scale)
                    continue;
                std::memcpy(rgba, pixels.data() + (size_t(sourceY) * surface->width * scale + sourceX) * 4u, 4u);
                rgba[3] = displayAlphaForPsm(circuit.psm, rgba[3]);
            }
        }
        return out;
    }

    std::vector<uint8_t> composeOnCpu(const Picture &picture) {
        const std::vector<uint8_t> front = readCircuit(picture, picture.circuit1);
        const std::vector<uint8_t> back =
            picture.background ? std::vector<uint8_t>{} : readCircuit(picture, picture.circuit2);
        const auto pixelOf = [&](const std::vector<uint8_t> &rows, const Circuit &circuit, uint32_t x,
                                 uint32_t y) -> const uint8_t * {
            const uint32_t width = circuit.width * picture.scale;
            return rows.empty() || x >= width || y >= circuit.height * picture.scale
                       ? nullptr
                       : rows.data() + (size_t(y) * width + x) * 4u;
        };
        std::vector<uint8_t> out(size_t(picture.width) * picture.height * 4u);
        uint8_t *rgba = out.data();
        for (uint32_t y = 0u; y < picture.height; ++y) {
            for (uint32_t x = 0u; x < picture.width; ++x, rgba += 4u) {
                for (uint32_t channel = 0u; channel < 3u; ++channel)
                    rgba[channel] = static_cast<uint8_t>(picture.bgcolor >> (channel * 8u));
                if (const uint8_t *under = pixelOf(back, picture.circuit2, x, y))
                    std::memcpy(rgba, under, 3u);
                if (const uint8_t *over = pixelOf(front, picture.circuit1, x, y)) {
                    // MMOD picks ALP over circuit 1's own alpha; the doubling
                    // is the GS's /128 alpha convention again.
                    const int weight =
                        static_cast<int>(picture.fixedAlpha ? picture.alpha : std::min(255u, over[3] * 2u));
                    for (uint32_t channel = 0u; channel < 3u; ++channel)
                        rgba[channel] =
                            static_cast<uint8_t>(rgba[channel] + (over[channel] - rgba[channel]) * weight / 255);
                }
                // The screen has no alpha channel.
                rgba[3] = 0xffu;
            }
        }
        return out;
    }

    bool uploadToSlot(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, PresentationSlot &slot) {
        if (!sizeSlot(slot, width, height))
            return false;
        const GsGpuStream::Staging staging = stream.upload(slot.texture, 0u, 0u, width, height, true, lastError);
        if (!staging.data)
            return false;
        for (uint32_t y = 0u; y < height; ++y)
            std::memcpy(staging.data + size_t(y) * staging.rowBytes, pixels.data() + size_t(y) * width * 4u,
                        size_t(width) * 4u);
        return true;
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
            if ((!slot.prepared || device.queue().done(slot.prepared)) &&
                (!slot.displayed || SDL_QueryGPUFence(device.handle(), slot.displayed))) {
                selected = index;
                break;
            }
        }
        auto result = std::make_shared<PreparedFrame>(presentationPool, selected);
        presentationPool->slots[selected].leased = true;
        return result;
    }

    // A leased texture cannot be overwritten until both its CPU ticket and
    // all GPU reads are finished. Live render targets are never leased.
    void retirePresentationFences(PresentationSlot &slot) {
        if ((slot.prepared && !device.queue().wait(slot.prepared)) ||
            (slot.displayed && !SDL_WaitForGPUFences(device.handle(), true, &slot.displayed, 1u)))
            throw std::runtime_error(std::string("SDL_WaitForGPUFences(presentation): ") + SDL_GetError());
        slot.prepared.reset();
        if (slot.displayed)
            SDL_ReleaseGPUFence(device.handle(), std::exchange(slot.displayed, nullptr));
    }

    // Composition runs on the producer; window presentation only reads the
    // completed slot and never touches mutable GS state.
    void prepareFrame(const GSPresentationRequest &request, PresentationSlot &slot, PreparedFrame &prepared) {
        ++stats.presents;
        recorder.close(lastError);
        prepared.gsActive = stats.drawCalls != previousPresentDraws ||
                            stats.transferBytes != previousPresentTransfers;
        previousPresentDraws = stats.drawCalls;
        previousPresentTransfers = stats.transferBytes;

        Picture picture;
        PresentationFrame &frame = prepared.frame;
        bool inSlot = false;
        prepared.haveFrame = device.valid() && vram.attached() && decodeDisplay(request, picture, frame);
        if (prepared.haveFrame) {
            const bool windowed = (owner ? owner->window : window) != nullptr;
            // Screenshots are of the game's own frames.
            const bool wantsPixels = !windowed || (gsScreenshotEnabled() && !owner);
            frame.width = picture.width;
            frame.height = picture.height;
            frame.rowPitchBytes = wantsPixels ? picture.width * 4u : 0u;
            frame.mode = wantsPixels ? GSPresentationMode::HostPixels : GSPresentationMode::BackendNative;
            inSlot = composeOnGpu(picture, slot);
            if (inSlot) {
                // The display consumer can read its immutable slot after later
                // GS work has started.
                prepared.download = wantsPixels;
                stats.nativePresents += wantsPixels ? 0u : 1u;
            } else {
                std::vector<uint8_t> pixels = composeOnCpu(picture);
                ++stats.composedPresents;
                inSlot = windowed && uploadToSlot(pixels, picture.width, picture.height, slot);
                if (wantsPixels)
                    frame.pixels = std::move(pixels);
            }
        }
        // Also with nothing to show: the GPU has the rest of the frame to do.
        stream.play(lastError, inSlot ? &slot.prepared : nullptr);
        targets.endFrame();
        textures.endFrame();
    }

    // -----------------------------------------------------------------
    // Window
    // -----------------------------------------------------------------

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
        PresentationPool &pool = lastPool ? *lastPool : *presentationPool;
        PresentationSlot *slot = nullptr;
        {
            std::lock_guard lock(pool.mutex);
            if (pool.closing)
                return;
            if (lastPool) {
                PresentationSlot &candidate = pool.slots[lastDisplayedSlot];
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
            std::lock_guard lock(pool.mutex);
            slot->leased = false;
            pool.available.notify_one();
        }
        if (!shown && error != lastWindowError)
            std::fprintf(stderr, "[gfx] window refresh: %s\n", error.c_str());
        lastWindowError = shown ? std::string() : error;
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

    // Shows a picture of this backend or of a companion.
    PresentationFrame display(const PreparedFrame &prepared) {
        DisplayTimer timer(displayNanos);
        {
            std::lock_guard lock(prepared.pool->mutex);
            if (prepared.pool->closing)
                throw std::runtime_error("SDL GPU presentation cancelled");
        }
        PresentationSlot &slot = prepared.pool->slots[prepared.slot];
        std::string error;
        if (prepared.haveFrame && window != nullptr) {
            if (slot.prepared && !device.queue().wait(slot.prepared))
                throw std::runtime_error(std::string("SDL_WaitForGPUFences(snapshot): ") + SDL_GetError());
            if (!showInWindow(&slot, error))
                throw std::runtime_error(error);
            lastPool = prepared.pool;
            lastDisplayedSlot = prepared.slot;
            lastGameFrame = lastShown;
            updatePerformanceTitle(prepared.gsActive);
        }
        PresentationFrame frame = prepared.frame;
        if (prepared.download &&
            !device.downloadTexture(slot.texture, slot.width, slot.height, frame.pixels, error))
            throw std::runtime_error(error);
        if (prepared.haveFrame)
            capturePresentedFrame(slot, prepared.sourceVsyncTick);
        return frame;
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
};

SdlGpuBackend::SdlGpuBackend() : m_impl(std::make_unique<Impl>(std::make_shared<SdlGpuDevice>(), nullptr)) {}

SdlGpuBackend::SdlGpuBackend(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}

SdlGpuBackend::~SdlGpuBackend() {
    CancelPreparedPresentations();
    if (!m_impl->device.valid())
        return;
    if (Impl *owner = m_impl->owner; owner && owner->lastPool == m_impl->presentationPool)
        owner->lastPool.reset();
    SDL_GPUDevice *device = m_impl->device.handle();
    for (auto &slot : m_impl->presentationPool->slots) {
        if (slot.prepared)
            m_impl->device.queue().wait(slot.prepared);
        slot.prepared.reset();
        if (slot.displayed) {
            SDL_WaitForGPUFences(device, true, &slot.displayed, 1u);
            SDL_ReleaseGPUFence(device, std::exchange(slot.displayed, nullptr));
        }
        if (slot.texture)
            SDL_ReleaseGPUTexture(device, std::exchange(slot.texture, nullptr));
    }
    for (auto *scratch : {&m_impl->sharpTexture, &m_impl->compositeTexture, &m_impl->captureTexture})
        m_impl->releaseScratch(*scratch);
    if (m_impl->window) {
        SDL_ReleaseWindowFromGPUDevice(device, m_impl->window);
        SDL_DestroyWindow(m_impl->window);
        m_impl->window = nullptr;
    }
    // The rest releases what it made as Impl comes apart, the device last.
}

void SdlGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->dropGpuState();
    m_impl->vram.attach(vram, vramSize);
}

void SdlGpuBackend::Reset() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->dropGpuState();
}

void SdlGpuBackend::Submit(const GSPrimitiveBatch &batch) {
    SubmitRun({&batch.state, batch.vertices.data(), 1u, batch.vertexCount});
}

void SdlGpuBackend::SubmitRun(const GSPrimitiveRun &run) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    if (m_impl->vram.attached())
        m_impl->recorder.submit(run, m_impl->lastError);
}

void SdlGpuBackend::BeginTransfer(const GSTransferCommand &command) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    ++m_impl->stats.transfersBegun;
    if (!m_impl->vram.attached())
        return;
    m_impl->recorder.close(m_impl->lastError);
    // Nobody takes data from a companion, and it would have to wait for the
    // GPU. A transfer done on the GPU still ends the one before it.
    if ((m_impl->owner && command.direction == 1u) || m_impl->recorder.localCopy(command, m_impl->lastError))
        m_impl->transfer.reset();
    else
        m_impl->transfer.begin(command);
}

void SdlGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->stats.transferBytes += sizeBytes;
    // Draws can occur between IMAGE fragments.
    m_impl->recorder.close(m_impl->lastError);
    m_impl->transfer.upload(data, sizeBytes);
}

void SdlGpuBackend::Flush() {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->recorder.close(m_impl->lastError);
}

void SdlGpuBackend::TextureFlush() {
    // The texture cache checks the local memory a texture reads whenever a
    // draw names it, so an explicit TEXFLUSH has nothing to do.
}

void SdlGpuBackend::Sync(GSSyncReason reason) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->recorder.close(m_impl->lastError);
    switch (reason) {
    case GSSyncReason::LocalToHost:
    case GSSyncReason::DebugReadback:
    case GSSyncReason::Reset:
        m_impl->targets.resolveAll(m_impl->lastError);
        break;
    case GSSyncReason::Finish:
        // Nothing more is coming for a while, so the GPU can start on it.
        m_impl->stream.play(m_impl->lastError);
        break;
    case GSSyncReason::Presentation:
    default:
        break;
    }
}

PresentationFrame SdlGpuBackend::Present(const GSPresentationRequest &request) {
    return DisplayPreparedPresentation(PreparePresentation(request));
}

GSPresentationTicket SdlGpuBackend::StartHostWork() {
    auto work = std::make_shared<Impl::StartedWork>(m_impl->presentationPool->device);
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->recorder.close(m_impl->lastError);
    m_impl->stream.play(m_impl->lastError, &work->fence);
    return work;
}

GSPresentationTicket SdlGpuBackend::PreparePresentation(const GSPresentationRequest &request) {
    auto prepared = m_impl->leasePresentation();
    prepared->sourceVsyncTick = request.vsyncTick;
    auto &slot = prepared->pool->slots[prepared->slot];
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->retirePresentationFences(slot);
    if (!m_impl->owner)
        m_impl->reportStats();
    m_impl->lastError.clear();
    m_impl->applyRequestedScale();
    m_impl->prepareFrame(request, slot, *prepared);
    if (!m_impl->lastError.empty())
        throw std::runtime_error(m_impl->lastError);
    return prepared;
}

PresentationFrame SdlGpuBackend::DisplayPreparedPresentation(const GSPresentationTicket &ticket) {
    const auto *prepared = dynamic_cast<const Impl::PreparedFrame *>(ticket.get());
    if (!prepared || prepared->pool != m_impl->presentationPool)
        throw std::invalid_argument("SDL GPU presentation ticket belongs to another backend");
    return (m_impl->owner ? *m_impl->owner : *m_impl).display(*prepared);
}

void SdlGpuBackend::CancelPreparedPresentations() noexcept {
    std::lock_guard lock(m_impl->presentationPool->mutex);
    m_impl->presentationPool->closing = true;
    m_impl->presentationPool->available.notify_all();
}

bool SdlGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->device.valid() || !m_impl->vram.attached() || context.frame.fbw == 0u ||
        !gsIsColorFramePsm(context.frame.psm))
        return false;
    return m_impl->recorder.clear(context, rgba, m_impl->lastError);
}

uint32_t SdlGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->transfer.consumeLocalToHost(dst, maxBytes);
}

uint32_t SdlGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw,
                                 uint32_t x, uint32_t y) const {
    std::lock_guard lock(m_impl->mutex);
    m_impl->recorder.close(m_impl->lastError);
    m_impl->makeReadable(base, bw, psm, {x, y, x + 1u, y + 1u});
    return m_impl->vram.read(psm, base, bw, x, y);
}

void SdlGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw,
                              uint32_t x, uint32_t y, uint32_t value) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->recorder.close(m_impl->lastError);
    m_impl->vram.write(psm, base, bw, x, y, value);
    m_impl->targets.hostWrite(base, bw, psm, {x, y, x + 1u, y + 1u});
}

void SdlGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const {
    std::lock_guard lock(m_impl->mutex);
    m_impl->recorder.close(m_impl->lastError);
    m_impl->targets.resolveAll(m_impl->lastError);
    out.assign(m_impl->vram.data(), m_impl->vram.data() + m_impl->vram.size());
}

GSTransferSnapshot SdlGpuBackend::GetTransferSnapshot() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->transfer.snapshot();
}

void SdlGpuBackend::setCompletedRenderCounter(CompletedRenderCounter counter) {
    m_impl->completedRenderCounter = counter;
    m_impl->titleSampleStart = {};
    m_impl->titlePresents = m_impl->titleActiveFrames = 0u;
}

void SdlGpuBackend::setResolutionScale(uint32_t scale) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->changeScale(scale);
}

uint32_t SdlGpuBackend::resolutionScale() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->targets.scale();
}

void SdlGpuBackend::requestResolutionScale(uint32_t scale) {
    m_impl->requestedScale.store(std::clamp<uint32_t>(scale, 1u, 8u), std::memory_order_release);
}

uint32_t SdlGpuBackend::activeResolutionScale() const {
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

double SdlGpuBackend::displayRefreshRate() const {
    const SDL_DisplayMode *mode =
        m_impl->window ? SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(m_impl->window)) : nullptr;
    if (!mode)
        return 0.0;
    // The fraction tells 59.94 Hz from 60.
    return mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0
               ? double(mode->refresh_rate_numerator) / mode->refresh_rate_denominator
               : mode->refresh_rate;
}

void SdlGpuBackend::expectPicture(std::chrono::steady_clock::time_point due) {
    if (m_impl->device.valid())
        m_impl->device.queue().expectPicture(due);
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
    return m_impl->collectStats();
}

void SdlGpuBackend::resetStats() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->stats = {};
    m_impl->stream.resetStats();
    m_impl->targets.resetStats();
    m_impl->textures.resetStats();
}

std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        error = std::string("SDL_InitSubSystem(video): ") + SDL_GetError();
        return nullptr;
    }
    auto backend = std::make_unique<SdlGpuBackend>();
    if (!backend->m_impl->device.create(error))
        return nullptr;
    return backend;
}

std::unique_ptr<SdlGpuBackend> SdlGpuBackend::createCompanion() {
    Impl *const owner = m_impl->owner ? m_impl->owner : m_impl.get();
    std::unique_ptr<SdlGpuBackend> companion(
        new SdlGpuBackend(std::make_unique<Impl>(m_impl->sharedDevice, owner)));
    companion->setResolutionScale(owner->activeScale.load(std::memory_order_acquire));
    return companion;
}

} // namespace dq8::gfx
