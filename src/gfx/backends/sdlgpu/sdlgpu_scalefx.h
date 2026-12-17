// ScaleFX for the SDL GPU backend: a pixel-art edge filter run as four render
// passes over a texture-cache texture (see shaders/gs_scalefx.frag). The
// result is 2*height texels high and of the source's width: the source itself
// on top, and under it one label per texel. The labels are what the sampling
// shader decodes into the 3x3 pattern of each texel.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"

#include <SDL3/SDL_gpu.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dq8::gfx {

class SdlGpuScaleFx {
public:
    // Passes are cached per source texture, up to this many sources; the
    // least recently used one is dropped when another is needed.
    static constexpr std::size_t kMaxEntries = 64u;

    explicit SdlGpuScaleFx(SdlGpuDevice &device);
    ~SdlGpuScaleFx();

    SdlGpuScaleFx(const SdlGpuScaleFx &) = delete;
    SdlGpuScaleFx &operator=(const SdlGpuScaleFx &) = delete;

    // True when prepare() must record passes for this source, serial and
    // alpha mode. `serial` is the texture cache's lastSerial() for the source:
    // it changes whenever the texels change, so a re-sent identical texture
    // keeps its result.
    bool needsRender(SDL_GPUTexture *source, uint64_t serial, bool useAlpha) const;

    // Records the passes into `commands` and returns the 2*height x width
    // texture (R8G8B8A8_UNORM): the source on top, the labels below. When the
    // source, serial and alpha mode match the last result, nothing is recorded
    // and that texture is returned. `useAlpha` takes texel alpha into account
    // as the TEXA convention (128 is opaque); without it every texel is opaque.
    // Returns nullptr and sets `error` on failure. The caller submits
    // `commands`.
    //
    // Contract for callers: the returned texture is rewritten by each new
    // (non-cached) call for the same source, so sample it before the next
    // prepare() for that source. Intermediate passes are shared by all
    // sources. If `commands` is cancelled, call release(), since the cache may
    // then describe passes that never ran. Call release() before the
    // SdlGpuDevice is destroyed. A pipeline or texture creation failure is
    // remembered: later calls return nullptr without retrying until release()
    // is called.
    SDL_GPUTexture *prepare(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, uint32_t width,
                            uint32_t height, uint64_t serial, bool useAlpha, std::string &error);

    // Frees the pipelines, textures and cached results. Safe to call more than once.
    void release();

    // Render passes recorded since construction, for tests of the cache. Each
    // prepare() that records adds four.
    uint64_t passesRecorded() const { return m_passesRecorded; }

private:
    struct Entry {
        SDL_GPUTexture *source = nullptr;
        bool useAlpha = false;
        // The serial the output was built from; valid is false when the last
        // recording did not complete.
        uint64_t serial = 0u;
        bool valid = false;
        uint32_t width = 0u;
        uint32_t height = 0u;
        SDL_GPUTexture *output = nullptr; // width x 2*height, R8G8B8A8_UNORM
        uint64_t lastUsed = 0u;
    };

    // Index into m_entries, or m_entries.size() when there is none.
    std::size_t find(SDL_GPUTexture *source, bool useAlpha) const;
    void releaseEntry(Entry &entry);
    void releaseIntermediates();
    bool ensurePipelines(std::string &error);
    bool ensureIntermediates(uint32_t width, uint32_t height, std::string &error);
    bool recordPass(SDL_GPUCommandBuffer *commands, SDL_GPUGraphicsPipeline *pipeline,
                    SDL_GPUTexture *first, SDL_GPUTexture *second, SDL_GPUTexture *target,
                    uint32_t targetWidth, uint32_t targetHeight, uint32_t pass, uint32_t width,
                    uint32_t height, bool useAlpha, std::string &error);

    SdlGpuDevice &m_device;
    // Passes 0 and 1 write RGBA16F, passes 2 and 3 write RGBA8.
    SDL_GPUGraphicsPipeline *m_pipelineFloat = nullptr;
    SDL_GPUGraphicsPipeline *m_pipelineUnorm = nullptr;
    SDL_GPUTexture *m_metric = nullptr;   // RGBA16F, width x height
    SDL_GPUTexture *m_strength = nullptr; // RGBA16F, width x height
    SDL_GPUTexture *m_junction = nullptr; // RGBA8, width x height
    uint32_t m_width = 0u;
    uint32_t m_height = 0u;
    std::vector<Entry> m_entries;
    uint64_t m_clock = 0u;
    bool m_failed = false; // set by a creation failure, cleared by release()
    uint64_t m_passesRecorded = 0u;
};

} // namespace dq8::gfx
