// Video enhancement for the SDL GPU backend: a deblock pass, then FSR 1 (EASU
// at 2x and RCAS). The result is a texture twice the source size that the
// caller samples in place of the raw video frame.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"

#include <SDL3/SDL_gpu.h>

#include <cstdint>
#include <string>

namespace dq8::gfx {

class SdlGpuVideoEnhancer {
public:
    explicit SdlGpuVideoEnhancer(SdlGpuDevice &device);
    ~SdlGpuVideoEnhancer();

    SdlGpuVideoEnhancer(const SdlGpuVideoEnhancer &) = delete;
    SdlGpuVideoEnhancer &operator=(const SdlGpuVideoEnhancer &) = delete;

    // True when enhance() must reallocate its textures for these sizes.
    bool wouldRecreate(uint32_t texW, uint32_t texH, uint32_t frameW, uint32_t frameH) const;

    // Records the passes into `commands` and returns the 2x result, which is
    // 2*texW x 2*texH (R8G8B8A8_UNORM). The frame is the top-left frameW x
    // frameH of `source`; outside it the result repeats the frame's edge.
    // When `source` and `generation` match the previous call, nothing is
    // recorded and the previous result is returned. Returns nullptr and sets
    // `error` on failure. The caller submits `commands`.
    //
    // Contract for callers: the returned texture is one shared object that is
    // rewritten by each new (non-cached) call, so sample it before the next
    // enhance(). If `commands` is cancelled, call release(), since the cache
    // may then describe passes that never ran. Call release() before the
    // SdlGpuDevice is destroyed; it frees GPU objects that need the device.
    // A pipeline or texture creation failure is remembered: later calls return
    // nullptr without retrying until release() is called.
    SDL_GPUTexture *enhance(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, uint32_t texW,
                            uint32_t texH, uint32_t frameW, uint32_t frameH, uint64_t generation,
                            std::string &error);

    // Frees the pipeline and textures. Safe to call more than once.
    void release();

    // Render passes recorded since construction, for tests of the cache.
    uint64_t passesRecorded() const { return m_passesRecorded; }

private:
    void releaseTextures();
    bool ensurePipeline(std::string &error);
    bool ensureTextures(uint32_t texW, uint32_t texH, uint32_t frameW, uint32_t frameH,
                        std::string &error);
    bool recordPass(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, SDL_GPUTexture *target,
                    uint32_t targetWidth, uint32_t targetHeight, uint32_t pass, uint32_t frameW,
                    uint32_t frameH, std::string &error);

    SdlGpuDevice &m_device;
    SDL_GPUGraphicsPipeline *m_pipeline = nullptr;
    SDL_GPUTexture *m_deblock = nullptr; // frameW x frameH
    SDL_GPUTexture *m_upscale = nullptr; // 2*frameW x 2*frameH
    SDL_GPUTexture *m_output = nullptr;  // 2*texW x 2*texH
    uint32_t m_texW = 0u;
    uint32_t m_texH = 0u;
    uint32_t m_frameW = 0u;
    uint32_t m_frameH = 0u;
    SDL_GPUTexture *m_lastSource = nullptr;
    uint64_t m_lastGeneration = 0u;
    bool m_hasResult = false;
    bool m_failed = false; // set by a creation failure, cleared by release()
    uint64_t m_passesRecorded = 0u;
};

} // namespace dq8::gfx
