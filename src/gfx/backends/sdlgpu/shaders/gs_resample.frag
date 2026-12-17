#version 450

// SDL3 GPU: fragment textures are set 2, uniforms set 3.
layout(set = 2, binding = 0) uniform sampler2D sourceTexture;
layout(set = 3, binding = 0) uniform ResampleParams {
    vec4 sizes; // xy = source pixels, zw = destination pixels
} params;
layout(location = 0) out vec4 outColor;

// Each destination pixel is the average of the source area it covers.
void main() {
    vec2 ratio = params.sizes.xy / params.sizes.zw;
    vec2 begin = floor(gl_FragCoord.xy) * ratio;
    vec2 end = min(begin + ratio, params.sizes.xy);
    ivec2 first = ivec2(floor(begin));
    ivec2 last = ivec2(ceil(end)) - 1;
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (int y = first.y; y <= last.y; ++y) {
        float wy = max(min(end.y, float(y + 1)) - max(begin.y, float(y)), 0.0);
        for (int x = first.x; x <= last.x; ++x) {
            float wx = max(min(end.x, float(x + 1)) - max(begin.x, float(x)), 0.0);
            sum += texelFetch(sourceTexture, ivec2(x, y), 0).rgb * (wx * wy);
            total += wx * wy;
        }
    }
    outColor = vec4(sum / total, 1.0);
}
