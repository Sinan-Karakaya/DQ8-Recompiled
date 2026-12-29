#include "gfx/backends/sdlgpu/sdlgpu_queue.h"

#include <chrono>
#include <string_view>
#include <thread>

namespace dq8::gfx {

using Clock = SdlGpuWorkload::Clock;

SdlGpuQueue::SdlGpuQueue(SDL_GPUDevice *device)
    : m_device(device), m_polls(std::string_view(SDL_GetGPUDeviceDriver(device)) == "metal") {}

// With Vulkan, SDL puts a fence it gets back to use again at once, also while
// the GPU is still to signal it. So none is let go of before it is done.
SdlGpuQueue::~SdlGpuQueue() {
    for (const SdlGpuFence &fence : m_fences)
        wait(fence);
}

SdlGpuFence SdlGpuQueue::submit(SDL_GPUCommandBuffer *commands, uint32_t passes, SdlGpuWork work) {
    std::unique_lock lock(m_mutex);
    while (!m_workload.hasRoom(passes, work, m_picture.load(std::memory_order_relaxed), Clock::now())) {
        const SdlGpuFence oldest = m_fences.front();
        lock.unlock();
        const bool seen = !done(oldest);
        if (seen)
            wait(oldest);
        const auto now = Clock::now();
        lock.lock();
        // Another thread may have waited for it too.
        if (m_fences.empty() || m_fences.front() != oldest)
            continue;
        m_fences.pop_front();
        m_workload.finish(now, seen);
        m_portion.store(m_workload.portion(), std::memory_order_relaxed);
    }
    SDL_GPUFence *const submitted = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!submitted)
        return nullptr;
    const SdlGpuFence fence(submitted,
                            [device = m_device](SDL_GPUFence *last) { SDL_ReleaseGPUFence(device, last); });
    m_fences.push_back(fence);
    m_workload.add(passes, Clock::now());
    return fence;
}

bool SdlGpuQueue::done(const SdlGpuFence &fence) const {
    return SDL_QueryGPUFence(m_device, fence.get());
}

bool SdlGpuQueue::wait(const SdlGpuFence &fence) const {
    if (!m_polls) {
        SDL_GPUFence *const only = fence.get();
        return SDL_WaitForGPUFences(m_device, true, &only, 1u);
    }
    while (!done(fence))
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    return true;
}

} // namespace dq8::gfx
