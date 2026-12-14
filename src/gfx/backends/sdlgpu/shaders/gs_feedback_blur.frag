#version 450

// Multi-stage recursive additive self-feedback blur for GS CT32 targets.
// Combines 1..4 sequential fullscreen additive passes (TFX_MODULATE, CLAMP,
// linear, no depth/alpha test) per ping-pong render pass with hardware bilinear
// fetches and zero intermediate copies.

layout(set = 2, binding = 0) uniform sampler2D srcTex;

layout(set = 3, binding = 0) uniform BlurParams {
    // xy: target size in GS pixels, z: scale, w: 0.5 / scale
    vec4 targetInfo;
    // x: passCount (1..4), y: tcc (0 or 1), z: fst (0 or 1), w: unused
    uvec4 flags;
    // Per-pass affine UV transform: uv = p * affine[i].xy + affine[i].zw (GS texels)
    vec4 affine[4];
    // Per-pass coverage rect in GS pixels: (x0, y0, x1, y1)
    vec4 rect[4];
    // Per-pass RGB * TFX_SCALE in xyz; A * TFX_SCALE (if tcc) or constant A in w
    vec4 weight[4];
} params;

layout(location = 0) out vec4 outColor;

bool inRect(int i, vec2 p) {
    vec4 r = params.rect[i];
    return p.x >= r.x && p.x < r.z && p.y >= r.y && p.y < r.w;
}

vec2 mapPass(int i, vec2 p) {
    vec4 a = params.affine[i];
    return p * a.xy + a.zw;
}

vec4 sampleSrc(vec2 uvGs) {
    vec2 size = params.targetInfo.xy;
    if (params.flags.z != 0u && params.targetInfo.z <= 1.0) {
        vec2 q = floor((uvGs - 0.5) * 16.0 + 0.002) / 16.0 + 0.5;
        return texture(srcTex, q / size);
    }
    return texture(srcTex, uvGs / size);
}

vec4 combinePass(int i, vec4 dst, vec4 src) {
    vec4 w = params.weight[i];
    vec4 modColor;
    modColor.rgb = clamp(src.rgb * w.rgb, 0.0, 1.0);
    modColor.a = (params.flags.y != 0u) ? clamp(src.a * w.a, 0.0, 1.0) : w.a;
    // GS fixed-function blend with blendEnabled: adds RGB (Cs*1 + Cd*1) and
    // stores source alpha directly (As*1 + Ad*0).
    return vec4(clamp(dst.rgb + modColor.rgb, 0.0, 1.0), modColor.a);
}

vec4 eval1(vec2 p) {
    vec4 d = sampleSrc(p);
    if (!inRect(0, p))
        return d;
    vec4 s = sampleSrc(mapPass(0, p));
    return combinePass(0, d, s);
}

vec4 eval2(vec2 p) {
    vec4 d = eval1(p);
    if (!inRect(1, p))
        return d;
    vec4 s = eval1(mapPass(1, p));
    return combinePass(1, d, s);
}

vec4 eval3(vec2 p) {
    vec4 d = eval2(p);
    if (!inRect(2, p))
        return d;
    vec4 s = eval2(mapPass(2, p));
    return combinePass(2, d, s);
}

void main() {
    float scale = params.targetInfo.z;
    ivec2 host = ivec2(gl_FragCoord.xy);
    vec2 gsPos = vec2(host) / scale;
    vec4 root = texelFetch(srcTex, host, 0);
    uint n = params.flags.x;

    vec4 d = root;
    if (inRect(0, gsPos)) {
        d = combinePass(0, d, sampleSrc(mapPass(0, gsPos)));
    }
    if (n >= 2u && inRect(1, gsPos)) {
        d = combinePass(1, d, eval1(mapPass(1, gsPos)));
    }
    if (n >= 3u && inRect(2, gsPos)) {
        d = combinePass(2, d, eval2(mapPass(2, gsPos)));
    }
    if (n >= 4u && inRect(3, gsPos)) {
        d = combinePass(3, d, eval3(mapPass(3, gsPos)));
    }
    outColor = d;
}
