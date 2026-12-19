#version 450

// Diagnosis only (DQ8_GFX_DISPLAY_SHADER=solid): the display composition's
// pipeline and pass with a shader that writes one colour, opaque magenta.
// If this too leaves the picture empty, the pass is at fault, not the maths.

layout(set = 2, binding = 0) uniform sampler2D circuit1Texture;
layout(set = 2, binding = 1) uniform sampler2D circuit2Texture;
layout(set = 3, binding = 0) uniform DisplayParams {
    uvec4 control;
    uvec4 circuit1;
    uvec4 circuit2;
    uvec4 format;
    uvec4 sizes;
} params;
layout(location = 0) out vec4 outColor;

void main() {
    outColor = vec4(1.0, 0.0, 1.0, 1.0);
}
