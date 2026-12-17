// Maps a GS sprite onto the texels it actually reads, so a 2D filter can
// sample only that rectangle and not the neighbours in the same atlas.
//
// Pure arithmetic over a GSPrimitiveBatch: no device and no backend state, so
// it is tested directly in gs_2d_tests.cpp.
#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>

namespace dq8::gfx {

struct GsSpriteMap {
    // False when the sprite is not a plain textured point-sampled sprite that
    // this mapping can describe. Every other field is then meaningless.
    bool valid = false;
    // Offsets, in texels, to add to the vertex 0 and vertex 1 texture
    // coordinates so that a point sample lands where the GS would have read.
    float deltaU0 = 0.0f;
    float deltaV0 = 0.0f;
    float deltaU1 = 0.0f;
    float deltaV1 = 0.0f;
    // Inclusive texel range the sprite reads on each axis.
    uint32_t minU = 0;
    uint32_t minV = 0;
    uint32_t maxU = 0;
    uint32_t maxV = 0;
};

// scale is the internal resolution multiplier (native pixels to host pixels).
GsSpriteMap gsSpriteMap(const GSPrimitiveBatch &batch, uint32_t scale);

}  // namespace dq8::gfx
