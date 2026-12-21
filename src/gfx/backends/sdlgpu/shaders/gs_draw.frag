#version 450

// GS pixel pipeline: texture lookup, TFX combine, fog, alpha test.
//
// Apple GPUs use framebuffer fetch for GS integer blending and destination
// tests. Other devices use the fixed-function mapping in sdlgpu_device.cpp.
//
// Filtering and wrapping are done by hand rather than by the sampler because
// GS wrap modes REGION_CLAMP and REGION_REPEAT have no sampler equivalent:
// REGION_REPEAT is a bitwise and/or on the texel index.
//
// SDL3 GPU's SPIR-V binding convention: fragment textures live in set 2 and
// fragment uniform buffers in set 3.

layout(location = 0) noperspective in vec2 vTexCoord;
layout(location = 1) noperspective in float vQ;
layout(location = 2) noperspective in vec4 vColor;
layout(location = 3) noperspective in float vFog;
// Packed texel rectangle of a smooth 2D sprite: x = minU + minV * 1024,
// y = maxU + maxV * 1024. Only read with FLAG_SMOOTH_2D.
layout(location = 4) flat in vec2 vTexelRect;

layout(set = 2, binding = 0) uniform sampler2D gsTexture;
#ifdef DQ8_FRAMEBUFFER_FETCH
layout(input_attachment_index = 0, set = 2, binding = 1) uniform subpassInput gsDestination;
#endif

layout(set = 3, binding = 0) uniform FragmentParams {
    // x: feature bits (FLAG_*)
    // y: alpha-test comparison (GsAlphaTest)
    // z: texture function (GsTextureFunction)
    // w: wrap modes, U in bits 0-1 and V in bits 2-3
    uvec4 control;
    // xyz: FOGCOL. w: fixed alpha reference for the alpha test, 0..1.
    vec4 fog;
    // xy: texture size in texels. zw: its reciprocal.
    vec4 textureSize;
    // REGION_* bounds in texels: minU, maxU, minV, maxV.
    vec4 region;
    // x: factor applied to the emitted alpha so fixed-function blending sees
    //    the GS's /128 scale. 1.0 when the alpha channel must stay exact.
    // y: physical texels per GS texel. Above 1 when the bound texture is a
    //    render target being sampled directly, which is stored at the render
    //    scale rather than the GS's own resolution.
    // zw: live-target format (1=CT24, 2=CT16) and TA0 | TA1<<8 | AEM<<16.
    vec4 misc;
    // ALPHA operands/FIX, FBMSK, TEST, ABE/COLCLAMP/PABE/FBA and framebuffer PSM.
    uvec4 blend;
} params;

layout(location = 0) out vec4 outColor;

const uint FLAG_TME = 1u << 0u;
const uint FLAG_FST = 1u << 1u;
const uint FLAG_TCC = 1u << 2u;
const uint FLAG_FGE = 1u << 3u;
const uint FLAG_ATE = 1u << 4u;
const uint FLAG_LINEAR = 1u << 5u;
const uint FLAG_NATIVE_GRID = 1u << 6u;
const uint FLAG_SMOOTH_2D = 1u << 7u;

const uint WRAP_REPEAT = 0u;
const uint WRAP_CLAMP = 1u;
const uint WRAP_REGION_CLAMP = 2u;
const uint WRAP_REGION_REPEAT = 3u;

const uint TFX_MODULATE = 0u;
const uint TFX_DECAL = 1u;
const uint TFX_HIGHLIGHT = 2u;
const uint TFX_HIGHLIGHT2 = 3u;

const uint ATST_NEVER = 0u;
const uint ATST_ALWAYS = 1u;
const uint ATST_LESS = 2u;
const uint ATST_LEQUAL = 3u;
const uint ATST_EQUAL = 4u;
const uint ATST_GEQUAL = 5u;
const uint ATST_GREATER = 6u;
const uint ATST_NOTEQUAL = 7u;

int wrapAxis(int texel, uint mode, int size, int regionMin, int regionMax) {
    if (mode == WRAP_CLAMP)
        return clamp(texel, 0, size - 1);
    if (mode == WRAP_REGION_CLAMP)
        return clamp(texel, regionMin, regionMax);
    if (mode == WRAP_REGION_REPEAT)
        // MINU is a mask and MAXU the bits or-ed back in, not a range.
        return (texel & regionMin) | regionMax;
    // REPEAT wraps to the power-of-two texture size.
    return texel & (size - 1);
}

// Wrapping is defined on GS texel indices, so it is applied in that space and
// the result scaled afterwards. `subTexel` selects a point inside the GS texel
// when the bound texture holds several physical texels per GS one, which is
// what keeps a render target's extra detail instead of averaging it away.
// For a native-grid draw from an upscaled source at the target's own scale:
// the sub-sample plane this fragment writes, so a bit-exact copy keeps each
// plane separate. Negative when unused.
vec2 g_plane = vec2(-1.0);

vec4 fetchTexelAt(ivec2 texel, vec2 subTexel, ivec2 texDim) {
    const ivec2 size = ivec2(params.textureSize.xy);
    const uint wrapU = params.control.w & 3u;
    const uint wrapV = (params.control.w >> 2u) & 3u;
    const ivec4 region = ivec4(params.region);
    ivec2 wrapped = ivec2(wrapAxis(texel.x, wrapU, size.x, region.x, region.y),
                          wrapAxis(texel.y, wrapV, size.y, region.z, region.w));
    wrapped = clamp(wrapped, ivec2(0), size - 1);

    const int scale = max(int(params.misc.y), 1);
    ivec2 physical = wrapped * scale;
    if (scale > 1)
        physical += g_plane.x >= 0.0 ? ivec2(g_plane)
                                     : ivec2(clamp(subTexel, vec2(0.0), vec2(0.999)) * float(scale));
    // Within the bound texture too: an upscaled target's sub-pixels past the
    // GS's last sample may reach a texel beyond the target, which the CPU
    // side does not pad when the GS itself never reads it.
    const ivec2 bound = min(size * scale, texDim) - 1;
    vec4 color = texelFetch(gsTexture, clamp(physical, ivec2(0), bound), 0);
    const uint format = uint(params.misc.z);
    if (format != 0u) {
        uvec4 raw = uvec4(round(color * 255.0));
        const uint texa = uint(params.misc.w);
        const bool alphaBit = format == 2u && raw.a >= 128u;
        if (format == 2u)
            raw.rgb = (raw.rgb >> 3u) << 3u;
        const bool transparent = !alphaBit && (texa & 65536u) != 0u &&
                                 all(equal(raw.rgb, uvec3(0u)));
        raw.a = transparent ? 0u : alphaBit ? ((texa >> 8u) & 255u) : (texa & 255u);
        color = vec4(raw) / 255.0;
    }
    return color;
}

vec4 fetchTexel(ivec2 texel, ivec2 texDim) {
    // Centre of the GS texel: the right point for a corner of a bilinear tap.
    return fetchTexelAt(texel, vec2(0.5), texDim);
}

// The GS interpolates texture coordinates in fixed point, so a 1:1 copy lands
// exactly on each texel; the host interpolates in float and can land a hair
// below, where floor() picks the previous texel. DQ8 copies every frame to
// its display buffer in 16-pixel strips, and that pulled 4-pixel groups of
// dialog borders one row out of line. Far below the GS's 1/16 texel
// precision, so no coordinate the GS could produce rounds differently.
const float POINT_SAMPLE_BIAS = 1.0 / 256.0;

#ifdef DQ8_ENABLE_SMOOTH_2D
// Catmull-Rom weights for the taps at -1, 0, 1, 2 around the fraction f in
// [0,1). They sum to 1 for every f.
vec4 catmullRomWeights(float f) {
    const float f2 = f * f;
    const float f3 = f2 * f;
    return vec4(-0.5 * f3 + f2 - 0.5 * f,
                1.5 * f3 - 2.5 * f2 + 1.0,
                -1.5 * f3 + 2.0 * f2 + 0.5 * f,
                0.5 * f3 - 0.5 * f2);
}

// Fast fetch for FLAG_SMOOTH_2D sprites: smoothCandidate guarantees a cached
// texture (misc.y == 1, misc.z == 0, REPEAT/CLAMP wrap) and gsSpriteMap
// guarantees rectMin..rectMax is strictly inside [0, textureSize - 1].
// Callers already clamp to [rectMin, rectMax], so no wrap/scale/format checks
// are needed here.
vec4 fetchSmoothTexel(ivec2 texel) {
    return texelFetch(gsTexture, texel, 0);
}

// Smooth 2D sprite sample: a 4x4 Catmull-Rom over GS texels, where every tap
// is clamped to the sprite's own texel rectangle, so nothing past the glyph
// edge bleeds in. The result is held to the min and max of the four centre
// taps, so it never overshoots the texels it is drawn from.
// steepness > 1 narrows the transition between two texels (sharp mode).
vec4 sampleSmooth2d(vec2 texel, float steepness) {
    const uint packedMin = uint(vTexelRect.x);
    const uint packedMax = uint(vTexelRect.y);
    const ivec2 rectMin = ivec2(int(packedMin & 1023u), int(packedMin >> 10u));
    const ivec2 rectMax = ivec2(int(packedMax & 1023u), int(packedMax >> 10u));

    const vec2 base = texel - 0.5;
    const ivec2 corner = ivec2(floor(base));
    vec2 f = fract(base);
    if (steepness > 1.0)
        f = clamp((f - 0.5) * steepness + 0.5, 0.0, 1.0);
    const vec4 wx = catmullRomWeights(f.x);
    const vec4 wy = catmullRomWeights(f.y);
    const bool tcc = (params.control.x & FLAG_TCC) != 0u;

    const ivec4 xs = clamp(corner.x + ivec4(-1, 0, 1, 2), rectMin.x, rectMax.x);
    const ivec4 ys = clamp(corner.y + ivec4(-1, 0, 1, 2), rectMin.y, rectMax.y);

    vec3 rgbSum = vec3(0.0);
    vec3 rgbPremultiplied = vec3(0.0);
    float alphaSum = 0.0;
    vec3 rgbLow = vec3(1.0);
    vec3 rgbHigh = vec3(0.0);
    float alphaLow = 1.0;
    float alphaHigh = 0.0;

    for (int j = 0; j < 4; ++j) {
        const int y = ys[j];
        const float wj = wy[j];
        const vec4 t0 = fetchSmoothTexel(ivec2(xs.x, y));
        const vec4 t1 = fetchSmoothTexel(ivec2(xs.y, y));
        const vec4 t2 = fetchSmoothTexel(ivec2(xs.z, y));
        const vec4 t3 = fetchSmoothTexel(ivec2(xs.w, y));

        const vec3 rowRgb = wx.x * t0.rgb + wx.y * t1.rgb + wx.z * t2.rgb + wx.w * t3.rgb;
        const float rowA = wx.x * t0.a + wx.y * t1.a + wx.z * t2.a + wx.w * t3.a;
        rgbSum += wj * rowRgb;
        alphaSum += wj * rowA;
        if (tcc) {
            const vec3 rowPm = wx.x * t0.rgb * t0.a + wx.y * t1.rgb * t1.a +
                               wx.z * t2.rgb * t2.a + wx.w * t3.rgb * t3.a;
            rgbPremultiplied += wj * rowPm;
        }
        if (j == 1 || j == 2) {
            rgbLow = min(rgbLow, min(t1.rgb, t2.rgb));
            rgbHigh = max(rgbHigh, max(t1.rgb, t2.rgb));
            alphaLow = min(alphaLow, min(t1.a, t2.a));
            alphaHigh = max(alphaHigh, max(t1.a, t2.a));
        }
    }

    // Premultiplied colour avoids dark fringes at a transparent edge when TCC
    // is on. Near zero alpha the division is unstable, so fall back to the
    // plain sum.
    vec3 rgb = (tcc && alphaSum >= 1.0 / 512.0) ? (rgbPremultiplied / alphaSum) : rgbSum;
    rgb = clamp(rgb, rgbLow, rgbHigh);
    const float a = clamp(alphaSum, alphaLow, alphaHigh);
    return vec4(rgb, a);
}

// Filter for the smooth 2D path, bits 8-9 of control.x (set by the backend).
// 0 is the Catmull-Rom sampleSmooth2d above; 1 is the same with a sharper edge;
// 2 is the MMPX pixel-art scaler, sampleMmpx below; 3 is ScaleFX, sampleScaleFx.
const uint SMOOTH_KERNEL_BICUBIC = 0u;
const uint SMOOTH_KERNEL_SHARP = 1u;
const uint SMOOTH_KERNEL_MMPX = 2u;
const uint SMOOTH_KERNEL_SCALEFX = 3u;
const float SHARP_STEEPNESS = 1.6;

// MMPX pixel-art scaler, ported from mmpx.glsl (MIT). The original is kept
// rule for rule and in the same order. Its J, K, L, M hold a colour there; here
// they hold the offset from E of the texel that colour comes from, and the
// output is that raw texel. Every tap, out to distance 3, is clamped to the
// sprite's texel rectangle.
//
// MMPX pixel-art scaler
// by Morgan McGuire and Mara Gagiu
// https://casual-effects.com/research/McGuire2021PixelArt/
// License: MIT
// adapted for glsl by hunterk
ivec2 mmpxRectMin;
ivec2 mmpxRectMax;
bool mmpxTcc;

// Comparison key: rgb with its alpha class in w, or zero for a transparent
// texel, so all transparent texels compare equal. Without TCC every texel is
// opaque.
vec4 mmpxKey(vec4 texel) {
    if (!mmpxTcc)
        return vec4(texel.rgb, 1.0);
    const float an = min(texel.a * (255.0 / 128.0), 1.0);
    return an == 0.0 ? vec4(0.0) : vec4(texel.rgb, an);
}

vec4 mmpxKeyAt(ivec2 p) {
    return mmpxKey(fetchSmoothTexel(clamp(p, mmpxRectMin, mmpxRectMax)));
}

// Luma of a key. A transparent texel is a sentinel above every colour.
float mmpxLuma(vec4 key) {
    if (key.a == 0.0)
        return 4.0;
    return (key.r + key.g + key.b + 1.0 / 255.0) * (256.0 / 255.0 - key.a);
}

bool mmpxSame(vec4 a, vec4 b) { return all(equal(a, b)); }
bool mmpxDiff(vec4 a, vec4 b) { return any(notEqual(a, b)); }
bool mmpxAllEq2(vec4 b, vec4 a0, vec4 a1) {
    return mmpxSame(b, a0) && mmpxSame(b, a1);
}
bool mmpxAllEq3(vec4 b, vec4 a0, vec4 a1, vec4 a2) {
    return mmpxSame(b, a0) && mmpxSame(b, a1) && mmpxSame(b, a2);
}
bool mmpxAllEq4(vec4 b, vec4 a0, vec4 a1, vec4 a2, vec4 a3) {
    return mmpxSame(b, a0) && mmpxSame(b, a1) && mmpxSame(b, a2) && mmpxSame(b, a3);
}
bool mmpxAnyEq3(vec4 b, vec4 a0, vec4 a1, vec4 a2) {
    return mmpxSame(b, a0) || mmpxSame(b, a1) || mmpxSame(b, a2);
}
bool mmpxNoneEq2(vec4 b, vec4 a0, vec4 a1) {
    return mmpxDiff(b, a0) && mmpxDiff(b, a1);
}
bool mmpxNoneEq4(vec4 b, vec4 a0, vec4 a1, vec4 a2, vec4 a3) {
    return mmpxDiff(b, a0) && mmpxDiff(b, a1) && mmpxDiff(b, a2) && mmpxDiff(b, a3);
}

vec4 sampleMmpx(vec2 texel) {
    const uint packedMin = uint(vTexelRect.x);
    const uint packedMax = uint(vTexelRect.y);
    mmpxRectMin = ivec2(int(packedMin & 1023u), int(packedMin >> 10u));
    mmpxRectMax = ivec2(int(packedMax & 1023u), int(packedMax >> 10u));
    mmpxTcc = (params.control.x & FLAG_TCC) != 0u;

    const vec2 nearest = texel + POINT_SAMPLE_BIAS;
    const ivec2 e = clamp(ivec2(floor(nearest)), mmpxRectMin, mmpxRectMax);
    const vec2 quad = fract(nearest);

    // Offsets from E of the texels the rules name.
    const ivec2 oA = ivec2(-1, -1), oB = ivec2(0, -1), oC = ivec2(1, -1);
    const ivec2 oD = ivec2(-1, 0), oE = ivec2(0, 0), oF = ivec2(1, 0);
    const ivec2 oG = ivec2(-1, 1), oH = ivec2(0, 1), oI = ivec2(1, 1);
    const ivec2 oP = ivec2(0, -2), oQ = ivec2(-2, 0), oR = ivec2(2, 0), oS = ivec2(0, 2);

    const vec4 tE = fetchSmoothTexel(e);
    const vec4 kE = mmpxKey(tE);
    const vec4 kA = mmpxKeyAt(e + oA);
    const vec4 kB = mmpxKeyAt(e + oB);
    const vec4 kC = mmpxKeyAt(e + oC);
    const vec4 kD = mmpxKeyAt(e + oD);
    const vec4 kF = mmpxKeyAt(e + oF);
    const vec4 kG = mmpxKeyAt(e + oG);
    const vec4 kH = mmpxKeyAt(e + oH);
    const vec4 kI = mmpxKeyAt(e + oI);

    // Nearest neighbour when the 3x3 block is flat (skips distance-2 fetches).
    if (mmpxSame(kE, kA) && mmpxSame(kE, kB) && mmpxSame(kE, kC) && mmpxSame(kE, kD) &&
        mmpxSame(kE, kF) && mmpxSame(kE, kG) && mmpxSame(kE, kH) && mmpxSame(kE, kI))
        return tE;

    const vec4 kP = mmpxKeyAt(e + oP);
    const vec4 kQ = mmpxKeyAt(e + oQ);
    const vec4 kR = mmpxKeyAt(e + oR);
    const vec4 kS = mmpxKeyAt(e + oS);

    const float Bl = mmpxLuma(kB);
    const float Dl = mmpxLuma(kD);
    const float El = mmpxLuma(kE);
    const float Fl = mmpxLuma(kF);
    const float Hl = mmpxLuma(kH);

    ivec2 J = oE, K = oE, L = oE, M = oE;

    // Round corners and fill 1:1 slopes (see mmpx.glsl for the reasoning).
    if (((mmpxSame(kD, kB) && mmpxDiff(kD, kH) && mmpxDiff(kD, kF))) && ((El >= Dl) || mmpxSame(kE, kA)) && mmpxAnyEq3(kE, kA, kC, kG) && ((El < Dl) || mmpxDiff(kA, kD) || mmpxDiff(kE, kP) || mmpxDiff(kE, kQ))) J = oD;
    if (((mmpxSame(kB, kF) && mmpxDiff(kB, kD) && mmpxDiff(kB, kH))) && ((El >= Bl) || mmpxSame(kE, kC)) && mmpxAnyEq3(kE, kA, kC, kI) && ((El < Bl) || mmpxDiff(kC, kB) || mmpxDiff(kE, kP) || mmpxDiff(kE, kR))) K = oB;
    if (((mmpxSame(kH, kD) && mmpxDiff(kH, kF) && mmpxDiff(kH, kB))) && ((El >= Hl) || mmpxSame(kE, kG)) && mmpxAnyEq3(kE, kA, kG, kI) && ((El < Hl) || mmpxDiff(kG, kH) || mmpxDiff(kE, kS) || mmpxDiff(kE, kQ))) L = oH;
    if (((mmpxSame(kF, kH) && mmpxDiff(kF, kB) && mmpxDiff(kF, kD))) && ((El >= Fl) || mmpxSame(kE, kI)) && mmpxAnyEq3(kE, kC, kG, kI) && ((El < Fl) || mmpxDiff(kI, kH) || mmpxDiff(kE, kR) || mmpxDiff(kE, kS))) M = oF;

    // Clean up disconnected line intersections.
    if ((mmpxDiff(kE, kF) && mmpxAllEq4(kE, kC, kI, kD, kQ) && mmpxAllEq2(kF, kB, kH)) && mmpxDiff(kF, mmpxKeyAt(e + ivec2(3, 0)))) { K = oF; M = oF; }
    if ((mmpxDiff(kE, kD) && mmpxAllEq4(kE, kA, kG, kF, kR) && mmpxAllEq2(kD, kB, kH)) && mmpxDiff(kD, mmpxKeyAt(e + ivec2(-3, 0)))) { J = oD; L = oD; }
    if ((mmpxDiff(kE, kH) && mmpxAllEq4(kE, kG, kI, kB, kP) && mmpxAllEq2(kH, kD, kF)) && mmpxDiff(kH, mmpxKeyAt(e + ivec2(0, 3)))) { L = oH; M = oH; }
    if ((mmpxDiff(kE, kB) && mmpxAllEq4(kE, kA, kC, kH, kS) && mmpxAllEq2(kB, kD, kF)) && mmpxDiff(kB, mmpxKeyAt(e + ivec2(0, -3)))) { J = oB; K = oB; }

    // Remove tips of bright triangles on dark backgrounds.
    if ((Bl < El) && mmpxAllEq4(kE, kG, kH, kI, kS) && mmpxNoneEq4(kE, kA, kD, kC, kF)) { J = oB; K = oB; }
    if ((Hl < El) && mmpxAllEq4(kE, kA, kB, kC, kP) && mmpxNoneEq4(kE, kD, kG, kI, kF)) { L = oH; M = oH; }
    if ((Fl < El) && mmpxAllEq4(kE, kA, kD, kG, kQ) && mmpxNoneEq4(kE, kB, kC, kI, kH)) { K = oF; M = oF; }
    if ((Dl < El) && mmpxAllEq4(kE, kC, kF, kI, kR) && mmpxNoneEq4(kE, kB, kA, kG, kH)) { J = oD; L = oD; }

    // 2:1 and 1:2 slopes of constant colour.
    if (mmpxDiff(kH, kB)) {
        if (mmpxDiff(kH, kA) && mmpxDiff(kH, kE) && mmpxDiff(kH, kC)) {
            if (mmpxAllEq3(kH, kG, kF, kR) && mmpxNoneEq2(kH, kD, mmpxKeyAt(e + ivec2(2, -1)))) L = M;
            if (mmpxAllEq3(kH, kI, kD, kQ) && mmpxNoneEq2(kH, kF, mmpxKeyAt(e + ivec2(-2, -1)))) M = L;
        }
        if (mmpxDiff(kB, kI) && mmpxDiff(kB, kG) && mmpxDiff(kB, kE)) {
            if (mmpxAllEq3(kB, kA, kF, kR) && mmpxNoneEq2(kB, kD, mmpxKeyAt(e + ivec2(2, 1)))) J = K;
            if (mmpxAllEq3(kB, kC, kD, kQ) && mmpxNoneEq2(kB, kF, mmpxKeyAt(e + ivec2(-2, 1)))) K = J;
        }
    }

    if (mmpxDiff(kF, kD)) {
        if (mmpxDiff(kD, kI) && mmpxDiff(kD, kE) && mmpxDiff(kD, kC)) {
            if (mmpxAllEq3(kD, kA, kH, kS) && mmpxNoneEq2(kD, kB, mmpxKeyAt(e + ivec2(1, 2)))) J = L;
            if (mmpxAllEq3(kD, kG, kB, kP) && mmpxNoneEq2(kD, kH, mmpxKeyAt(e + ivec2(1, -2)))) L = J;
        }
        if (mmpxDiff(kF, kE) && mmpxDiff(kF, kA) && mmpxDiff(kF, kG)) {
            if (mmpxAllEq3(kF, kC, kH, kS) && mmpxNoneEq2(kF, kB, mmpxKeyAt(e + ivec2(-1, 2)))) K = M;
            if (mmpxAllEq3(kF, kI, kB, kP) && mmpxNoneEq2(kF, kH, mmpxKeyAt(e + ivec2(-1, -2)))) M = K;
        }
    }

    // The quadrant of the texel picks the neighbour it is drawn from.
    const ivec2 pick = quad.x < 0.5 ? (quad.y < 0.5 ? J : L) : (quad.y < 0.5 ? K : M);
    return fetchSmoothTexel(clamp(e + pick, mmpxRectMin, mmpxRectMax));
}

// ScaleFX, kernel 3. The bound texture is the ScaleFX result of the palette
// texture (sdlgpu_scalefx.cpp): its top rows are the texels, and under texel
// (x, y) at row y + textureSize.y is the label of its 3x3 pattern, packed as
// crn + 9 * mid per component over 80 (gs_scalefx.frag). The reading follows
// scalefx-pass4.glsl: the cell of each subpixel gives an offset from the texel.
const ivec2 SCALEFX_OFFSETS[9] = ivec2[9](ivec2(0, 0), ivec2(-1, 0), ivec2(-2, 0), ivec2(1, 0),
                                          ivec2(2, 0), ivec2(0, -1), ivec2(0, -2), ivec2(0, 1),
                                          ivec2(0, 2));

// Fetch a subpixel using a preloaded label for texel `e`.
vec4 scaleFxSubpixelWithLabel(ivec2 e, ivec2 fp, vec4 label, ivec2 rectMin, ivec2 rectMax) {
    const ivec4 k = ivec4(floor(label * 80.0 + 0.5));
    const ivec4 crn = k % ivec4(9);
    const ivec4 mid = k / ivec4(9);
    // Grid, row by row: corners and mids around the centre (which is 0).
    const int grid[9] = int[9](crn.x, mid.x, crn.y, mid.w, 0, mid.y, crn.w, mid.z, crn.z);
    const int cell = grid[fp.y * 3 + fp.x];
    return fetchSmoothTexel(clamp(e + SCALEFX_OFFSETS[cell], rectMin, rectMax));
}

// One subpixel of the 3x3 plane, sub in subpixels (already held to the rect).
vec4 scaleFxSubpixel(ivec2 sub, int labelRow, ivec2 rectMin, ivec2 rectMax) {
    const ivec2 e = sub / ivec2(3);
    const ivec2 fp = sub - ivec2(3) * e;
    const vec4 label = texelFetch(gsTexture, e + ivec2(0, labelRow), 0);
    return scaleFxSubpixelWithLabel(e, fp, label, rectMin, rectMax);
}

// Sharp bilinear over the 3x3 subpixel plane: the transition between two
// subpixels is one fragment wide (fwidth), and the four samples are held to
// subpixels 3*min .. 3*max+2 of the sprite's texel rectangle.
vec4 sampleScaleFx(vec2 texel) {
    const uint packedMin = uint(vTexelRect.x);
    const uint packedMax = uint(vTexelRect.y);
    const ivec2 rectMin = ivec2(int(packedMin & 1023u), int(packedMin >> 10u));
    const ivec2 rectMax = ivec2(int(packedMax & 1023u), int(packedMax >> 10u));
    const int labelRow = int(params.textureSize.y + 0.5);
    const bool tcc = (params.control.x & FLAG_TCC) != 0u;

    const vec2 sp = texel * 3.0;
    const vec2 outPerSub = 1.0 / max(fwidth(sp), vec2(1.0e-6));
    const vec2 base = floor(sp);
    const vec2 d = sp - base - 0.5;
    // Goes negative when outPerSub < 1 (2x and below), and clamp(d, -reach, reach)
    // would then have min > max, which is undefined. Zero there: a hard step.
    const vec2 reach = max(0.5 - 0.5 / outPerSub, vec2(0.0));
    const vec2 at = base + (d - clamp(d, -reach, reach)) * outPerSub + 0.5;
    const vec2 q = at - 0.5;
    const vec2 cell = floor(q);
    const vec2 g = q - cell;
    const ivec2 corner = ivec2(cell);
    const ivec2 lo = ivec2(3) * rectMin;
    const ivec2 hi = ivec2(3) * rectMax + ivec2(2);
    const ivec2 c0 = clamp(corner, lo, hi);
    const ivec2 c1 = clamp(corner + ivec2(1), lo, hi);

    // Fast paths: skip zero-weight taps, use unsigned scalar division by 3
    // (coordinates are clamped >= 0), and reuse label fetches when taps share
    // the same source texel (common at high internal scales).
    const bool needX = (c0.x != c1.x) && (g.x > 0.0);
    const bool needY = (c0.y != c1.y) && (g.y > 0.0);
    const int ex0 = int(uint(c0.x) / 3u);
    const int fx0 = c0.x - 3 * ex0;
    const int ey0 = int(uint(c0.y) / 3u);
    const int fy0 = c0.y - 3 * ey0;
    const ivec2 e00 = ivec2(ex0, ey0);
    const vec4 label00 = texelFetch(gsTexture, ivec2(ex0, ey0 + labelRow), 0);
    const vec4 s00 = scaleFxSubpixelWithLabel(e00, ivec2(fx0, fy0), label00, rectMin, rectMax);
    if (!needX && !needY)
        return s00;

    int ex1 = ex0;
    int fx1 = fx0;
    vec4 s10 = s00;
    if (needX) {
        ex1 = int(uint(c1.x) / 3u);
        fx1 = c1.x - 3 * ex1;
        const vec4 label10 = (ex1 == ex0) ? label00 : texelFetch(gsTexture, ivec2(ex1, ey0 + labelRow), 0);
        s10 = scaleFxSubpixelWithLabel(ivec2(ex1, ey0), ivec2(fx1, fy0), label10, rectMin, rectMax);
    }
    if (!needY) {
        const float wx0 = 1.0 - g.x;
        const float wx1 = g.x;
        const float alphaSum = wx0 * s00.a + wx1 * s10.a;
        vec3 rgb = wx0 * s00.rgb + wx1 * s10.rgb;
        if (tcc && alphaSum >= 1.0 / 512.0)
            rgb = (wx0 * s00.rgb * s00.a + wx1 * s10.rgb * s10.a) / alphaSum;
        return vec4(rgb, alphaSum);
    }

    const int ey1 = int(uint(c1.y) / 3u);
    const int fy1 = c1.y - 3 * ey1;
    const vec4 label01 = (ey1 == ey0) ? label00 : texelFetch(gsTexture, ivec2(ex0, ey1 + labelRow), 0);
    const vec4 s01 = scaleFxSubpixelWithLabel(ivec2(ex0, ey1), ivec2(fx0, fy1), label01, rectMin, rectMax);
    if (!needX) {
        const float wy0 = 1.0 - g.y;
        const float wy1 = g.y;
        const float alphaSum = wy0 * s00.a + wy1 * s01.a;
        vec3 rgb = wy0 * s00.rgb + wy1 * s01.rgb;
        if (tcc && alphaSum >= 1.0 / 512.0)
            rgb = (wy0 * s00.rgb * s00.a + wy1 * s01.rgb * s01.a) / alphaSum;
        return vec4(rgb, alphaSum);
    }

    const vec4 label11 = (ex1 == ex0) ? label01 : texelFetch(gsTexture, ivec2(ex1, ey1 + labelRow), 0);
    const vec4 s11 = scaleFxSubpixelWithLabel(ivec2(ex1, ey1), ivec2(fx1, fy1), label11, rectMin, rectMax);
    const vec4 w = vec4((1.0 - g.x) * (1.0 - g.y), g.x * (1.0 - g.y), (1.0 - g.x) * g.y, g.x * g.y);

    const float alphaSum = w.x * s00.a + w.y * s10.a + w.z * s01.a + w.w * s11.a;
    vec3 rgb = w.x * s00.rgb + w.y * s10.rgb + w.z * s01.rgb + w.w * s11.rgb;
    // Premultiplied when texel alpha counts, as sampleSmooth2d does.
    if (tcc && alphaSum >= 1.0 / 512.0)
        rgb = (w.x * s00.rgb * s00.a + w.y * s10.rgb * s10.a + w.z * s01.rgb * s01.a +
               w.w * s11.rgb * s11.a) / alphaSum;
    return vec4(rgb, alphaSum);
}
#endif

vec4 sampleTexture() {
    vec2 texel;
    if ((params.control.x & FLAG_FST) != 0u) {
        // UV is already in texels, at 1/16 precision.
        texel = vTexCoord;
    } else {
        // STQ: the GS divides per pixel, which is why Q is interpolated
        // separately rather than folded into gl_Position.
        const float q = abs(vQ) > 1.0e-8 ? vQ : 1.0;
        texel = (vTexCoord / q) * params.textureSize.xy;
    }

#ifdef DQ8_ENABLE_SMOOTH_2D
    if ((params.control.x & FLAG_SMOOTH_2D) != 0u) {
        const uint kernel = (params.control.x >> 8u) & 3u;
        if (kernel == SMOOTH_KERNEL_MMPX)
            return sampleMmpx(texel);
        if (kernel == SMOOTH_KERNEL_SCALEFX)
            return sampleScaleFx(texel);
        if (kernel == SMOOTH_KERNEL_SHARP)
            return sampleSmooth2d(texel, SHARP_STEEPNESS);
        return sampleSmooth2d(texel, 1.0);
    }
#endif

    const ivec2 texDim = textureSize(gsTexture, 0);

    if ((params.control.x & FLAG_NATIVE_GRID) != 0u) {
        // Move the coordinate to where the GS samples this native pixel:
        // GS pixel p covers host pixels [p*scale, (p+1)*scale) and is sampled
        // at the centre of the first. UVs are affine in a UV draw, so the
        // derivatives carry it exactly.
        // Integer arithmetic: a float divide by 3 lands just under a whole
        // number (600 / 3 -> 199.99998), so mod() returned 3 for plane 0 and
        // every copy at an odd scale read the next GS pixel there.
        const int scale = int((params.control.x >> 24u) & 15u);
        const ivec2 host = ivec2(gl_FragCoord.xy);
        const ivec2 plane = host % scale;
        const vec2 offset = -vec2(plane);
        texel += dFdx(texel) * offset.x + dFdy(texel) * offset.y;
        if (int(params.misc.y) == scale)
            g_plane = vec2(plane);
    }

    if ((params.control.x & FLAG_LINEAR) == 0u) {
        const vec2 base = floor(texel + POINT_SAMPLE_BIAS);
        return fetchTexelAt(ivec2(base), texel - base, texDim);
    }

    // An upscaled render target filtered across its own physical texels, as
    // a GS drawing at the higher resolution would: averaging native texels
    // instead brings every copy of the frame back down to native detail, and
    // DQ8 copies the whole frame to its display buffer bilinearly. Native-grid
    // copies keep their sub-sample plane and stay on the GS path below.
    const int sourceScale = max(int(params.misc.y), 1);
    if (sourceScale > 1 && g_plane.x < 0.0) {
        const vec2 physical = texel * float(sourceScale) - 0.5;
        const ivec2 first = ivec2(floor(physical));
        const vec2 weight = physical - vec2(first);
        const ivec2 scaledSize = ivec2(params.textureSize.xy) * sourceScale;
        if (uint(params.misc.z) == 0u &&
            ((params.control.w & 2u) == 0u) && ((params.control.w & 8u) == 0u) &&
            all(greaterThanEqual(first, ivec2(0))) && all(lessThan(first + 1, scaledSize))) {
            const ivec2 bound = min(scaledSize, texDim) - 1;
            const vec4 c00 = texelFetch(gsTexture, clamp(first, ivec2(0), bound), 0);
            const vec4 c10 = texelFetch(gsTexture, clamp(first + ivec2(1, 0), ivec2(0), bound), 0);
            const vec4 c01 = texelFetch(gsTexture, clamp(first + ivec2(0, 1), ivec2(0), bound), 0);
            const vec4 c11 = texelFetch(gsTexture, clamp(first + ivec2(1, 1), ivec2(0), bound), 0);
            return mix(mix(c00, c10, weight.x), mix(c01, c11, weight.x), weight.y);
        }
        vec4 taps[4];
        for (int i = 0; i < 4; ++i) {
            const ivec2 p = first + ivec2(i & 1, i >> 1);
            // Integer floor division: exact at odd scales (a float divide by
            // 3 can land below a whole number), and texels left of zero wrap
            // like the GS's.
            const ivec2 gsTexel = (p - (sourceScale - 1) * ivec2(lessThan(p, ivec2(0)))) / sourceScale;
            const vec2 sub = (vec2(p - gsTexel * sourceScale) + 0.5) / float(sourceScale);
            taps[i] = fetchTexelAt(gsTexel, sub, texDim);
        }
        return mix(mix(taps[0], taps[1], weight.x), mix(taps[2], taps[3], weight.x), weight.y);
    }

    // Bilinear about the texel centre, matching the GS's half-texel offset.
    vec2 base = texel - 0.5;
    // The GS weighs the four texels with 4 fractional bits. Copies through a
    // reinterpreted format depend on that: DQ8 moves a shadow mask into
    // alpha by copying CT16 halves with coordinates that drift by up to 1/16
    // texel, and a float weight of a few percent on the next row flips the
    // 1-bit alpha it carries. UV (2D) draws only; 3D keeps full precision.
    if ((params.control.x & FLAG_FST) != 0u)
        base = floor(base * 16.0 + 0.002) / 16.0;
    const vec2 fraction = fract(base);
    const ivec2 corner = ivec2(floor(base));
    const vec4 c00 = fetchTexel(corner, texDim);
    const vec4 c10 = fetchTexel(corner + ivec2(1, 0), texDim);
    const vec4 c01 = fetchTexel(corner + ivec2(0, 1), texDim);
    const vec4 c11 = fetchTexel(corner + ivec2(1, 1), texDim);
    return mix(mix(c00, c10, fraction.x), mix(c01, c11, fraction.x), fraction.y);
}

// TFX. The GS computes Ct * Cv >> 7 on 0..255 integers, so a vertex colour of
// 0x80 is unity. Both operands arrive here divided by 255, which leaves the
// product short by exactly 255/128 -- not 2, which would over-brighten every
// textured pixel by one part in 255.
const float TFX_SCALE = 255.0 / 128.0;

vec4 applyTextureFunction(vec4 texel, vec4 vertexColor) {
    const uint tfx = params.control.z;
    const bool useTextureAlpha = (params.control.x & FLAG_TCC) != 0u;
    vec4 result;

    if (tfx == TFX_DECAL) {
        result.rgb = texel.rgb;
        result.a = useTextureAlpha ? texel.a : vertexColor.a;
    } else if (tfx == TFX_HIGHLIGHT) {
        result.rgb = texel.rgb * vertexColor.rgb * TFX_SCALE + vertexColor.a;
        result.a = useTextureAlpha ? texel.a + vertexColor.a : vertexColor.a;
    } else if (tfx == TFX_HIGHLIGHT2) {
        result.rgb = texel.rgb * vertexColor.rgb * TFX_SCALE + vertexColor.a;
        result.a = useTextureAlpha ? texel.a : vertexColor.a;
    } else {
        result.rgb = texel.rgb * vertexColor.rgb * TFX_SCALE;
        result.a = useTextureAlpha ? texel.a * vertexColor.a * TFX_SCALE : vertexColor.a;
    }
    return clamp(result, 0.0, 1.0);
}

bool alphaTestPasses(float alpha) {
    if ((params.control.x & FLAG_ATE) == 0u)
        return true;

    // Compared as the GS does, on 0..255 integers.
    const int value = int(round(alpha * 255.0));
    const int reference = int(round(params.fog.w * 255.0));
    switch (params.control.y) {
    case ATST_NEVER: return false;
    case ATST_ALWAYS: return true;
    case ATST_LESS: return value < reference;
    case ATST_LEQUAL: return value <= reference;
    case ATST_EQUAL: return value == reference;
    case ATST_GEQUAL: return value >= reference;
    case ATST_GREATER: return value > reference;
    case ATST_NOTEQUAL: return value != reference;
    }
    return true;
}

#ifdef DQ8_FRAMEBUFFER_FETCH
ivec3 blendOperand(uint selector, ivec3 source, ivec3 destination) {
    return selector == 0u ? source : selector == 1u ? destination : ivec3(0);
}

vec4 blendPixel(vec4 color) {
    ivec4 source = ivec4(round(color * 255.0));
    ivec4 destination = ivec4(round(subpassLoad(gsDestination) * 255.0));
    const uint flags = params.blend.w;
    const uint psm = flags >> 8u;
    const bool ct16 = psm == 2u || psm == 10u;
    if (ct16) {
        destination.rgb = (destination.rgb >> 3) << 3;
        destination.a = destination.a >= 128 ? 128 : 0;
    } else if (psm == 1u) {
        destination.a = 128;
    }
    const uint test = params.blend.z;
    if (psm != 1u && (test & 16384u) != 0u &&
        ((destination.a >= 128) != ((test & 32768u) != 0u)))
        discard;
    if ((flags & 1u) != 0u && ((flags & 4u) == 0u || source.a >= 128)) {
        const uint equation = params.blend.x;
        const uint c = (equation >> 4u) & 3u;
        const int factor = c == 0u ? source.a : c == 1u ? destination.a : int(equation >> 8u);
        const ivec3 a = blendOperand(equation & 3u, source.rgb, destination.rgb);
        const ivec3 b = blendOperand((equation >> 2u) & 3u, source.rgb, destination.rgb);
        const ivec3 d = blendOperand((equation >> 6u) & 3u, source.rgb, destination.rgb);
        source.rgb = (((a - b) * factor) >> 7) + d;
    }
    source.rgb = (flags & 2u) != 0u ? clamp(source.rgb, ivec3(0), ivec3(255)) : (source.rgb & 255);
    if ((flags & 8u) != 0u && psm != 1u)
        source.a |= 128;
    const uvec4 mask = (uvec4(params.blend.y) >> uvec4(0u, 8u, 16u, 24u)) & 255u;
    source = ivec4((uvec4(source) & ~mask) | (uvec4(destination) & mask));
    if (ct16) {
        source.rgb = (source.rgb >> 3) << 3;
        source.a = source.a >= 128 ? 128 : 0;
    }
    return vec4(source) / 255.0;
}
#endif

void main() {
    vec4 color = vColor;
    if ((params.control.x & FLAG_TME) != 0u)
        color = applyTextureFunction(sampleTexture(), vColor);

    if (!alphaTestPasses(color.a))
        discard;

    if ((params.control.x & FLAG_FGE) != 0u)
        color.rgb = mix(params.fog.rgb, color.rgb, vFog);

    // The GS blend factor is A/128, not A/255. Fixed-function blending reads
    // the emitted alpha, so the scale is folded in here; params.misc.x is 1.0
    // whenever the alpha channel is written and must stay exact instead.
#ifdef DQ8_FRAMEBUFFER_FETCH
    outColor = blendPixel(color);
#else
    outColor = vec4(color.rgb, min(color.a * params.misc.x, 1.0));
#endif
}
