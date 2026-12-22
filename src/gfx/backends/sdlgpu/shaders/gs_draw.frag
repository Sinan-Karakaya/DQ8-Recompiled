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

// DQ8_SPECIALIZED builds the variant the backend turns into one small shader
// per kind of draw: what `control` and `misc` say at run time below is fixed
// by the constant kVariant, so the driver drops every branch a draw does not
// take. On a small mobile GPU the general shader is about three times slower.
#ifdef DQ8_SPECIALIZED
#define COLOR_PRECISION mediump
// Every vertex has w = 1, so plain interpolation is linear in screen space.
layout(location = 0) in highp vec2 vTexCoord;
layout(location = 1) in highp float vQ;
layout(location = 2) in COLOR_PRECISION vec4 vColor;
layout(location = 3) in COLOR_PRECISION float vFog;
#else
#define COLOR_PRECISION
layout(location = 0) noperspective in vec2 vTexCoord;
layout(location = 1) noperspective in float vQ;
layout(location = 2) noperspective in vec4 vColor;
layout(location = 3) noperspective in float vFog;
#endif

layout(set = 2, binding = 0) uniform COLOR_PRECISION sampler2D gsTexture;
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
    //    scale rather than the GS's own resolution. SCALE_THREE_QUARTERS or
    //    SCALE_HALF when that target is smaller than the GS's.
    // zw: live-target format (1=CT24, 2=CT16) and TA0 | TA1<<8 | AEM<<16.
    vec4 misc;
    // ALPHA operands/FIX, FBMSK, TEST, ABE/COLCLAMP/PABE/FBA and framebuffer PSM.
    uvec4 blend;
} params;

layout(location = 0) out COLOR_PRECISION vec4 outColor;
#ifdef DQ8_SECOND_OUTPUT
// The same colour for another attachment of the pass. The backend writes the
// one it wants over this location (freezeVariant in sdlgpu_device.cpp).
layout(location = 7) out COLOR_PRECISION vec4 outSecond;
#endif

const uint FLAG_TME = 1u << 0u;
const uint FLAG_FST = 1u << 1u;
const uint FLAG_TCC = 1u << 2u;
const uint FLAG_FGE = 1u << 3u;
const uint FLAG_ATE = 1u << 4u;
const uint FLAG_LINEAR = 1u << 5u;
const uint FLAG_NATIVE_GRID = 1u << 6u;

#ifdef DQ8_SPECIALIZED
// Laid out by GsShaderVariant (sdlgpu_device.h).
layout(constant_id = 0) const uint kVariant = 0u;
const uint CONTROL = kVariant & 127u;
const uint ALPHA_TEST = (kVariant >> 7u) & 7u;
const uint TEXTURE_FUNCTION = (kVariant >> 10u) & 3u;
const uint WRAP_MODES = (kVariant >> 12u) & 15u;
const int SOURCE_SCALE = int((kVariant >> 16u) & 15u);
const uint SOURCE_FORMAT = (kVariant >> 20u) & 3u;
const int TARGET_SCALE = int((kVariant >> 22u) & 15u);
// The bound sampler wraps and filters bilinearly (see hardwareSampler in
// sdlgpu_backend.cpp for when that gives what the GS does).
const bool HARDWARE_SAMPLING = ((kVariant >> 26u) & 1u) != 0u;
#else
#define CONTROL params.control.x
#define ALPHA_TEST params.control.y
#define TEXTURE_FUNCTION params.control.z
#define WRAP_MODES params.control.w
#define SOURCE_SCALE max(int(params.misc.y), 1)
#define SOURCE_FORMAT uint(params.misc.z)
#define TARGET_SCALE int((params.control.x >> 24u) & 15u)
const bool HARDWARE_SAMPLING = false;
#endif

// GsScale::shaderCode() of the scales below one.
const int SCALE_THREE_QUARTERS = 14;
const int SCALE_HALF = 15;

bool isReduced(int scale) {
    return scale >= SCALE_THREE_QUARTERS;
}

float reducedFactor(int scale) {
    return scale == SCALE_HALF ? 0.5 : 0.75;
}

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

COLOR_PRECISION vec4 fetchTexelAt(ivec2 texel, vec2 subTexel) {
    const ivec2 size = ivec2(params.textureSize.xy);
    const uint wrapU = WRAP_MODES & 3u;
    const uint wrapV = (WRAP_MODES >> 2u) & 3u;
    const ivec4 region = ivec4(params.region);
    ivec2 wrapped = ivec2(wrapAxis(texel.x, wrapU, size.x, region.x, region.y),
                          wrapAxis(texel.y, wrapV, size.y, region.z, region.w));
    wrapped = clamp(wrapped, ivec2(0), size - 1);

    const int scale = SOURCE_SCALE;
    ivec2 physical = wrapped * scale;
    ivec2 extent = size * scale;
    if (isReduced(scale)) {
        physical = ivec2((vec2(wrapped) + clamp(subTexel, vec2(0.0), vec2(0.999))) * reducedFactor(scale));
        extent = max(ivec2(vec2(size) * reducedFactor(scale)), ivec2(1));
    } else if (scale > 1)
        physical += g_plane.x >= 0.0 ? ivec2(g_plane)
                                     : ivec2(clamp(subTexel, vec2(0.0), vec2(0.999)) * float(scale));
    // Within the bound texture too: an upscaled target's sub-pixels past the
    // GS's last sample may reach a texel beyond the target, which the CPU
    // side does not pad when the GS itself never reads it.
    const ivec2 bound = min(extent, textureSize(gsTexture, 0)) - 1;
    COLOR_PRECISION vec4 color = texelFetch(gsTexture, clamp(physical, ivec2(0), bound), 0);
    const uint format = SOURCE_FORMAT;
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

COLOR_PRECISION vec4 fetchTexel(ivec2 texel) {
    // Centre of the GS texel: the right point for a corner of a bilinear tap.
    return fetchTexelAt(texel, vec2(0.5));
}

// The GS interpolates texture coordinates in fixed point, so a 1:1 copy lands
// exactly on each texel; the host interpolates in float and can land a hair
// below, where floor() picks the previous texel. DQ8 copies every frame to
// its display buffer in 16-pixel strips, and that pulled 4-pixel groups of
// dialog borders one row out of line. Far below the GS's 1/16 texel
// precision, so no coordinate the GS could produce rounds differently.
const float POINT_SAMPLE_BIAS = 1.0 / 256.0;

COLOR_PRECISION vec4 sampleTexture() {
    vec2 texel;
    if ((CONTROL & FLAG_FST) != 0u) {
        // UV is already in texels, at 1/16 precision.
        texel = vTexCoord;
    } else {
        // STQ: the GS divides per pixel, which is why Q is interpolated
        // separately rather than folded into gl_Position.
        const float q = abs(vQ) > 1.0e-8 ? vQ : 1.0;
        texel = (vTexCoord / q) * params.textureSize.xy;
    }

    if (HARDWARE_SAMPLING) {
        // One filtered read in place of four plain ones; the 1/16 texel steps
        // of a UV draw are explained at the bilinear path below.
        if ((CONTROL & FLAG_FST) != 0u)
            texel = floor((texel - 0.5) * 16.0 + 0.002) / 16.0 + 0.5;
        return texture(gsTexture, texel * params.textureSize.zw);
    }

    if ((CONTROL & FLAG_NATIVE_GRID) != 0u) {
        // Move the coordinate to where the GS samples this native pixel:
        // GS pixel p covers host pixels [p*scale, (p+1)*scale) and is sampled
        // at the centre of the first. UVs are affine in a UV draw, so the
        // derivatives carry it exactly.
        // Integer arithmetic: a float divide by 3 lands just under a whole
        // number (600 / 3 -> 199.99998), so mod() returned 3 for plane 0 and
        // every copy at an odd scale read the next GS pixel there.
        const int scale = TARGET_SCALE;
        const ivec2 host = ivec2(gl_FragCoord.xy);
        const ivec2 plane = host % scale;
        const vec2 offset = -vec2(plane);
        texel += dFdx(texel) * offset.x + dFdy(texel) * offset.y;
        if (SOURCE_SCALE == scale)
            g_plane = vec2(plane);
    }

    if ((CONTROL & FLAG_LINEAR) == 0u) {
        const vec2 base = floor(texel + POINT_SAMPLE_BIAS);
        return fetchTexelAt(ivec2(base), texel - base);
    }

    // An upscaled render target filtered across its own physical texels, as
    // a GS drawing at the higher resolution would: averaging native texels
    // instead brings every copy of the frame back down to native detail, and
    // DQ8 copies the whole frame to its display buffer bilinearly. Native-grid
    // copies keep their sub-sample plane and stay on the GS path below.
    const int sourceScale = SOURCE_SCALE;
    if (isReduced(sourceScale)) {
        // The same across the fewer texels of a reduced target. Wrapping goes
        // by the GS position in the middle of each.
        const float factor = reducedFactor(sourceScale);
        const vec2 physical = texel * factor - 0.5;
        const vec2 first = floor(physical);
        const vec2 weight = physical - first;
        vec4 taps[4];
        for (int i = 0; i < 4; ++i) {
            const vec2 position = (first + vec2(i & 1, i >> 1) + 0.5) / factor;
            const vec2 gsTexel = floor(position);
            taps[i] = fetchTexelAt(ivec2(gsTexel), position - gsTexel);
        }
        return mix(mix(taps[0], taps[1], weight.x), mix(taps[2], taps[3], weight.x), weight.y);
    }
    if (sourceScale > 1 && g_plane.x < 0.0) {
        const vec2 physical = texel * float(sourceScale) - 0.5;
        const ivec2 first = ivec2(floor(physical));
        const vec2 weight = physical - vec2(first);
        vec4 taps[4];
        for (int i = 0; i < 4; ++i) {
            const ivec2 p = first + ivec2(i & 1, i >> 1);
            // Integer floor division: exact at odd scales (a float divide by
            // 3 can land below a whole number), and texels left of zero wrap
            // like the GS's.
            const ivec2 gsTexel = (p - (sourceScale - 1) * ivec2(lessThan(p, ivec2(0)))) / sourceScale;
            const vec2 sub = (vec2(p - gsTexel * sourceScale) + 0.5) / float(sourceScale);
            taps[i] = fetchTexelAt(gsTexel, sub);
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
    if ((CONTROL & FLAG_FST) != 0u)
        base = floor(base * 16.0 + 0.002) / 16.0;
    const COLOR_PRECISION vec2 fraction = fract(base);
    const ivec2 corner = ivec2(floor(base));
    const COLOR_PRECISION vec4 c00 = fetchTexel(corner);
    const COLOR_PRECISION vec4 c10 = fetchTexel(corner + ivec2(1, 0));
    const COLOR_PRECISION vec4 c01 = fetchTexel(corner + ivec2(0, 1));
    const COLOR_PRECISION vec4 c11 = fetchTexel(corner + ivec2(1, 1));
    return mix(mix(c00, c10, fraction.x), mix(c01, c11, fraction.x), fraction.y);
}

// TFX. The GS computes Ct * Cv >> 7 on 0..255 integers, so a vertex colour of
// 0x80 is unity. Both operands arrive here divided by 255, which leaves the
// product short by exactly 255/128 -- not 2, which would over-brighten every
// textured pixel by one part in 255.
const COLOR_PRECISION float TFX_SCALE = 255.0 / 128.0;

COLOR_PRECISION vec4 applyTextureFunction(COLOR_PRECISION vec4 texel, COLOR_PRECISION vec4 vertexColor) {
    const uint tfx = TEXTURE_FUNCTION;
    const bool useTextureAlpha = (CONTROL & FLAG_TCC) != 0u;
    COLOR_PRECISION vec4 result;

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

bool alphaTestPasses(COLOR_PRECISION float alpha) {
    if ((CONTROL & FLAG_ATE) == 0u)
        return true;

#ifdef DQ8_SPECIALIZED
    // The comparison below without leaving the 0..1 range: `reference` is
    // where rounding to 0..255 starts giving the GS's reference value.
    const COLOR_PRECISION float reference = params.fog.w - 0.5 / 255.0;
    const COLOR_PRECISION float next = params.fog.w + 0.5 / 255.0;
    switch (ALPHA_TEST) {
    case ATST_NEVER: return false;
    case ATST_ALWAYS: return true;
    case ATST_LESS: return alpha < reference;
    case ATST_LEQUAL: return alpha < next;
    case ATST_EQUAL: return alpha >= reference && alpha < next;
    case ATST_GEQUAL: return alpha >= reference;
    case ATST_GREATER: return alpha >= next;
    case ATST_NOTEQUAL: return alpha < reference || alpha >= next;
    }
    return true;
#else
    // Compared as the GS does, on 0..255 integers.
    const int value = int(round(alpha * 255.0));
    const int reference = int(round(params.fog.w * 255.0));
    switch (ALPHA_TEST) {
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
#endif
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
    COLOR_PRECISION vec4 color = vColor;
    if ((CONTROL & FLAG_TME) != 0u)
        color = applyTextureFunction(sampleTexture(), vColor);

    if (!alphaTestPasses(color.a))
        discard;

    if ((CONTROL & FLAG_FGE) != 0u) {
        const COLOR_PRECISION vec3 fogColor = params.fog.rgb;
        color.rgb = mix(fogColor, color.rgb, vFog);
    }

    // The GS blend factor is A/128, not A/255. Fixed-function blending reads
    // the emitted alpha, so the scale is folded in here; params.misc.x is 1.0
    // whenever the alpha channel is written and must stay exact instead.
#ifdef DQ8_FRAMEBUFFER_FETCH
    outColor = blendPixel(color);
#else
    const COLOR_PRECISION float alphaScale = params.misc.x;
    outColor = vec4(color.rgb, min(color.a * alphaScale, 1.0));
#endif
#ifdef DQ8_SECOND_OUTPUT
    outSecond = outColor;
#endif
}
