#include "gfx/gs/gs_sprite_map.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace dq8::gfx {
namespace {

// Largest magnitude of texels per native pixel accepted on an axis. Mirrored
// sprites (negative step) are accepted up to the same bound.
constexpr double kMaxStep = 1.25;

struct AxisMap {
    bool valid = false;
    float delta0 = 0.0f;
    float delta1 = 0.0f;
    uint32_t min = 0;
    uint32_t max = 0;
};

// One axis of a sprite. p0/p1 are the corner positions in native pixels after
// the XY offset is removed, t0/t1 the texel coordinates at those corners.
// [scissorMin, scissorMax] is the inclusive scissor on this axis, and size is
// the texture extent in texels.
AxisMap mapAxis(double p0, double p1, double t0, double t1,
                uint32_t scissorMin, uint32_t scissorMax,
                uint32_t size, uint32_t scale) {
    AxisMap out;
    if (!std::isfinite(p0) || !std::isfinite(p1) ||
        !std::isfinite(t0) || !std::isfinite(t1))
        return out;
    if (p0 == p1)
        return out;

    const double m = (t1 - t0) / (p1 - p0);
    if (!std::isfinite(m) || std::fabs(m) > kMaxStep)
        return out;

    const double pMin = std::min(p0, p1);
    const double pMax = std::max(p0, p1);
    const double first = std::max(std::ceil(pMin), static_cast<double>(scissorMin));
    const double last = std::min(std::ceil(pMax) - 1.0, static_cast<double>(scissorMax));
    if (first > last)
        return out;

    const double sFirst = t0 + m * (first - p0);
    const double sLast = t0 + m * (last - p0);
    // The 1/256 bias keeps a coordinate that lands just under an integer on the
    // texel the GS would have picked.
    const double a = std::floor(sFirst + 1.0 / 256.0);
    const double b = std::floor(sLast + 1.0 / 256.0);
    const double lo = std::min(a, b);
    const double hi = std::max(a, b);
    if (lo < 0.0 || hi >= static_cast<double>(size))
        return out;

    // When the GS reads one texel per pixel in order, the texel for pixel x is
    // a linear step from a; otherwise the plain linear mapping is kept.
    const bool consecutive = std::fabs(b - a) == (last - first);
    const auto sPrime = [&](double x) {
        if (consecutive && m > 0.0)
            return a + (x - first);
        if (consecutive && m < 0.0)
            return a + 1.0 - (x - first);
        // A mirrored axis that is not 1:1 would shift a native pixel by one
        // texel without this correction.
        return t0 + m * (x - p0) - (m < 0.0 ? m : 0.0);
    };
    const double half = 0.5 / static_cast<double>(scale);

    out.valid = true;
    out.min = static_cast<uint32_t>(lo);
    out.max = static_cast<uint32_t>(hi);
    out.delta0 = static_cast<float>(sPrime(p0 + half) - t0);
    out.delta1 = static_cast<float>(sPrime(p1 + half) - t1);
    return out;
}

}  // namespace

GsSpriteMap gsSpriteMap(const GSPrimitiveBatch &batch, uint32_t scale) {
    GsSpriteMap map;
    const GSDrawState &state = batch.state;
    if (scale == 0u || state.prim.type != GS_PRIM_SPRITE ||
        batch.vertexCount != 2u || !state.prim.tme || !state.prim.fst ||
        state.linearFilter)
        return map;

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSContext &context = state.context;
    const double offsetX = context.xyoffset.ofx / 16.0;
    const double offsetY = context.xyoffset.ofy / 16.0;

    const AxisMap u = mapAxis(v0.x - offsetX, v1.x - offsetX,
                              v0.u / 16.0, v1.u / 16.0,
                              context.scissor.x0, context.scissor.x1,
                              state.textureWidth, scale);
    const AxisMap v = mapAxis(v0.y - offsetY, v1.y - offsetY,
                              v0.v / 16.0, v1.v / 16.0,
                              context.scissor.y0, context.scissor.y1,
                              state.textureHeight, scale);
    if (!u.valid || !v.valid)
        return map;

    map.valid = true;
    map.deltaU0 = u.delta0;
    map.deltaU1 = u.delta1;
    map.deltaV0 = v.delta0;
    map.deltaV1 = v.delta1;
    map.minU = u.min;
    map.maxU = u.max;
    map.minV = v.min;
    map.maxV = v.max;
    return map;
}

}  // namespace dq8::gfx
