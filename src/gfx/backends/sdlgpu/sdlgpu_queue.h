// The way of all drawing to the GPU, for every pipeline that shares a device.
// It goes as SdlGpuWorkload has room for it, and the threads wait until then.
// The window's own command buffers do not come this way.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_workload.h"

#include <SDL3/SDL_gpu.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>

namespace dq8::gfx {

// Released with its last holder, which the device has to outlive.
using SdlGpuFence = std::shared_ptr<SDL_GPUFence>;

class SdlGpuQueue {
public:
    explicit SdlGpuQueue(SDL_GPUDevice *device);
    // Waits for all it was given.
    ~SdlGpuQueue();

    SdlGpuQueue(const SdlGpuQueue &) = delete;
    SdlGpuQueue &operator=(const SdlGpuQueue &) = delete;

    // The most passes to put into the next command buffer.
    uint32_t portion() const { return m_portion.load(std::memory_order_relaxed); }

    // Hands over a command buffer of this thread once there is room for it.
    // Null if SDL fails.
    SdlGpuFence submit(SDL_GPUCommandBuffer *commands, uint32_t passes, SdlGpuWork work);

    // When the window's next picture is due; none for a time long past.
    void expectPicture(SdlGpuWorkload::Time due) { m_picture.store(due, std::memory_order_relaxed); }

    bool done(const SdlGpuFence &fence) const;
    // SDL's own wait keeps a core busy on Metal.
    bool wait(const SdlGpuFence &fence) const;

private:
    SDL_GPUDevice *const m_device;
    const bool m_polls;
    std::atomic<uint32_t> m_portion{SdlGpuWorkload().portion()};
    std::atomic<SdlGpuWorkload::Time> m_picture{};

    std::mutex m_mutex; // these two, which go together
    SdlGpuWorkload m_workload;
    std::deque<SdlGpuFence> m_fences;
};

} // namespace dq8::gfx
