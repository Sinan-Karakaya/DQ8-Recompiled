// Checks SdlGpuScaleFx: the source is kept on top of the 2x-high result, flat
// areas get zero labels, an edge between close colours gets labels, and the
// result cache: the same serial records nothing, a new serial or alpha mode
// records the four passes again.
// Exits 77 (skipped) when no GPU device is available.
#include "gfx/backends/sdlgpu/sdlgpu_scalefx.h"

#include <SDL3/SDL.h>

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
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = image.width;
    info.height = image.height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    resources.source = SDL_CreateGPUTexture(gpu, &info);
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

bool fail(const char *name, const char *what) {
    std::fprintf(stderr, "FAIL %s: %s\n", name, what);
    return false;
}

// Uploads `source`, runs ScaleFX once on a fresh object and downloads the
// 2x-high result (the source on top, the labels below).
bool scalefxOnce(SdlGpuDevice &device, const char *name, const Image &source, uint64_t serial,
                 bool useAlpha, Image &result) {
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
    SdlGpuScaleFx scalefx(device);
    std::string error;
    SDL_GPUTexture *output =
        scalefx.prepare(commands, resources.source, source.width, source.height, serial, useAlpha, error);
    if (!output) {
        std::fprintf(stderr, "FAIL %s: prepare: %s\n", name, error.c_str());
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        std::fprintf(stderr, "FAIL %s: SDL_SubmitGPUCommandBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    result.width = source.width;
    result.height = 2u * source.height;
    // downloadTexture submits its own command buffer after ours and waits on it.
    if (!device.downloadTexture(output, result.width, result.height, result.pixels, error)) {
        std::fprintf(stderr, "FAIL %s: downloadTexture: %s\n", name, error.c_str());
        return false;
    }
    return true;
}

// The top half of the result is the source, unchanged (+-1 for rounding).
bool topIsSource(const Image &out, const Image &source, const char *name) {
    for (uint32_t y = 0; y < source.height; ++y)
        for (uint32_t x = 0; x < source.width; ++x)
            for (uint32_t c = 0; c < 4u; ++c)
                if (std::abs(int(out.at(x, y, c)) - int(source.at(x, y, c))) > 1)
                    return fail(name, "the top half differs from the source");
    return true;
}

// A flat colour has no edges, so every label is zero, and the top is the source.
bool checkSolidLabelsZero(SdlGpuDevice &device) {
    const char *name = "solid colour: labels zero, source on top";
    const Image source = solid(16, 8, 40, 160, 220);
    Image out;
    if (!scalefxOnce(device, name, source, 1u, false, out))
        return false;
    if (!topIsSource(out, source, name))
        return false;
    for (uint32_t y = source.height; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x)
            for (uint32_t c = 0; c < 4u; ++c)
                if (out.at(x, y, c) != 0u)
                    return fail(name, "a label is not zero in a flat area");
    std::printf("ok %s\n", name);
    return true;
}

// A diagonal step between two close greys (100 and 110) is an edge that
// ScaleFX interpolates, so some label must be set; the top stays the source.
bool checkDiagonalLabels(SdlGpuDevice &device) {
    const char *name = "diagonal edge of close greys gets labels";
    const Image source = grey(16, 16, [](uint32_t x, uint32_t y) { return uint8_t(x + y < 16 ? 100 : 110); });
    Image out;
    if (!scalefxOnce(device, name, source, 1u, false, out))
        return false;
    if (!topIsSource(out, source, name))
        return false;
    for (uint32_t y = source.height; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x)
            for (uint32_t c = 0; c < 4u; ++c)
                if (out.at(x, y, c) != 0u) {
                    std::printf("ok %s\n", name);
                    return true;
                }
    return fail(name, "no label is set on the edge");
}

// The same serial and alpha mode record nothing and return the same texture;
// a new serial, or the alpha mode on, records the four passes again.
bool checkSerialCache(SdlGpuDevice &device) {
    const char *name = "same serial records nothing; new serial records four passes";
    SDL_GPUDevice *gpu = device.handle();
    const Image source = solid(16, 8, 40, 160, 220);
    // Declared before the object, so the object is destroyed first.
    GpuResources resources;
    SdlGpuScaleFx scalefx(device);
    std::string error;

    SDL_GPUCommandBuffer *first = SDL_AcquireGPUCommandBuffer(gpu);
    if (!first || !uploadSource(gpu, first, source, resources, name)) {
        if (first)
            SDL_CancelGPUCommandBuffer(first);
        return false;
    }
    if (!scalefx.needsRender(resources.source, 1u, false)) {
        SDL_CancelGPUCommandBuffer(first);
        return fail(name, "needsRender is false before any result exists");
    }
    SDL_GPUTexture *out1 = scalefx.prepare(first, resources.source, 16, 8, 1u, false, error);
    if (!out1) {
        std::fprintf(stderr, "FAIL %s: prepare: %s\n", name, error.c_str());
        SDL_CancelGPUCommandBuffer(first);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(first))
        return fail(name, "submit of the first prepare failed");
    if (scalefx.passesRecorded() != 4u)
        return fail(name, "the first prepare did not record four passes");
    if (scalefx.needsRender(resources.source, 1u, false))
        return fail(name, "needsRender is true for the serial already rendered");

    SDL_GPUCommandBuffer *same = SDL_AcquireGPUCommandBuffer(gpu);
    if (!same)
        return fail(name, "SDL_AcquireGPUCommandBuffer failed");
    SDL_GPUTexture *out2 = scalefx.prepare(same, resources.source, 16, 8, 1u, false, error);
    const bool sameSubmitted = SDL_SubmitGPUCommandBuffer(same);
    if (!out2 || !sameSubmitted || out2 != out1 || scalefx.passesRecorded() != 4u)
        return fail(name, "the same serial recorded passes or returned another texture");

    SDL_GPUCommandBuffer *next = SDL_AcquireGPUCommandBuffer(gpu);
    if (!next)
        return fail(name, "SDL_AcquireGPUCommandBuffer failed");
    SDL_GPUTexture *out3 = scalefx.prepare(next, resources.source, 16, 8, 2u, false, error);
    const bool nextSubmitted = SDL_SubmitGPUCommandBuffer(next);
    if (!out3 || !nextSubmitted || scalefx.passesRecorded() != 8u)
        return fail(name, "a new serial did not record the four passes again");

    if (!scalefx.needsRender(resources.source, 2u, true))
        return fail(name, "the alpha mode shares the result of the other mode");
    SDL_GPUCommandBuffer *alpha = SDL_AcquireGPUCommandBuffer(gpu);
    if (!alpha)
        return fail(name, "SDL_AcquireGPUCommandBuffer failed");
    SDL_GPUTexture *out4 = scalefx.prepare(alpha, resources.source, 16, 8, 2u, true, error);
    const bool alphaSubmitted = SDL_SubmitGPUCommandBuffer(alpha);
    if (!out4 || !alphaSubmitted || scalefx.passesRecorded() != 12u)
        return fail(name, "the alpha mode did not record its own passes");

    std::printf("ok %s\n", name);
    return true;
}

bool run(SdlGpuDevice &device) {
    return checkSolidLabelsZero(device) && checkDiagonalLabels(device) && checkSerialCache(device);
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
