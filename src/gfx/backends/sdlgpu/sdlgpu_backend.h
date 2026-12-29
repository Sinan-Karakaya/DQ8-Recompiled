// SDL3 GPU implementation of ps2xRuntime's GSRasterBackend.
//
// Draws through the host graphics pipeline into render targets held as GPU
// textures at a configurable resolution scale, with GS local memory as the
// backing store rather than the drawing destination.
#pragma once

#include "runtime/gs/gs_backend.h"
#include "gfx/backends/sdlgpu/sdlgpu_stats.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace dq8::gfx {

class SdlPadInput;

class SdlGpuBackend final : public GSRasterBackend {
public:
    SdlGpuBackend();
    ~SdlGpuBackend() override;

    SdlGpuBackend(const SdlGpuBackend &) = delete;
    SdlGpuBackend &operator=(const SdlGpuBackend &) = delete;

    // A second GS on the same device, with local memory, targets and pictures
    // of its own; those go to this backend's window, at its scale and options.
    // Destroy it before this one, on the thread that opened the window.
    std::unique_ptr<SdlGpuBackend> createCompanion();

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void SubmitRun(const GSPrimitiveRun &run) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    GSPresentationTicket StartHostWork() override;
    bool SupportsPreparedPresentation() const override { return true; }
    GSPresentationTicket PreparePresentation(const GSPresentationRequest &request) override;
    PresentationFrame DisplayPreparedPresentation(const GSPresentationTicket &ticket) override;
    void CancelPreparedPresentations() noexcept override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // Internal render resolution, as a multiple of the GS's own. Changing it
    // discards every render target, so it is set once at startup in practice.
    void setResolutionScale(uint32_t scale);
    uint32_t resolutionScale() const;
    // A change while the game runs: the next PreparePresentation, which is
    // ordered with the GS work, resolves the targets and rebuilds them.
    void requestResolutionScale(uint32_t scale);
    // The scale in use; any thread, without the backend lock.
    uint32_t activeResolutionScale() const;

    // Opens a window and claims it for the GPU device. Present() then composes
    // straight into the swapchain and reports BackendNative, so the frame never
    // makes a round trip through host memory.
    bool openWindow(const char *title, uint32_t width, uint32_t height, std::string &error);
    bool hasWindow() const;
    // Install before execution. The callback reads a thread-safe game counter.
    using CompletedRenderCounter = uint64_t (*)();
    void setCompletedRenderCounter(CompletedRenderCounter counter);
    // The game's Screen Size option for SdlGpuAspect::Auto, read on the
    // presenting thread: 1 for 16:9, 0 for 4:3, -1 unknown.
    using GameWidescreenQuery = int (*)();
    void setGameWidescreenQuery(GameWidescreenQuery query);
    int gameWidescreen() const;
    // Pumps SDL events into the overlay and the pad, and redraws the overlay
    // over the last frame while the game shows none. Returns false when the
    // window wants to close.
    bool pumpEvents();
    // Host keyboard/gamepad state in the runtime's pad encoding, sampled by
    // pumpEvents. Only meaningful when this backend owns the window.
    void hostPadState(uint32_t &held, uint32_t &pressed, uint32_t &sticks) const;

    // The rest belongs to the thread that opened the window. The overlay must
    // outlive its installation; install null before destroying it.
    void setOverlay(SdlGpuOverlay *overlay);
    void setDisplayOptions(const SdlGpuDisplayOptions &options);
    const SdlGpuDisplayOptions &displayOptions() const;
    // False when the window cannot present in that mode; VSync is used instead.
    bool supportsPresentMode(SDL_GPUPresentMode mode) const;
    SDL_Window *window() const;
    SDL_GPUDevice *gpuDevice() const;
    SDL_GPUTextureFormat windowTextureFormat() const;
    // Of the display the window is on, in Hz; 0 when it is unknown.
    double displayRefreshRate() const;
    // When the next picture will be shown, for drawing to leave the GPU to it;
    // none for a time long past. From any thread.
    void expectPicture(std::chrono::steady_clock::time_point due);
    SdlPadInput &padInput();
    // Where the game picture was drawn at the last frame, in window pixels.
    SdlGpuRect displayRect() const;
    // Delivers the next frame shown: the game picture as displayed, or the
    // whole window with the overlay.
    void requestCapture(bool withOverlay, SdlGpuCaptureCallback done);

    bool deviceReady() const;
    std::string driverName() const;
    // SDL's video backend -- "wayland", "x11", "offscreen".
    std::string videoDriverName() const;
    std::string lastError() const;
    SdlGpuStats stats() const;
    void resetStats();

private:
    friend std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error);

    struct Impl;
    explicit SdlGpuBackend(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};

// Returns null and fills `error` when SDL cannot create a GPU device.
std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error);

} // namespace dq8::gfx
