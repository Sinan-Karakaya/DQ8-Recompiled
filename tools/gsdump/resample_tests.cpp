// Checks SdlGpuDevice::resampleArea (area-average reduction into the whole
// destination) against hand-computed results.
#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include <SDL3/SDL.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

using namespace dq8::gfx;

namespace {
constexpr int kTolerance = 1;

using Rgba = std::vector<uint8_t>;

// Row-major grey texels: R = G = B = value, A = 255.
Rgba grey(std::initializer_list<uint8_t> values) {
    Rgba out;
    out.reserve(values.size() * 4u);
    for (uint8_t value : values)
        out.insert(out.end(), {value, value, value, 255u});
    return out;
}

// `count` texels of one colour, A = 255.
Rgba solid(size_t count, uint8_t r, uint8_t g, uint8_t b) {
    Rgba out(count * 4u);
    for (size_t i = 0; i < count; ++i) {
        out[i * 4u + 0u] = r;
        out[i * 4u + 1u] = g;
        out[i * 4u + 2u] = b;
        out[i * 4u + 3u] = 255u;
    }
    return out;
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
    SDL_GPUTexture *destination = nullptr;
    SDL_GPUTransferBuffer *upload = nullptr;

    ~GpuResources() {
        if (upload)
            SDL_ReleaseGPUTransferBuffer(device, upload);
        if (source)
            SDL_ReleaseGPUTexture(device, source);
        if (destination)
            SDL_ReleaseGPUTexture(device, destination);
    }
};

bool compare(const char *name, const Rgba &actual, const Rgba &expected, uint32_t width,
             uint32_t height) {
    if (actual.size() != expected.size()) {
        std::fprintf(stderr, "FAIL %s: downloaded %zu bytes, expected %zu\n", name, actual.size(),
                     expected.size());
        return false;
    }
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
            for (uint32_t c = 0; c < 3u; ++c) {
                const size_t index = (static_cast<size_t>(y) * width + x) * 4u + c;
                const int got = actual[index];
                const int want = expected[index];
                if (std::abs(got - want) > kTolerance) {
                    std::fprintf(stderr, "FAIL %s: pixel %u,%u channel %u got %d expected %d\n",
                                 name, x, y, c, got, want);
                    return false;
                }
            }
    std::printf("ok %s\n", name);
    return true;
}

bool runCase(SdlGpuDevice &device, const char *name, uint32_t sourceWidth, uint32_t sourceHeight,
             const Rgba &source, uint32_t destinationWidth, uint32_t destinationHeight,
             const Rgba &expected) {
    SDL_GPUDevice *gpu = device.handle();
    GpuResources resources;
    resources.device = gpu;
    resources.source = createTexture(gpu, sourceWidth, sourceHeight, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    resources.destination = createTexture(
        gpu, destinationWidth, destinationHeight,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (!resources.source || !resources.destination) {
        std::fprintf(stderr, "FAIL %s: SDL_CreateGPUTexture: %s\n", name, SDL_GetError());
        return false;
    }

    SDL_GPUTransferBufferCreateInfo uploadInfo{};
    uploadInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    uploadInfo.size = static_cast<uint32_t>(source.size());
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
    std::memcpy(mapped, source.data(), source.size());
    SDL_UnmapGPUTransferBuffer(gpu, resources.upload);

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
    if (!commands) {
        std::fprintf(stderr, "FAIL %s: SDL_AcquireGPUCommandBuffer: %s\n", name, SDL_GetError());
        return false;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        std::fprintf(stderr, "FAIL %s: SDL_BeginGPUCopyPass: %s\n", name, SDL_GetError());
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    SDL_GPUTextureTransferInfo from{};
    from.transfer_buffer = resources.upload;
    from.pixels_per_row = sourceWidth;
    from.rows_per_layer = sourceHeight;
    SDL_GPUTextureRegion to{};
    to.texture = resources.source;
    to.w = sourceWidth;
    to.h = sourceHeight;
    to.d = 1u;
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);

    std::string error;
    if (!device.resampleArea(commands, resources.source, sourceWidth, sourceHeight,
                             resources.destination, destinationWidth, destinationHeight, error)) {
        std::fprintf(stderr, "FAIL %s: resampleArea: %s\n", name, error.c_str());
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        std::fprintf(stderr, "FAIL %s: SDL_SubmitGPUCommandBuffer: %s\n", name, SDL_GetError());
        return false;
    }

    // downloadTexture submits its own command buffer after ours and waits on it.
    Rgba actual;
    if (!device.downloadTexture(resources.destination, destinationWidth, destinationHeight, actual,
                                error)) {
        std::fprintf(stderr, "FAIL %s: downloadTexture: %s\n", name, error.c_str());
        return false;
    }
    return compare(name, actual, expected, destinationWidth, destinationHeight);
}

bool run(SdlGpuDevice &device) {
    // 1. Two 2x2 blocks: {0,40,80,120} -> 60 and {200,200,240,240} -> 220.
    if (!runCase(device, "4x2 to 2x1 block averages", 4, 2,
                 grey({0, 40, 200, 200, 80, 120, 240, 240}), 2, 1, grey({60, 220})))
        return false;

    // 2. Three texels (0,90,180) to two: destination pixels cover 1.5 texels each.
    //    (0 + 0.5*90) / 1.5 = 30 and (0.5*90 + 180) / 1.5 = 150.
    if (!runCase(device, "3x1 to 2x1 fractional coverage", 3, 1, grey({0, 90, 180}), 2, 1,
                 grey({30, 150})))
        return false;

    // 3. Source 2x3, row-major rows {0,30}, {90,120}, {180,210}; destination 4x2.
    //    Columns map 2 -> 4 (each texel 0.5 wide), rows 3 -> 2 (each 1.5 tall).
    //    Row 0: column 0 -> (0 + 0.5*90)/1.5 = 30, column 1 -> (30 + 0.5*120)/1.5 = 60.
    //    Row 1: column 0 -> (0.5*90 + 180)/1.5 = 150, column 1 -> (0.5*120 + 210)/1.5 = 180.
    if (!runCase(device, "2x3 to 4x2 mixed coverage", 2, 3,
                 grey({0, 30, 90, 120, 180, 210}), 4, 2,
                 grey({30, 30, 60, 60, 150, 150, 180, 180})))
        return false;

    // 4. Seven texels to two: each destination pixel covers 3.5 texels, more
    //    than a fixed 2x2 window reaches. Only texel 3 is lit and each pixel
    //    takes half of it: (0.5*210) / 3.5 = 30.
    if (!runCase(device, "7x1 to 2x1 wide footprint", 7, 1, grey({0, 0, 0, 210, 0, 0, 0}), 2, 1,
                 grey({30, 30})))
        return false;

    // 5. The same along y, the axis that reaches the larger ratio in game
    //    (1792 rows into a 720 row window is 2.49).
    if (!runCase(device, "1x7 to 1x2 tall footprint", 1, 7, grey({0, 0, 0, 210, 0, 0, 0}), 1, 2,
                 grey({30, 30})))
        return false;

    // 6. A single colour survives a non-integer reduction, channel by channel.
    constexpr uint32_t kSourceWidth = 2048;
    constexpr uint32_t kSourceHeight = 1792;
    constexpr uint32_t kDestinationWidth = 1920;
    constexpr uint32_t kDestinationHeight = 1080;
    if (!runCase(device, "2048x1792 solid to 1920x1080", kSourceWidth, kSourceHeight,
                 solid(size_t(kSourceWidth) * kSourceHeight, 12, 200, 90), kDestinationWidth,
                 kDestinationHeight,
                 solid(size_t(kDestinationWidth) * kDestinationHeight, 12, 200, 90)))
        return false;

    return true;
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
