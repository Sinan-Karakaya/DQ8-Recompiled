#version 450

// gs_display.frag rewritten with only the operations the other passes already
// use on the TrimUI Smart Pro's PowerVR: unsigned integer arithmetic, no
// signed division, no textureSize (the sizes come in as a uniform) and no
// round(). The original composes nothing on that driver -- every pixel,
// alpha included, stays zero -- while the reinterpret and index-8 passes
// work. Same result as the original bit for bit: (s - c) * a / 255 truncates
// towards zero, which is c + (s - c) * a / 255 when s >= c and
// c - (c - s) * a / 255 otherwise.

layout(set = 2, binding = 0) uniform sampler2D circuit1Texture;
layout(set = 2, binding = 1) uniform sampler2D circuit2Texture;
layout(set = 3, binding = 0) uniform DisplayParams {
    uvec4 control; // scale code, half-height source, fixed alpha, background blend
    uvec4 circuit1; // native origin x/y, scaled output width/height
    uvec4 circuit2;
    uvec4 format; // PSM1, PSM2, ALP, BGCOLOR
    uvec4 sizes; // circuit 1 texture width/height, circuit 2 texture width/height
} params;
layout(location = 0) out vec4 outColor;

// The texel of a circuit's target for one output pixel. Codes 14 and 15 are
// the scales below one, three quarters and a half (GsScale::shaderCode).
uvec2 sourceTexel(uvec2 pixel, uvec2 origin) {
    uint code = params.control.x;
    uint times = code == 14u ? 3u : code == 15u ? 1u : code;
    uint over = code == 14u ? 4u : code == 15u ? 2u : 1u;
    uint nativeY = ((2u * pixel.y + 1u) * over) / (2u * times);
    uint sourceY = origin.y + (params.control.y != 0u ? nativeY / 2u : nativeY);
    return uvec2((2u * origin.x * times + over - 1u) / (2u * over) + pixel.x,
                 code >= 14u ? ((2u * sourceY + 1u) * times) / (2u * over)
                             : sourceY * times + pixel.y % times);
}

uvec4 readCircuit1(uvec2 pixel) {
    uvec2 sourcePixel = sourceTexel(pixel, params.circuit1.xy);
    if (sourcePixel.x >= params.sizes.x || sourcePixel.y >= params.sizes.y)
        return uvec4(0u);
    uvec4 color = uvec4(texelFetch(circuit1Texture, ivec2(sourcePixel), 0) * 255.0 + 0.5);
    uint psm = params.format.x;
    if (psm == 1u) color.a = 0u;
    else if (psm == 2u || psm == 10u) color.a = color.a >= 128u ? 128u : 0u;
    return color;
}

uvec3 readCircuit2(uvec2 pixel) {
    uvec2 sourcePixel = sourceTexel(pixel, params.circuit2.xy);
    if (sourcePixel.x >= params.sizes.z || sourcePixel.y >= params.sizes.w)
        return uvec3(0u);
    return uvec3(texelFetch(circuit2Texture, ivec2(sourcePixel), 0).rgb * 255.0 + 0.5);
}

uint mixChannel(uint c, uint s, uint alpha) {
    return s >= c ? c + ((s - c) * alpha) / 255u : c - ((c - s) * alpha) / 255u;
}

void main() {
    uvec2 pixel = uvec2(gl_FragCoord.xy);
    uint background = params.format.w;
    uvec3 color = uvec3(background, background >> 8u, background >> 16u) & 255u;
    if (params.control.w == 0u && pixel.x < params.circuit2.z && pixel.y < params.circuit2.w)
        color = readCircuit2(pixel);
    if (pixel.x < params.circuit1.z && pixel.y < params.circuit1.w) {
        uvec4 source = readCircuit1(pixel);
        uint alpha = params.control.z != 0u ? params.format.z : min(255u, source.a * 2u);
        color = uvec3(mixChannel(color.r, source.r, alpha), mixChannel(color.g, source.g, alpha),
                      mixChannel(color.b, source.b, alpha));
    }
    outColor = vec4(vec3(color) / 255.0, 1.0);
}
