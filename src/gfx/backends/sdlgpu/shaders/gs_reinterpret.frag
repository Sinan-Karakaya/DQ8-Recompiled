#version 450

// Moves GS pages between render targets that a texture copy cannot serve:
// between CT32 and CT16 views of the same bytes, and between an upscaled target
// and one pixel per GS pixel.

layout(set = 2, binding = 0) uniform sampler2D sourceTexture;
layout(set = 3, binding = 0) uniform ReinterpretParams {
    uvec4 control; // x: MODE_*, y: resolution scale
    // Where the source is relative to the destination: in page cells for the
    // two reinterpretations, in GS pixels for MODE_NATIVE.
    ivec4 offset;
} params;
layout(location = 0) out vec4 outColor;

const uint MODE_TO_CT32 = 0u;
const uint MODE_TO_CT16 = 1u;
const uint MODE_NATIVE = 2u;
const uint MODE_SPREAD = 3u;

// An upscaled target is reinterpreted one sub-sample plane at a time: GS
// pixel p of the destination takes sample `sub` of the source pixel holding
// its bytes, so a CT32 -> CT16 -> CT32 round trip keeps every sample exact.
uint g_scale;
uvec2 g_sub;

uvec4 fetchBytes(ivec2 position) {
    return uvec4(round(texelFetch(sourceTexture, position * int(g_scale) + ivec2(g_sub), 0) * 255.0));
}

uint pack16(uvec4 color) {
    return (color.r >> 3u) | ((color.g >> 3u) << 5u) |
           ((color.b >> 3u) << 10u) | (color.a >= 128u ? 32768u : 0u);
}

void main() {
    g_scale = max(params.control.y, 1u);
    uvec2 physical = uvec2(gl_FragCoord.xy);
    if (params.control.x == MODE_NATIVE) {
        // A GS pixel's sample point is the first physical pixel of its block.
        g_sub = uvec2(0u);
        outColor = vec4(fetchBytes(ivec2(physical) + params.offset.xy)) / 255.0;
        return;
    }
    uvec2 p = physical / g_scale;
    if (params.control.x == MODE_SPREAD) {
        outColor = texelFetch(sourceTexture, ivec2(p), 0);
        return;
    }
    g_sub = physical % g_scale;
    uvec4 result;
    if (params.control.x == MODE_TO_CT16) {
        // CT16's x bit 3 selects a halfword. Its remaining page bits are
        // CT32's page bits with x[3:5] and y[3:5] exchanged. A page is 64
        // pixels wide in both; a 64-row CT16 page is a 32-row CT32 page.
        ivec2 cell = ivec2(p >> 6u) + params.offset.xy;
        uvec2 local = p & 63u;
        uvec2 inPage = uvec2((local.x & 7u) | (local.y & 56u), (local.y & 7u) | ((local.x & 48u) >> 1u));
        uvec4 bytes = fetchBytes(cell * ivec2(64, 32) + ivec2(inPage));
        uint word = bytes.r | (bytes.g << 8u) | (bytes.b << 16u) | (bytes.a << 24u);
        uint halfword = (word >> ((local.x & 8u) * 2u)) & 65535u;
        uvec3 rgb = uvec3(halfword, halfword >> 5u, halfword >> 10u) & 31u;
        result = uvec4((rgb << 3u) | (rgb >> 2u), (halfword & 32768u) >> 8u);
    } else {
        ivec2 cell = ivec2(p.x >> 6u, p.y >> 5u) + params.offset.xy;
        uvec2 local = p & uvec2(63u, 31u);
        uvec2 inPage = uvec2((local.x & 7u) | ((local.y & 24u) << 1u), (local.y & 7u) | (local.x & 56u));
        ivec2 source = cell * 64 + ivec2(inPage);
        uint word = pack16(fetchBytes(source)) | (pack16(fetchBytes(source + ivec2(8, 0))) << 16u);
        result = uvec4(word, word >> 8u, word >> 16u, word >> 24u) & 255u;
    }
    outColor = vec4(result) / 255.0;
}
