// How many texture pixels a render target holds per GS pixel, along each axis:
// a whole number of them, or, to spare a slow GPU, three quarters or a half.
//
// Texture pixel h stands for the GS position (h + 1/2) / factor: the block it
// covers when several GS pixels share it, the pixel it is part of when a GS
// pixel has several. Everything that moves pixels between the two grids goes
// through the functions below, so that neighbouring regions meet without a gap
// or an overlap. GS pages (64x32) and blocks (8x8) stay whole at every scale.
#pragma once

#include <algorithm>
#include <cstdint>

namespace dq8::gfx {

struct GsScale {
    uint32_t times = 1u;
    uint32_t over = 1u;

    static GsScale fromPercent(uint32_t percent) {
        if (percent >= 100u)
            return {std::clamp((percent + 50u) / 100u, 1u, 8u), 1u};
        return percent > 62u ? GsScale{3u, 4u} : GsScale{1u, 2u};
    }
    uint32_t percent() const { return times * 100u / over; }

    bool operator==(const GsScale &) const = default;
    bool native() const { return times == over; }
    bool reduced() const { return times < over; }
    double factor() const { return double(times) / over; }
    // Texture pixels per GS pixel for the paths only an enlarged target takes.
    uint32_t whole() const { return reduced() ? 1u : times; }

    // The first texture pixel at or past the start of GS pixel `gs`: the bounds
    // of a region of GS pixels, half open like the region itself.
    uint32_t edge(uint32_t gs) const { return (2u * gs * times + over - 1u) / (2u * over); }
    // The extent of a texture for `gs` GS pixels.
    uint32_t size(uint32_t gs) const { return std::max(edge(gs), 1u); }
    // The GS pixel texture pixel `pixel` stands for.
    uint32_t gsPixel(uint32_t pixel) const { return ((2u * pixel + 1u) * over) / (2u * times); }
    // The texture pixel holding the middle of GS pixel `gs`.
    uint32_t holder(uint32_t gs) const { return ((2u * gs + 1u) * times) / (2u * over); }
    // The first GS pixel held by texture pixel `pixel` or a later one.
    uint32_t firstHeld(uint32_t pixel) const { return (2u * pixel * over + times - 1u) / (2u * times); }

    // The scale as the shaders take it, in four bits.
    uint32_t shaderCode() const { return !reduced() ? times : over == 4u ? 14u : 15u; }
};

} // namespace dq8::gfx
