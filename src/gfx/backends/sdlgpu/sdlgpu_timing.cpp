// DQ8_GFX_TIMING=1: how long each SDL GPU call takes, for finding where a
// driver spends the renderer's CPU time (the TrimUI Smart Pro's PowerVR:
// half the GS thread inside its libraries, no profiler on the device).
//
// The calls are intercepted at link time (-Wl,--wrap, see CMakeLists.txt),
// so the renderer's code is unchanged; with the variable unset each call
// costs one predictable branch. Every DQ8_GFX_TIMING_EVERY seconds (default
// 10) and at exit, stderr gets one "[gfx-timing]" line per call that ran:
// calls, total milliseconds, microseconds per call and bytes moved.

#include <SDL3/SDL_gpu.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace {

enum Call : int {
    kAcquireCommandBuffer, kSubmit, kSubmitAndFence, kWaitFences, kBeginRenderPass, kEndRenderPass,
    kBeginCopyPass, kEndCopyPass, kMap, kUnmap, kCreateTransferBuffer, kReleaseTransferBuffer,
    kCreateTexture, kReleaseTexture, kCreatePipeline, kUpload, kDownload, kCopyTexture, kDraw,
    kDrawIndexed, kBlit, kAcquireSwapchain, kUploadBuffer, kCreateBuffer, kCallCount
};

const char *const kNames[kCallCount] = {
    "AcquireCommandBuffer", "SubmitCommandBuffer", "SubmitAndAcquireFence", "WaitForFences",
    "BeginRenderPass", "EndRenderPass", "BeginCopyPass", "EndCopyPass", "MapTransferBuffer",
    "UnmapTransferBuffer", "CreateTransferBuffer", "ReleaseTransferBuffer", "CreateTexture",
    "ReleaseTexture", "CreateGraphicsPipeline", "UploadToTexture", "DownloadFromTexture",
    "CopyTextureToTexture", "DrawPrimitives", "DrawIndexedPrimitives", "BlitTexture",
    "AcquireSwapchainTexture", "UploadToBuffer", "CreateBuffer"};

struct Counter {
    std::atomic<uint64_t> calls{0}, nanos{0}, bytes{0};
};

Counter g_counters[kCallCount];
std::atomic<int64_t> g_lastReport{0};

bool enabled() {
    static const bool on = [] {
        const char *value = std::getenv("DQ8_GFX_TIMING");
        return value && *value && *value != '0';
    }();
    return on;
}

int64_t nowNanos() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void report(const char *when) {
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    uint64_t totalNanos = 0;
    for (const Counter &counter : g_counters)
        totalNanos += counter.nanos.load(std::memory_order_relaxed);
    std::fprintf(stderr, "[gfx-timing] %s: %.1f ms inside SDL GPU calls in all\n", when, totalNanos / 1e6);
    for (int i = 0; i < kCallCount; ++i) {
        const uint64_t calls = g_counters[i].calls.exchange(0);
        const uint64_t nanos = g_counters[i].nanos.exchange(0);
        const uint64_t bytes = g_counters[i].bytes.exchange(0);
        if (!calls)
            continue;
        std::fprintf(stderr, "[gfx-timing]   %-24s %8llu calls %9.1f ms %8.1f us/call%s",
                     kNames[i], static_cast<unsigned long long>(calls), nanos / 1e6,
                     nanos / 1e3 / calls, bytes ? "" : "\n");
        if (bytes)
            std::fprintf(stderr, " %9.1f MB\n", bytes / 1e6);
    }
}

void reportAtExit() {
    report("at exit");
}

struct Scope {
    Call call;
    int64_t start;
    uint64_t bytes;
    explicit Scope(Call c, uint64_t moved = 0) : call(c), start(enabled() ? nowNanos() : 0), bytes(moved) {}
    ~Scope() {
        if (!start)
            return;
        const int64_t end = nowNanos();
        Counter &counter = g_counters[call];
        counter.calls.fetch_add(1, std::memory_order_relaxed);
        counter.nanos.fetch_add(static_cast<uint64_t>(end - start), std::memory_order_relaxed);
        counter.bytes.fetch_add(bytes, std::memory_order_relaxed);
        static const int64_t every = [] {
            const char *value = std::getenv("DQ8_GFX_TIMING_EVERY");
            const long seconds = value ? std::strtol(value, nullptr, 10) : 10;
            std::atexit(reportAtExit);
            return static_cast<int64_t>(seconds > 0 ? seconds : 10) * 1000000000ll;
        }();
        int64_t last = g_lastReport.load(std::memory_order_relaxed);
        if (last == 0) {
            g_lastReport.compare_exchange_strong(last, end);
        } else if (end - last >= every && g_lastReport.compare_exchange_strong(last, end)) {
            report("last period");
        }
    }
};

uint64_t regionBytes(const SDL_GPUTextureRegion *region) {
    return region ? uint64_t(region->w) * region->h * (region->d ? region->d : 1u) * 4u : 0u;
}

} // namespace

extern "C" {

SDL_GPUCommandBuffer *__real_SDL_AcquireGPUCommandBuffer(SDL_GPUDevice *);
bool __real_SDL_SubmitGPUCommandBuffer(SDL_GPUCommandBuffer *);
SDL_GPUFence *__real_SDL_SubmitGPUCommandBufferAndAcquireFence(SDL_GPUCommandBuffer *);
bool __real_SDL_WaitForGPUFences(SDL_GPUDevice *, bool, SDL_GPUFence *const *, Uint32);
SDL_GPURenderPass *__real_SDL_BeginGPURenderPass(SDL_GPUCommandBuffer *, const SDL_GPUColorTargetInfo *, Uint32,
                                                 const SDL_GPUDepthStencilTargetInfo *);
void __real_SDL_EndGPURenderPass(SDL_GPURenderPass *);
SDL_GPUCopyPass *__real_SDL_BeginGPUCopyPass(SDL_GPUCommandBuffer *);
void __real_SDL_EndGPUCopyPass(SDL_GPUCopyPass *);
void *__real_SDL_MapGPUTransferBuffer(SDL_GPUDevice *, SDL_GPUTransferBuffer *, bool);
void __real_SDL_UnmapGPUTransferBuffer(SDL_GPUDevice *, SDL_GPUTransferBuffer *);
SDL_GPUTransferBuffer *__real_SDL_CreateGPUTransferBuffer(SDL_GPUDevice *, const SDL_GPUTransferBufferCreateInfo *);
void __real_SDL_ReleaseGPUTransferBuffer(SDL_GPUDevice *, SDL_GPUTransferBuffer *);
SDL_GPUTexture *__real_SDL_CreateGPUTexture(SDL_GPUDevice *, const SDL_GPUTextureCreateInfo *);
void __real_SDL_ReleaseGPUTexture(SDL_GPUDevice *, SDL_GPUTexture *);
SDL_GPUGraphicsPipeline *__real_SDL_CreateGPUGraphicsPipeline(SDL_GPUDevice *, const SDL_GPUGraphicsPipelineCreateInfo *);
void __real_SDL_UploadToGPUTexture(SDL_GPUCopyPass *, const SDL_GPUTextureTransferInfo *, const SDL_GPUTextureRegion *, bool);
void __real_SDL_DownloadFromGPUTexture(SDL_GPUCopyPass *, const SDL_GPUTextureRegion *, const SDL_GPUTextureTransferInfo *);
void __real_SDL_CopyGPUTextureToTexture(SDL_GPUCopyPass *, const SDL_GPUTextureLocation *, const SDL_GPUTextureLocation *,
                                        Uint32, Uint32, Uint32, bool);
void __real_SDL_DrawGPUPrimitives(SDL_GPURenderPass *, Uint32, Uint32, Uint32, Uint32);
void __real_SDL_DrawGPUIndexedPrimitives(SDL_GPURenderPass *, Uint32, Uint32, Uint32, Sint32, Uint32);
void __real_SDL_BlitGPUTexture(SDL_GPUCommandBuffer *, const SDL_GPUBlitInfo *);
bool __real_SDL_WaitAndAcquireGPUSwapchainTexture(SDL_GPUCommandBuffer *, SDL_Window *, SDL_GPUTexture **, Uint32 *, Uint32 *);
void __real_SDL_UploadToGPUBuffer(SDL_GPUCopyPass *, const SDL_GPUTransferBufferLocation *, const SDL_GPUBufferRegion *, bool);
SDL_GPUBuffer *__real_SDL_CreateGPUBuffer(SDL_GPUDevice *, const SDL_GPUBufferCreateInfo *);

SDL_GPUCommandBuffer *__wrap_SDL_AcquireGPUCommandBuffer(SDL_GPUDevice *d) {
    Scope s(kAcquireCommandBuffer); return __real_SDL_AcquireGPUCommandBuffer(d);
}
bool __wrap_SDL_SubmitGPUCommandBuffer(SDL_GPUCommandBuffer *c) {
    Scope s(kSubmit); return __real_SDL_SubmitGPUCommandBuffer(c);
}
SDL_GPUFence *__wrap_SDL_SubmitGPUCommandBufferAndAcquireFence(SDL_GPUCommandBuffer *c) {
    Scope s(kSubmitAndFence); return __real_SDL_SubmitGPUCommandBufferAndAcquireFence(c);
}
bool __wrap_SDL_WaitForGPUFences(SDL_GPUDevice *d, bool all, SDL_GPUFence *const *f, Uint32 n) {
    Scope s(kWaitFences); return __real_SDL_WaitForGPUFences(d, all, f, n);
}
SDL_GPURenderPass *__wrap_SDL_BeginGPURenderPass(SDL_GPUCommandBuffer *c, const SDL_GPUColorTargetInfo *t, Uint32 n,
                                                 const SDL_GPUDepthStencilTargetInfo *z) {
    Scope s(kBeginRenderPass); return __real_SDL_BeginGPURenderPass(c, t, n, z);
}
void __wrap_SDL_EndGPURenderPass(SDL_GPURenderPass *p) {
    Scope s(kEndRenderPass); __real_SDL_EndGPURenderPass(p);
}
SDL_GPUCopyPass *__wrap_SDL_BeginGPUCopyPass(SDL_GPUCommandBuffer *c) {
    Scope s(kBeginCopyPass); return __real_SDL_BeginGPUCopyPass(c);
}
void __wrap_SDL_EndGPUCopyPass(SDL_GPUCopyPass *p) {
    Scope s(kEndCopyPass); __real_SDL_EndGPUCopyPass(p);
}
void *__wrap_SDL_MapGPUTransferBuffer(SDL_GPUDevice *d, SDL_GPUTransferBuffer *b, bool cycle) {
    Scope s(kMap); return __real_SDL_MapGPUTransferBuffer(d, b, cycle);
}
void __wrap_SDL_UnmapGPUTransferBuffer(SDL_GPUDevice *d, SDL_GPUTransferBuffer *b) {
    Scope s(kUnmap); __real_SDL_UnmapGPUTransferBuffer(d, b);
}
SDL_GPUTransferBuffer *__wrap_SDL_CreateGPUTransferBuffer(SDL_GPUDevice *d, const SDL_GPUTransferBufferCreateInfo *i) {
    Scope s(kCreateTransferBuffer, i ? i->size : 0u); return __real_SDL_CreateGPUTransferBuffer(d, i);
}
void __wrap_SDL_ReleaseGPUTransferBuffer(SDL_GPUDevice *d, SDL_GPUTransferBuffer *b) {
    Scope s(kReleaseTransferBuffer); __real_SDL_ReleaseGPUTransferBuffer(d, b);
}
SDL_GPUTexture *__wrap_SDL_CreateGPUTexture(SDL_GPUDevice *d, const SDL_GPUTextureCreateInfo *i) {
    Scope s(kCreateTexture, i ? uint64_t(i->width) * i->height * 4u : 0u); return __real_SDL_CreateGPUTexture(d, i);
}
void __wrap_SDL_ReleaseGPUTexture(SDL_GPUDevice *d, SDL_GPUTexture *t) {
    Scope s(kReleaseTexture); __real_SDL_ReleaseGPUTexture(d, t);
}
SDL_GPUGraphicsPipeline *__wrap_SDL_CreateGPUGraphicsPipeline(SDL_GPUDevice *d, const SDL_GPUGraphicsPipelineCreateInfo *i) {
    Scope s(kCreatePipeline); return __real_SDL_CreateGPUGraphicsPipeline(d, i);
}
void __wrap_SDL_UploadToGPUTexture(SDL_GPUCopyPass *p, const SDL_GPUTextureTransferInfo *f, const SDL_GPUTextureRegion *t, bool cycle) {
    Scope s(kUpload, regionBytes(t)); __real_SDL_UploadToGPUTexture(p, f, t, cycle);
}
void __wrap_SDL_DownloadFromGPUTexture(SDL_GPUCopyPass *p, const SDL_GPUTextureRegion *f, const SDL_GPUTextureTransferInfo *t) {
    Scope s(kDownload, regionBytes(f)); __real_SDL_DownloadFromGPUTexture(p, f, t);
}
void __wrap_SDL_CopyGPUTextureToTexture(SDL_GPUCopyPass *p, const SDL_GPUTextureLocation *f, const SDL_GPUTextureLocation *t,
                                        Uint32 w, Uint32 h, Uint32 dd, bool cycle) {
    Scope s(kCopyTexture, uint64_t(w) * h * (dd ? dd : 1u) * 4u); __real_SDL_CopyGPUTextureToTexture(p, f, t, w, h, dd, cycle);
}
void __wrap_SDL_DrawGPUPrimitives(SDL_GPURenderPass *p, Uint32 v, Uint32 i, Uint32 fv, Uint32 fi) {
    Scope s(kDraw); __real_SDL_DrawGPUPrimitives(p, v, i, fv, fi);
}
void __wrap_SDL_DrawGPUIndexedPrimitives(SDL_GPURenderPass *p, Uint32 n, Uint32 i, Uint32 fi, Sint32 vo, Uint32 fin) {
    Scope s(kDrawIndexed); __real_SDL_DrawGPUIndexedPrimitives(p, n, i, fi, vo, fin);
}
void __wrap_SDL_BlitGPUTexture(SDL_GPUCommandBuffer *c, const SDL_GPUBlitInfo *i) {
    Scope s(kBlit); __real_SDL_BlitGPUTexture(c, i);
}
bool __wrap_SDL_WaitAndAcquireGPUSwapchainTexture(SDL_GPUCommandBuffer *c, SDL_Window *w, SDL_GPUTexture **t, Uint32 *tw, Uint32 *th) {
    Scope s(kAcquireSwapchain); return __real_SDL_WaitAndAcquireGPUSwapchainTexture(c, w, t, tw, th);
}
void __wrap_SDL_UploadToGPUBuffer(SDL_GPUCopyPass *p, const SDL_GPUTransferBufferLocation *f, const SDL_GPUBufferRegion *t, bool cycle) {
    Scope s(kUploadBuffer, t ? t->size : 0u); __real_SDL_UploadToGPUBuffer(p, f, t, cycle);
}
SDL_GPUBuffer *__wrap_SDL_CreateGPUBuffer(SDL_GPUDevice *d, const SDL_GPUBufferCreateInfo *i) {
    Scope s(kCreateBuffer); return __real_SDL_CreateGPUBuffer(d, i);
}

} // extern "C"
