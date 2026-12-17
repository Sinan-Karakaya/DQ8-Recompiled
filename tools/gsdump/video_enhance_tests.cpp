// Checks SdlGpuVideoEnhancer: the deblock and FSR 1 2x result on small frames
// with known edges, the area outside the frame, and the output cache.
// Exits 77 (skipped) when no GPU device is available.
#include "gfx/backends/sdlgpu/sdlgpu_video.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace dq8::gfx;

namespace {

// RGBA8, row-major.
struct Image {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;

    uint8_t at(uint32_t x, uint32_t y, uint32_t c = 0) const {
        return pixels[(size_t(y) * width + x) * 4u + c];
    }
};

// Grey image, R = G = B = value(x, y), A = 255.
Image grey(uint32_t width, uint32_t height, const std::function<uint8_t(uint32_t, uint32_t)> &value) {
    Image image{width, height, std::vector<uint8_t>(size_t(width) * height * 4u, 255u)};
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t v = value(x, y);
            uint8_t *texel = &image.pixels[(size_t(y) * width + x) * 4u];
            texel[0] = texel[1] = texel[2] = v;
        }
    return image;
}

Image solid(uint32_t width, uint32_t height, uint8_t r, uint8_t g, uint8_t b) {
    Image image{width, height, std::vector<uint8_t>(size_t(width) * height * 4u, 255u)};
    for (size_t i = 0; i < size_t(width) * height; ++i) {
        image.pixels[i * 4u + 0u] = r;
        image.pixels[i * 4u + 1u] = g;
        image.pixels[i * 4u + 2u] = b;
    }
    return image;
}

SDL_GPUTexture *createTexture(SDL_GPUDevice *device, uint32_t width, uint32_t height,
                              SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = usage;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    return SDL_CreateGPUTexture(device, &info);
}

// Releases whatever was created, on every return path.
struct GpuResources {
    SDL_GPUDevice *device = nullptr;
    SDL_GPUTexture *source = nullptr;
    SDL_GPUTransferBuffer *upload = nullptr;

    ~GpuResources() {
        if (upload)
            SDL_ReleaseGPUTransferBuffer(device, upload);
        if (source)
            SDL_ReleaseGPUTexture(device, source);
    }
};

// Records the upload of `image` into `commands` (a copy pass of its own).
bool uploadSource(SDL_GPUDevice *gpu, SDL_GPUCommandBuffer *commands, const Image &image,
                  GpuResources &resources, const char *name) {
    resources.device = gpu;
    resources.source = createTexture(gpu, image.width, image.height, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (!resources.source) {
        std::fprintf(stderr, "FAIL %s: SDL_CreateGPUTexture: %s\n", name, SDL_GetError());
        return false;
    }
    SDL_GPUTransferBufferCreateInfo uploadInfo{};
    uploadInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    uploadInfo.size = static_cast<uint32_t>(image.pixels.size());
    resources.upload = SDL_CreateGPUTransferBuffer(gpu, &uploadInfo);
    if (!resources.upload) {
        std::fprintf(stderr, "FAIL %s: SDL_CreateGPUTransferBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    void *mapped = SDL_MapGPUTransferBuffer(gpu, resources.upload, false);
    if (!mapped) {
        std::fprintf(stderr, "FAIL %s: SDL_MapGPUTransferBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    std::memcpy(mapped, image.pixels.data(), image.pixels.size());
    SDL_UnmapGPUTransferBuffer(gpu, resources.upload);

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        std::fprintf(stderr, "FAIL %s: SDL_BeginGPUCopyPass: %s\n", name, SDL_GetError());
        return false;
    }
    SDL_GPUTextureTransferInfo from{};
    from.transfer_buffer = resources.upload;
    from.pixels_per_row = image.width;
    from.rows_per_layer = image.height;
    SDL_GPUTextureRegion to{};
    to.texture = resources.source;
    to.w = image.width;
    to.h = image.height;
    to.d = 1u;
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    return true;
}

// Uploads `source`, runs the enhancer once on it with the frame at the
// top-left frameW x frameH, and downloads the 2x result.
bool enhanceOnce(SdlGpuDevice &device, const char *name, const Image &source, uint32_t frameW,
                 uint32_t frameH, Image &result) {
    SDL_GPUDevice *gpu = device.handle();
    GpuResources resources;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
    if (!commands) {
        std::fprintf(stderr, "FAIL %s: SDL_AcquireGPUCommandBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    if (!uploadSource(gpu, commands, source, resources, name)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    // Declared after `resources`, so it is destroyed before the source texture.
    SdlGpuVideoEnhancer enhancer(device);
    std::string error;
    SDL_GPUTexture *output = enhancer.enhance(commands, resources.source, source.width, source.height,
                                              frameW, frameH, 1u, error);
    if (!output) {
        std::fprintf(stderr, "FAIL %s: enhance: %s\n", name, error.c_str());
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        std::fprintf(stderr, "FAIL %s: SDL_SubmitGPUCommandBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    result.width = 2u * source.width;
    result.height = 2u * source.height;
    // downloadTexture submits its own command buffer after ours and waits on it.
    if (!device.downloadTexture(output, result.width, result.height, result.pixels, error)) {
        std::fprintf(stderr, "FAIL %s: downloadTexture: %s\n", name, error.c_str());
        return false;
    }
    return true;
}

bool fail(const char *name, const char *what) {
    std::fprintf(stderr, "FAIL %s: %s\n", name, what);
    return false;
}

// A flat colour stays the same colour (+-1) through every pass.
bool checkSolid(SdlGpuDevice &device) {
    const char *name = "solid colour unchanged";
    Image out;
    if (!enhanceOnce(device, name, solid(32, 16, 40, 160, 220), 32, 16, out))
        return false;
    const uint8_t expected[3] = {40, 160, 220};
    for (uint32_t y = 0; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x)
            for (uint32_t c = 0; c < 3u; ++c)
                if (std::abs(int(out.at(x, y, c)) - int(expected[c])) > 1)
                    return fail(name, "pixel differs from the source colour");
    std::printf("ok %s\n", name);
    return true;
}

// A 100|110 step at x=8 is smoothed: neighbouring output pixels differ by
// less than 10. Without the deblock the FSR passes keep the step at 10 or more.
bool checkStepSmoothed(SdlGpuDevice &device) {
    const char *name = "100|110 step at x=8 smoothed";
    Image out;
    const Image source = grey(16, 4, [](uint32_t x, uint32_t) { return uint8_t(x < 8 ? 100 : 110); });
    if (!enhanceOnce(device, name, source, 16, 4, out))
        return false;
    for (uint32_t y = 0; y < out.height; ++y)
        for (uint32_t x = 0; x + 1 < out.width; ++x)
            if (std::abs(int(out.at(x + 1, y)) - int(out.at(x, y))) >= 10) {
                std::fprintf(stderr, "FAIL %s: neighbours %u and %u on row %u differ by %d\n", name,
                             x, x + 1, y, std::abs(int(out.at(x + 1, y)) - int(out.at(x, y))));
                return false;
            }
    std::printf("ok %s\n", name);
    return true;
}

// A 0|255 edge at x=16, a block boundary: the deblock must leave it alone.
// Without its strength threshold, texels 14..17 are blurred over 2x pixels
// 28..35, so 2x pixels 30 (dark side) and 33 (light side) are no longer full.
bool checkEdgePreserved(SdlGpuDevice &device) {
    const char *name = "0|255 edge at x=16 preserved";
    Image out;
    const Image source = grey(32, 4, [](uint32_t x, uint32_t) { return uint8_t(x < 16 ? 0 : 255); });
    if (!enhanceOnce(device, name, source, 32, 4, out))
        return false;
    for (uint32_t y = 0; y < out.height; ++y) {
        if (!(out.at(31, y) < 128))
            return fail(name, "pixel 31 is not dark");
        if (!(out.at(32, y) > 128))
            return fail(name, "pixel 32 is not light");
        if (!(out.at(30, y) <= 16))
            return fail(name, "pixel 30 is not black");
        if (!(out.at(33, y) >= 240))
            return fail(name, "pixel 33 is not white");
    }
    std::printf("ok %s\n", name);
    return true;
}

// The 2x result outside the frame repeats the frame's edge. The source is
// filled with 255 outside the frame, which must not reach the output.
bool checkOutsideFrameRepeatsEdge(SdlGpuDevice &device) {
    const char *name = "area outside the frame repeats its edge";
    constexpr uint32_t kFrameW = 40;
    constexpr uint32_t kFrameH = 24;
    Image out;
    const Image source = grey(64, 64, [](uint32_t x, uint32_t y) {
        return uint8_t(x < kFrameW && y < kFrameH ? 40 + 2 * x + 2 * y : 255);
    });
    if (!enhanceOnce(device, name, source, kFrameW, kFrameH, out))
        return false;
    const uint32_t frameW2 = 2u * kFrameW;
    const uint32_t frameH2 = 2u * kFrameH;
    for (uint32_t y = 0; y < frameH2; ++y)
        for (uint32_t x = 0; x < frameW2; ++x)
            if (out.at(x, y) > 200)
                return fail(name, "frame pixel shows the 255 filler outside the frame");
    for (uint32_t y = 0; y < frameH2; ++y)
        for (uint32_t x = frameW2; x < out.width; ++x)
            if (std::abs(int(out.at(x, y)) - int(out.at(frameW2 - 1, y))) > 1)
                return fail(name, "column right of the frame does not repeat its edge");
    for (uint32_t y = frameH2; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x) {
            const uint32_t sx = x < frameW2 ? x : frameW2 - 1;
            if (std::abs(int(out.at(x, y)) - int(out.at(sx, frameH2 - 1))) > 1)
                return fail(name, "row below the frame does not repeat its edge");
        }
    std::printf("ok %s\n", name);
    return true;
}

// The same source and generation record nothing and return the same texture;
// a new generation records the passes again.
bool checkCache(SdlGpuDevice &device) {
    const char *name = "same generation reuses the result";
    SDL_GPUDevice *gpu = device.handle();
    const Image source = grey(16, 8, [](uint32_t x, uint32_t) { return uint8_t(x * 10); });
    GpuResources resources;
    SdlGpuVideoEnhancer enhancer(device);
    if (!enhancer.wouldRecreate(16, 8, 16, 8))
        return fail(name, "wouldRecreate is false before any result exists");

    SDL_GPUCommandBuffer *first = SDL_AcquireGPUCommandBuffer(gpu);
    if (!first || !uploadSource(gpu, first, source, resources, name)) {
        if (first)
            SDL_CancelGPUCommandBuffer(first);
        return false;
    }
    std::string error;
    SDL_GPUTexture *out1 = enhancer.enhance(first, resources.source, 16, 8, 16, 8, 1u, error);
    if (!out1) {
        std::fprintf(stderr, "FAIL %s: enhance: %s\n", name, error.c_str());
        SDL_CancelGPUCommandBuffer(first);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(first))
        return fail(name, "submit of the first enhance failed");
    const uint64_t afterFirst = enhancer.passesRecorded();
    if (afterFirst != 3u)
        return fail(name, "the first enhance did not record three passes");
    if (enhancer.wouldRecreate(16, 8, 16, 8))
        return fail(name, "wouldRecreate is true for the same sizes");

    SDL_GPUCommandBuffer *same = SDL_AcquireGPUCommandBuffer(gpu);
    if (!same)
        return fail(name, "SDL_AcquireGPUCommandBuffer failed");
    SDL_GPUTexture *out2 = enhancer.enhance(same, resources.source, 16, 8, 16, 8, 1u, error);
    if (!SDL_SubmitGPUCommandBuffer(same) || out2 != out1 || enhancer.passesRecorded() != afterFirst)
        return fail(name, "same generation recorded passes or returned another texture");

    SDL_GPUCommandBuffer *next = SDL_AcquireGPUCommandBuffer(gpu);
    if (!next)
        return fail(name, "SDL_AcquireGPUCommandBuffer failed");
    SDL_GPUTexture *out3 = enhancer.enhance(next, resources.source, 16, 8, 16, 8, 2u, error);
    if (!out3 || !SDL_SubmitGPUCommandBuffer(next) || enhancer.passesRecorded() != afterFirst + 3u)
        return fail(name, "new generation did not record the passes again");

    std::printf("ok %s\n", name);
    return true;
}

// Like enhanceOnce, but on an enhancer and resources the caller keeps alive, so
// several calls can share one enhancer. `resources` must outlive the call's use
// of the cache, because the enhancer compares source pointers.
bool enhanceKept(SdlGpuDevice &device, SdlGpuVideoEnhancer &enhancer, GpuResources &resources,
                 const char *name, const Image &source, uint32_t frameW, uint32_t frameH,
                 uint64_t generation, Image &result) {
    SDL_GPUDevice *gpu = device.handle();
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
    if (!commands) {
        std::fprintf(stderr, "FAIL %s: SDL_AcquireGPUCommandBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    if (!uploadSource(gpu, commands, source, resources, name)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    std::string error;
    SDL_GPUTexture *output = enhancer.enhance(commands, resources.source, source.width, source.height,
                                              frameW, frameH, generation, error);
    if (!output) {
        std::fprintf(stderr, "FAIL %s: enhance: %s\n", name, error.c_str());
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        std::fprintf(stderr, "FAIL %s: SDL_SubmitGPUCommandBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    result.width = 2u * source.width;
    result.height = 2u * source.height;
    if (!device.downloadTexture(output, result.width, result.height, result.pixels, error)) {
        std::fprintf(stderr, "FAIL %s: downloadTexture: %s\n", name, error.c_str());
        return false;
    }
    return true;
}

// True when every pixel of `image` is the colour (r, g, b) within +-1.
bool isColour(const Image &image, uint8_t r, uint8_t g, uint8_t b) {
    const uint8_t expected[3] = {r, g, b};
    for (uint32_t y = 0; y < image.height; ++y)
        for (uint32_t x = 0; x < image.width; ++x)
            for (uint32_t c = 0; c < 3u; ++c)
                if (std::abs(int(image.at(x, y, c)) - int(expected[c])) > 1)
                    return false;
    return true;
}

// A 100|110 step at y=8 is smoothed on the vertical axis, as the x case is.
bool checkRowStepSmoothed(SdlGpuDevice &device) {
    const char *name = "100|110 step at y=8 smoothed";
    Image out;
    const Image source = grey(16, 16, [](uint32_t, uint32_t y) { return uint8_t(y < 8 ? 100 : 110); });
    if (!enhanceOnce(device, name, source, 16, 16, out))
        return false;
    for (uint32_t x = 0; x < out.width; ++x)
        for (uint32_t y = 0; y + 1 < out.height; ++y)
            if (std::abs(int(out.at(x, y + 1)) - int(out.at(x, y))) >= 10) {
                std::fprintf(stderr, "FAIL %s: rows %u and %u in column %u differ by %d\n", name,
                             y, y + 1, x, std::abs(int(out.at(x, y + 1)) - int(out.at(x, y))));
                return false;
            }
    std::printf("ok %s\n", name);
    return true;
}

// An 8-texel ramp of 30 levels per texel has no block edge inside the frame,
// so only EASU acts on it, and RCAS barely changes a linear ramp. EASU spreads
// each texel step over two 2x pixels, so neighbours differ by about 15.
// Nearest-neighbour output would step by 30 between texel pairs.
bool checkEasuInterpolates(SdlGpuDevice &device) {
    const char *name = "EASU interpolates between texels";
    Image out;
    const Image source = grey(8, 4, [](uint32_t x, uint32_t) { return uint8_t(10 + 30 * x); });
    if (!enhanceOnce(device, name, source, 8, 4, out))
        return false;
    for (uint32_t x = 2; x + 1 < 14; ++x) {
        const int step = std::abs(int(out.at(x + 1, 2)) - int(out.at(x, 2)));
        if (step > 20) {
            std::fprintf(stderr, "FAIL %s: 2x pixels %u and %u differ by %d\n", name, x, x + 1, step);
            return false;
        }
    }
    std::printf("ok %s\n", name);
    return true;
}

// RCAS overshoots a sharp 60|190 step: some pixel goes beyond both plateaus.
// A pass-through in place of RCAS leaves the output inside [60, 190].
bool checkRcasOvershoot(SdlGpuDevice &device) {
    const char *name = "RCAS overshoots a 60|190 step";
    Image out;
    const Image source = grey(16, 4, [](uint32_t x, uint32_t) { return uint8_t(x < 4 ? 60 : 190); });
    if (!enhanceOnce(device, name, source, 16, 4, out))
        return false;
    for (uint32_t y = 0; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x)
            if (out.at(x, y) < 60 || out.at(x, y) > 190) {
                std::printf("ok %s\n", name);
                return true;
            }
    return fail(name, "no pixel goes beyond the plateaus 60 and 190");
}

// Alpha goes through every pass. The frame has alpha 128 and the filler outside
// it has 255; the output keeps 128 inside, and outside it repeats the edge's 128.
bool checkAlphaPreserved(SdlGpuDevice &device) {
    const char *name = "alpha 128 kept in and outside the frame";
    Image out;
    Image source = solid(32, 16, 120, 120, 120);
    for (uint32_t y = 0; y < source.height; ++y)
        for (uint32_t x = 0; x < source.width; ++x)
            source.pixels[(size_t(y) * source.width + x) * 4u + 3u] = (x < 16 && y < 8) ? 128u : 255u;
    if (!enhanceOnce(device, name, source, 16, 8, out))
        return false;
    for (uint32_t y = 0; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x)
            if (std::abs(int(out.at(x, y, 3)) - 128) > 1) {
                std::fprintf(stderr, "FAIL %s: pixel %u,%u has alpha %d\n", name, x, y,
                             int(out.at(x, y, 3)));
                return false;
            }
    std::printf("ok %s\n", name);
    return true;
}

// A new source texture with the same generation must be recorded again.
bool checkCacheSourceChange(SdlGpuDevice &device) {
    const char *name = "new source with the same generation is recorded";
    const Image first = solid(16, 8, 200, 30, 30);
    const Image second = solid(16, 8, 30, 200, 30);
    // Declared before the enhancer, so the enhancer is destroyed first.
    GpuResources resourcesA;
    GpuResources resourcesB;
    SdlGpuVideoEnhancer enhancer(device);
    Image a;
    Image b;
    if (!enhanceKept(device, enhancer, resourcesA, name, first, 16, 8, 1u, a))
        return false;
    const uint64_t afterFirst = enhancer.passesRecorded();
    if (!enhanceKept(device, enhancer, resourcesB, name, second, 16, 8, 1u, b))
        return false;
    if (enhancer.passesRecorded() != afterFirst + 3u)
        return fail(name, "the passes were not recorded for the new source");
    if (!isColour(b, 30, 200, 30))
        return fail(name, "the result does not show the new source");
    std::printf("ok %s\n", name);
    return true;
}

// Changing the sizes recreates the textures; the new size then gives correct
// output and no further recreation is reported.
bool checkResize(SdlGpuDevice &device) {
    const char *name = "size change recreates and stays correct";
    GpuResources small;
    GpuResources big;
    SdlGpuVideoEnhancer enhancer(device);
    Image a;
    Image b;
    if (!enhanceKept(device, enhancer, small, name, solid(16, 8, 40, 160, 220), 16, 8, 1u, a))
        return false;
    if (!isColour(a, 40, 160, 220))
        return fail(name, "the small size gives the wrong colour");
    if (!enhancer.wouldRecreate(32, 16, 32, 16))
        return fail(name, "wouldRecreate is false for a new size");
    if (!enhanceKept(device, enhancer, big, name, solid(32, 16, 200, 90, 20), 32, 16, 2u, b))
        return false;
    if (b.width != 64u || b.height != 32u)
        return fail(name, "the resized result has the wrong dimensions");
    if (!isColour(b, 200, 90, 20))
        return fail(name, "the resized result has the wrong colour");
    if (enhancer.wouldRecreate(32, 16, 32, 16))
        return fail(name, "wouldRecreate is true after the resize");
    std::printf("ok %s\n", name);
    return true;
}

bool run(SdlGpuDevice &device) {
    return checkSolid(device) && checkStepSmoothed(device) && checkRowStepSmoothed(device) &&
           checkEdgePreserved(device) && checkOutsideFrameRepeatsEdge(device) &&
           checkEasuInterpolates(device) && checkRcasOvershoot(device) &&
           checkAlphaPreserved(device) && checkCache(device) && checkCacheSourceChange(device) &&
           checkResize(device);
}

} // namespace

int main(int, char **) {
    if (!SDL_Init(SDL_INIT_VIDEO))
        return 77;
    int result;
    {
        SdlGpuDevice device;
        std::string error;
        if (!device.create(error)) {
            std::fprintf(stderr, "SKIP: %s\n", error.c_str());
            return 77;
        }
        result = run(device) ? 0 : 1;
    }
    SDL_Quit();
    return result;
}
