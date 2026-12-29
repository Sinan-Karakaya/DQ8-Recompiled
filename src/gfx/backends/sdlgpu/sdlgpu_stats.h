// What the renderer counted since the last reset.
#pragma once

#include <cstdint>

namespace dq8::gfx {

struct SdlGpuStats {
    uint64_t presents = 0u;
    // Local-to-local transfers done on the GPU, not through local memory.
    uint64_t gpuLocalCopies = 0u;
    // Frames shown straight from a render target, with no readback or CPU
    // compose, versus ones that had to be composed on the CPU first.
    uint64_t nativePresents = 0u;
    uint64_t composedPresents = 0u;
    uint64_t gpuComposedPresents = 0u;
    // Host->local transfers, which is how a movie frame arrives: DQ8 uploads
    // one per 16x16 tile, ~900 per frame.
    uint64_t transfersBegun = 0u;
    uint64_t transferBytes = 0u;

    uint64_t primitivesSubmitted = 0u;
    uint64_t primitivesDrawn = 0u;
    uint64_t trianglesDrawn = 0u;
    uint64_t batches = 0u;
    uint64_t renderPasses = 0u;
    uint64_t drawCalls = 0u;
    // Command buffers handed to the GPU, and times the CPU waited for one.
    uint64_t submissions = 0u;
    uint64_t gpuWaits = 0u;

    // Places where GS semantics are approximated rather than reproduced. Each
    // one is a known gap; a nonzero count says how much a scene depends on it.
    uint64_t inexactBlends = 0u;
    // Blends whose source factor exceeds 1.0 because the GS divides alpha by
    // 128, not 255. A fixed-point colour attachment clamps blend factors to
    // [0,1], so these saturate; a floating-point render target would carry them.
    uint64_t saturatedBlendFactors = 0u;
    // Blends weighted by destination alpha. The same /128 scale applies, but
    // the value lives in the render target where the shader cannot reach it,
    // so the factor comes out at 128/255 of what the GS would use.
    uint64_t destinationAlphaFactors = 0u;
    uint64_t partialChannelMasks = 0u;
    uint64_t destinationAlphaTests = 0u;
    uint64_t alphaFailModes = 0u;
    uint64_t disabledColorClamps = 0u;
    uint64_t texturedPrimitives = 0u;
    uint64_t untranslatedTextures = 0u;
    uint64_t secondaryDisplayCircuits = 0u;
    // Alpha-only replays of a strict depth test, widened to pass at equal depth:
    // an equal-depth fragment that failed the colour pass can still write alpha.
    uint64_t widenedAlphaReplays = 0u;

    // Render targets read back, and rectangles uploaded into them.
    uint64_t colorResolves = 0u;
    uint64_t colorRefreshes = 0u;
    uint64_t resolvedPixels = 0u;
    uint64_t refreshedPixels = 0u;
    // Pages moved between two views of the same memory on the GPU.
    uint64_t pageCopies = 0u;
    uint64_t surfacesCreated = 0u;
    uint64_t pipelinesCreated = 0u;

    uint64_t textureLookups = 0u;
    uint64_t textureHits = 0u;
    // The part of textureHits where the memory had been written, but with
    // contents expanded before.
    uint64_t textureContentHits = 0u;
    uint64_t textureBuilds = 0u;
    uint64_t textureEvictions = 0u;
    uint64_t texelsExpanded = 0u;
    uint64_t texturePartialUpdates = 0u;
    uint64_t texelsUpdated = 0u;
    // Indexed textures expanded on the GPU from a render target.
    uint64_t texturesFromRenderTargets = 0u;
    // Textures that had to wait for a render target to be read back.
    uint64_t textureReadbacks = 0u;
    // Primitives that sampled a live render target directly.
    uint64_t texturesFromLiveTargets = 0u;
    // Primitives that sampled their own target, through a copy of its texels.
    uint64_t textureFeedbackHazards = 0u;
    // Those copies, including ones of other targets sampled past their width.
    uint64_t feedbackCopies = 0u;

    double textureHitRate() const {
        return textureLookups == 0u ? 0.0
                                    : static_cast<double>(textureHits) /
                                          static_cast<double>(textureLookups);
    }

    double averageTrianglesPerDraw() const {
        return drawCalls == 0u ? 0.0
                               : static_cast<double>(trianglesDrawn) /
                                     static_cast<double>(drawCalls);
    }
};

} // namespace dq8::gfx
