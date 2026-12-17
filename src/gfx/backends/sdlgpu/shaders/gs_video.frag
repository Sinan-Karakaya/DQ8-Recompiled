#version 450
#extension GL_GOOGLE_include_directive : require

// Enhanced video, three passes over one shader; params.x picks the pass:
//   0  deblock: the frame at its own size, 8x8 block edges smoothed;
//   1  FSR 1 EASU: the deblocked frame at 2x;
//   2  FSR 1 RCAS: the 2x frame sharpened, written into the 2x texture, with
//      coordinates held to the 2x frame so the area outside repeats its edge.
// SDL3 GPU: fragment textures are set 2, uniforms set 3.
#define A_GPU 1
#define A_GLSL 1
#define FSR_EASU_F 1
#define FSR_RCAS_F 1
#include "../../../../../thirdparty/fsr1/ffx_a.h"
#include "../../../../../thirdparty/fsr1/ffx_fsr1.h"

layout(set = 2, binding = 0) uniform sampler2D sourceTexture;
layout(set = 3, binding = 0) uniform VideoParams {
    uvec4 params; // x = pass, y = frame width, z = frame height, in source pixels
} video;
layout(location = 0) out vec4 outColor;

const uint kPassDeblock = 0u;
const uint kPassEasu = 1u;

// FSR reads its input through gathers of one colour channel.
AF4 FsrEasuRF(AF2 p) { return textureGather(sourceTexture, p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(sourceTexture, p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(sourceTexture, p, 2); }

AF4 FsrRcasLoadF(ASU2 p) {
    ivec2 last = ivec2(video.params.yz) * 2 - 1;
    return texelFetch(sourceTexture, clamp(p, ivec2(0), last), 0);
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}

float maxChannel(vec3 v) { return max(max(v.r, v.g), v.b); }

// Position of the pixel at `k` along `axis`, keeping the other coordinate of pos.
ivec2 alongAxis(int axis, int k, ivec2 pos) {
    return axis == 0 ? ivec2(k, pos.y) : ivec2(pos.x, k);
}

// Correction that the block edge nearest to pos adds to pos, along one axis.
// Edges lie on multiples of 8 inside the frame. Each pixel touches at most one
// edge per axis: p1 p0 | q0 q1 are at e-2, e-1, e, e+1.
vec3 edgeCorrection(ivec2 pos, int axis) {
    int c = axis == 0 ? pos.x : pos.y;
    int frameSize = axis == 0 ? int(video.params.y) : int(video.params.z);
    int e = ((c + 2) / 8) * 8;
    if (e < c - 1 || e < 2 || e + 1 >= frameSize)
        return vec3(0.0);
    vec3 p1 = texelFetch(sourceTexture, alongAxis(axis, e - 2, pos), 0).rgb;
    vec3 p0 = texelFetch(sourceTexture, alongAxis(axis, e - 1, pos), 0).rgb;
    vec3 q0 = texelFetch(sourceTexture, alongAxis(axis, e, pos), 0).rgb;
    vec3 q1 = texelFetch(sourceTexture, alongAxis(axis, e + 1, pos), 0).rgb;
    vec3 d = q0 - p0;
    if (maxChannel(abs(d)) >= 20.0 / 255.0
        || maxChannel(abs(p1 - p0)) >= 8.0 / 255.0
        || maxChannel(abs(q1 - q0)) >= 8.0 / 255.0)
        return vec3(0.0);
    if (c == e - 1) return d * (3.0 / 8.0);
    if (c == e) return -d * (3.0 / 8.0);
    if (c == e - 2) return d * (1.0 / 8.0);
    return -d * (1.0 / 8.0); // c == e + 1
}

void deblock() {
    ivec2 pos = ivec2(gl_FragCoord.xy);
    vec4 src = texelFetch(sourceTexture, pos, 0);
    vec3 rgb = src.rgb + edgeCorrection(pos, 0) + edgeCorrection(pos, 1);
    outColor = vec4(clamp(rgb, 0.0, 1.0), src.a);
}

void easu() {
    AU4 con0;
    AU4 con1;
    AU4 con2;
    AU4 con3;
    float fw = float(video.params.y);
    float fh = float(video.params.z);
    FsrEasuCon(con0, con1, con2, con3, fw, fh, fw, fh, 2.0 * fw, 2.0 * fh);
    AF3 pix;
    FsrEasuF(pix, AU2(gl_FragCoord.xy), con0, con1, con2, con3);
    // Alpha is carried through unchanged: the deblocked texel nearest this pixel.
    outColor = vec4(pix, texelFetch(sourceTexture, ivec2(gl_FragCoord.xy) / 2, 0).a);
}

void rcas() {
    AU4 con;
    FsrRcasCon(con, 0.5);
    ivec2 last = ivec2(video.params.yz) * 2 - 1;
    ivec2 pos = clamp(ivec2(gl_FragCoord.xy), ivec2(0), last);
    AF1 r;
    AF1 g;
    AF1 b;
    FsrRcasF(r, g, b, AU2(pos), con);
    // Alpha is carried through unchanged from the texel at the clamped position.
    outColor = vec4(r, g, b, texelFetch(sourceTexture, pos, 0).a);
}

void main() {
    uint pass = video.params.x;
    if (pass == kPassDeblock)
        deblock();
    else if (pass == kPassEasu)
        easu();
    else
        rcas();
}
