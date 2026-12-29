#version 450

// Expands an indexed texture from the CT32 target that drew it, sparing a
// readback. Every format fills the same 256-byte blocks, so a texel is found
// by its block, the CT32 pixel within that block, and the bits of that pixel.

layout(set = 2, binding = 0) uniform sampler2D target;
layout(set = 2, binding = 1) uniform sampler2D palette;
// One texel per texel of a page of the indexed format, built from the CPU
// swizzle tables. R: block within the page. G: pixel within the block, x in
// bits 0-2 and y in bits 3-5. B: byte of the pixel. A: 0 for the low nibble
// of that byte, 1 for the high one, 2 for all of it.
layout(set = 2, binding = 2) uniform sampler2D placement;
layout(set = 3, binding = 0) uniform IndexParams {
    // x: base block, y: pages per row, zw: log2 of a page's width and height
    uvec4 source;
    // x: base page, y: pages per row, z: resolution scale
    uvec4 held;
} params;
layout(location = 0) out vec4 outColor;

uvec4 bytesAt(sampler2D source, ivec2 position) {
    return uvec4(round(texelFetch(source, position, 0) * 255.0));
}

void main() {
    uvec2 p = uvec2(gl_FragCoord.xy);
    uvec2 cell = p >> params.source.zw;
    uvec4 place = bytesAt(placement, ivec2(p & ((uvec2(1u) << params.source.zw) - 1u)));
    // Adding the block carries a base inside a page over into the next one.
    uint block = params.source.x + (cell.y * params.source.y + cell.x) * 32u + place.r;
    uint relative = ((block >> 5u) + 512u - params.held.x) & 511u;
    uvec2 origin = uvec2((relative % params.held.y) * 64u, (relative / params.held.y) * 32u);
    origin += 8u * uvec2((block & 1u) | ((block >> 1u) & 2u) | ((block >> 2u) & 4u),
                         ((block >> 1u) & 1u) | ((block >> 2u) & 2u));
    origin += uvec2(place.g & 7u, place.g >> 3u);
    // An upscaled target is read at each GS pixel's sample point, the first
    // physical pixel of its block.
    uint index = bytesAt(target, ivec2(origin * max(params.held.z, 1u)))[place.b];
    if (place.a == 0u)
        index &= 15u;
    else if (place.a == 1u)
        index >>= 4u;
    outColor = texelFetch(palette, ivec2(index, 0), 0);
}
