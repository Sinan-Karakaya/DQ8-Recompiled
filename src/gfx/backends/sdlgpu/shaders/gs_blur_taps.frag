#version 450

// Several layers of a DQ8 blur in one pass.
//
// The game blurs a buffer by drawing it over itself: each layer adds the whole
// buffer, moved a few pixels and dimmed, to what the layer before left. Drawn
// one by one, every layer needs a copy of the buffer and a render pass. Here a
// pixel works out the layers itself: what layer n leaves at p is what layer
// n - 1 left there plus what it left where layer n samples for p, and so down
// to the buffer as it was. That is 2^n reads of it for n layers.
//
// Positions are GS pixels, as the GS interpolates them.

// Laid out by GsShaderVariant (sdlgpu_device.h): the number of layers in the
// lowest three bits, the target's scale at bit 16.
precision highp float;

layout(constant_id = 0) const uint kVariant = 0u;
const uint LAYERS = kVariant & 7u;
const uint SCALE = (kVariant >> 16u) & 15u;
const bool REDUCED = SCALE >= 14u;
const highp float FACTOR = SCALE == 15u ? 0.5 : SCALE == 14u ? 0.75 : 1.0;

layout(location = 0) in highp vec2 vPosition;

layout(set = 2, binding = 0) uniform mediump sampler2D gsTexture;

struct Layer {
    highp vec4 map;     // texel = position * xy + zw
    highp vec4 area;    // the pixels it draws: x0, y0, x1, y1
    mediump vec4 color; // 1 leaves the sample as it is
};
layout(set = 3, binding = 0) uniform FragmentParams {
    Layer layers[4];
} params;

layout(location = 0) out mediump vec4 outColor;

mediump vec4 layer0(highp vec2 position) {
    return texture(gsTexture, (position + 0.5) * FACTOR / vec2(textureSize(gsTexture, 0)));
}

highp vec2 source(int layer, highp vec2 position) {
    highp vec2 texel = position * params.layers[layer].map.xy + params.layers[layer].map.zw - 0.5;
    // The GS weighs texels in sixteenths.
    return REDUCED ? texel : floor(texel * 16.0 + 0.002) / 16.0;
}

mediump vec4 add(int layer, highp vec2 position, mediump vec4 below, mediump vec4 moved) {
    const highp vec4 area = params.layers[layer].area;
    if (any(lessThan(position, area.xy)) || any(greaterThanEqual(position, area.zw)))
        return below;
    // Each layer was stored in eight bits before the next one read it.
    const mediump vec4 dimmed = moved * params.layers[layer].color;
    return vec4(min(floor((below.rgb + dimmed.rgb) * 255.0 + 0.5) / 255.0, 1.0), min(dimmed.a, 1.0));
}

mediump vec4 layer1(highp vec2 p) { return add(0, p, layer0(p), layer0(source(0, p))); }
mediump vec4 layer2(highp vec2 p) { return add(1, p, layer1(p), layer1(source(1, p))); }
mediump vec4 layer3(highp vec2 p) { return add(2, p, layer2(p), layer2(source(2, p))); }
mediump vec4 layer4(highp vec2 p) { return add(3, p, layer3(p), layer3(source(3, p))); }

void main() {
    outColor = LAYERS == 2u ? layer2(vPosition) : LAYERS == 3u ? layer3(vPosition) : layer4(vPosition);
}
