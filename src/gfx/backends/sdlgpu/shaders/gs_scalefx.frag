#version 450

/*
	ScaleFX - Passes 0 to 3, merged into one fragment shader
	by Sp00kyFox, 2017-03-01

Filter:	Nearest
Scale:	1x

ScaleFX is an edge interpolation algorithm specialized in pixel art. It was
originally intended as an improvement upon Scale3x but became a new filter in
its own right.
ScaleFX interpolates edges up to level 6 and makes smooth transitions between
different slopes. The filtered picture will only consist of colours present
in the original.

Copyright (c) 2016 Sp00kyFox - ScaleFX@web.de

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

DQ8Recomp port: the four GLSL passes of ScaleFX (scalefx-pass0..3.glsl)
become four render passes of this shader, selected by params.x. The sampling
is texelFetch with coordinates clamped to the texture, which is the same as
the clamp-to-edge sampler the original relies on. The parameters are fixed at
the values the original shipped with: SFX_CLR 0.5, SFX_SAA 1, SFX_SCN 1.

Pass 0 (metric): distance from each texel to its neighbours A, B, C, F.
Pass 1 (strength): corner strength from the metric.
Pass 2 (junction): edge and corner decisions. Reads the metric from the
    texture in binding 1 (the pass 0 output), the strength from binding 0.
Pass 3 (labels): one label per texel, (crn + 9*mid) / 80, written below the
    source. The top half of the 2x-high target is the source itself. Reads
    the junctions from binding 0 and the source from binding 1.

SDL3 GPU: fragment textures are set 2, uniforms set 3.
*/

layout(set = 2, binding = 0) uniform sampler2D inputTexture;
layout(set = 2, binding = 1) uniform sampler2D secondTexture;
layout(set = 3, binding = 0) uniform ScaleFxParams {
    uvec4 params; // x = pass, y = texture width, z = texture height, w = 1 when texel alpha counts
} fx;
layout(location = 0) out vec4 outColor;

const float SFX_CLR = 0.5;
const float SFX_SAA = 1.0;
const float SFX_SCN = 1.0;

#define GE(x, y) (1. - step(x, y))
#define LE(x, y) (1. - step(y, x))
#define LEQ(x, y) step(x, y)
#define NOT(x) (1. - (x))

ivec2 textureLast() { return ivec2(fx.params.yz) - 1; }

vec4 inTexel(ivec2 p) { return texelFetch(inputTexture, clamp(p, ivec2(0), textureLast()), 0); }
vec4 secTexel(ivec2 p) { return texelFetch(secondTexture, clamp(p, ivec2(0), textureLast()), 0); }

// Reference: http://www.compuphase.com/cmetric.htm
float dist(vec3 A, vec3 B) {
    float r = 0.5 * (A.r + B.r);
    vec3 d = A - B;
    vec3 c = vec3(2. + r, 4., 3. - r);
    return sqrt(dot(c * d, d)) / 3.;
}

// Alpha as the PS2 writes it: 128 is opaque. Without alpha every texel is opaque.
float alphaWeight(float a) {
    return fx.params.w != 0u ? min(a * 255.0 / 128.0, 1.0) : 1.0;
}

// Pass 0 distance: the colours premultiplied by alpha, and the alpha difference.
float texelDist(vec4 P, vec4 Q) {
    float ap = alphaWeight(P.a);
    float aq = alphaWeight(Q.a);
    return max(dist(P.rgb * ap, Q.rgb * aq), abs(ap - aq));
}

vec4 passMetric() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 E = inTexel(p);
    vec4 A = inTexel(p + ivec2(-1, -1));
    vec4 B = inTexel(p + ivec2(0, -1));
    vec4 C = inTexel(p + ivec2(1, -1));
    vec4 F = inTexel(p + ivec2(1, 0));
    return vec4(texelDist(E, A), texelDist(E, B), texelDist(E, C), texelDist(E, F));
}

// Corner strength, from the distance d and the two metric pairs a and b.
float str(float d, vec2 a, vec2 b) {
    float diff = a.x - a.y;
    float wght1 = max(SFX_CLR - d, 0.) / SFX_CLR;
    float wght2 = clamp((1. - d) + (min(a.x, b.x) + a.x > min(a.y, b.y) + a.y ? diff : -diff), 0., 1.);
    return (SFX_SAA == 1. || 2. * d < a.x + a.y) ? (wght1 * wght2) * (a.x * a.y) : 0.;
}

vec4 passStrength() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 A = inTexel(p + ivec2(-1, -1)), B = inTexel(p + ivec2(0, -1));
    vec4 D = inTexel(p + ivec2(-1, 0)), E = inTexel(p), F = inTexel(p + ivec2(1, 0));
    vec4 G = inTexel(p + ivec2(-1, 1)), H = inTexel(p + ivec2(0, 1)), I = inTexel(p + ivec2(1, 1));
    vec4 res;
    res.x = str(D.z, vec2(D.w, E.y), vec2(A.w, D.y));
    res.y = str(F.x, vec2(E.w, E.y), vec2(B.w, F.y));
    res.z = str(H.z, vec2(E.w, H.y), vec2(H.w, I.y));
    res.w = str(H.x, vec2(D.w, H.y), vec2(G.w, G.y));
    return res;
}

// Corner dominance at junctions.
vec4 dom(vec3 x, vec3 y, vec3 z, vec3 w) {
    return 2. * vec4(x.y, y.y, z.y, w.y) - (vec4(x.x, y.x, z.x, w.x) + vec4(x.z, y.z, z.z, w.z));
}

// Necessary but not sufficient junction condition for orthogonal edges.
float junctionClear(vec2 crn, vec2 a, vec2 b) {
    return (crn.x >= max(min(a.x, a.y), min(b.x, b.y))) && (crn.y >= max(min(a.x, b.y), min(b.x, a.y))) ? 1. : 0.;
}

vec4 passJunction() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    // Metric from pass 0 (binding 1), strength from pass 1 (binding 0).
    vec4 A = secTexel(p + ivec2(-1, -1)), B = secTexel(p + ivec2(0, -1));
    vec4 D = secTexel(p + ivec2(-1, 0)), E = secTexel(p), F = secTexel(p + ivec2(1, 0));
    vec4 G = secTexel(p + ivec2(-1, 1)), H = secTexel(p + ivec2(0, 1)), I = secTexel(p + ivec2(1, 1));
    vec4 As = inTexel(p + ivec2(-1, -1)), Bs = inTexel(p + ivec2(0, -1)), Cs = inTexel(p + ivec2(1, -1));
    vec4 Ds = inTexel(p + ivec2(-1, 0)), Es = inTexel(p), Fs = inTexel(p + ivec2(1, 0));
    vec4 Gs = inTexel(p + ivec2(-1, 1)), Hs = inTexel(p + ivec2(0, 1)), Is = inTexel(p + ivec2(1, 1));

    // strength & dominance junctions
    vec4 jSx = vec4(As.z, Bs.w, Es.x, Ds.y), jDx = dom(As.yzw, Bs.zwx, Es.wxy, Ds.xyz);
    vec4 jSy = vec4(Bs.z, Cs.w, Fs.x, Es.y), jDy = dom(Bs.yzw, Cs.zwx, Fs.wxy, Es.xyz);
    vec4 jSz = vec4(Es.z, Fs.w, Is.x, Hs.y), jDz = dom(Es.yzw, Fs.zwx, Is.wxy, Hs.xyz);
    vec4 jSw = vec4(Ds.z, Es.w, Hs.x, Gs.y), jDw = dom(Ds.yzw, Es.zwx, Hs.wxy, Gs.xyz);

    // majority vote for ambiguous dominance junctions
    vec4 zero4 = vec4(0.);
    vec4 jx = min(GE(jDx, zero4) * (LEQ(jDx.yzwx, zero4) * LEQ(jDx.wxyz, zero4) + GE(jDx + jDx.zwxy, jDx.yzwx + jDx.wxyz)), 1.);
    vec4 jy = min(GE(jDy, zero4) * (LEQ(jDy.yzwx, zero4) * LEQ(jDy.wxyz, zero4) + GE(jDy + jDy.zwxy, jDy.yzwx + jDy.wxyz)), 1.);
    vec4 jz = min(GE(jDz, zero4) * (LEQ(jDz.yzwx, zero4) * LEQ(jDz.wxyz, zero4) + GE(jDz + jDz.zwxy, jDz.yzwx + jDz.wxyz)), 1.);
    vec4 jw = min(GE(jDw, zero4) * (LEQ(jDw.yzwx, zero4) * LEQ(jDw.wxyz, zero4) + GE(jDw + jDw.zwxy, jDw.yzwx + jDw.wxyz)), 1.);

    // inject strength without creating new contradictions
    vec4 res;
    res.x = min(jx.z + NOT(jx.y) * NOT(jx.w) * GE(jSx.z, 0.) * (jx.x + GE(jSx.x + jSx.z, jSx.y + jSx.w)), 1.);
    res.y = min(jy.w + NOT(jy.z) * NOT(jy.x) * GE(jSy.w, 0.) * (jy.y + GE(jSy.y + jSy.w, jSy.x + jSy.z)), 1.);
    res.z = min(jz.x + NOT(jz.w) * NOT(jz.y) * GE(jSz.x, 0.) * (jz.z + GE(jSz.x + jSz.z, jSz.y + jSz.w)), 1.);
    res.w = min(jw.y + NOT(jw.x) * NOT(jw.z) * GE(jSw.y, 0.) * (jw.w + GE(jSw.y + jSw.w, jSw.x + jSw.z)), 1.);

    // single pixel & end of line detection
    res = min(res * (vec4(jx.z, jy.w, jz.x, jw.y) + NOT(res.wxyz * res.yzwx)), 1.);

    // output
    vec4 clr;
    clr.x = junctionClear(vec2(D.z, E.x), vec2(D.w, E.y), vec2(A.w, D.y));
    clr.y = junctionClear(vec2(F.x, E.z), vec2(E.w, E.y), vec2(B.w, F.y));
    clr.z = junctionClear(vec2(H.z, I.x), vec2(E.w, H.y), vec2(H.w, I.y));
    clr.w = junctionClear(vec2(H.x, G.z), vec2(D.w, H.y), vec2(G.w, G.y));

    vec4 h = vec4(min(D.w, A.w), min(E.w, B.w), min(E.w, H.w), min(D.w, G.w));
    vec4 v = vec4(min(E.y, D.y), min(E.y, F.y), min(H.y, I.y), min(H.y, G.y));
    vec4 orient = GE(h + vec4(D.w, E.w, E.w, D.w), v + vec4(E.y, E.y, H.y, H.y)); // orientation
    vec4 hori = LE(h, v) * clr; // horizontal edges
    vec4 vert = GE(h, v) * clr; // vertical edges

    return (res + 2. * hori + 4. * vert + 8. * orient) / 15.;
}

// Extract the first bool4 from float4 - corners.
bvec4 loadCorn(vec4 x) { return bvec4(floor(mod(x * 15. + 0.5, 2.))); }
// Second bool4 - horizontal edges.
bvec4 loadHori(vec4 x) { return bvec4(floor(mod(x * 7.5 + 0.25, 2.))); }
// Third bool4 - vertical edges.
bvec4 loadVert(vec4 x) { return bvec4(floor(mod(x * 3.75 + 0.125, 2.))); }
// Fourth bool4 - orientation.
bvec4 loadOr(vec4 x) { return bvec4(floor(mod(x * 1.875 + 0.0625, 2.))); }

// Pass 3. The top half of the target is the source; the labels go below it.
vec4 passLabels() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    int h = int(fx.params.z);
    if (p.y < h)
        return secTexel(p);
    ivec2 q = ivec2(p.x, p.y - h);

    /*	grid		corners		mids
          B		x   y	  	  x
        D E F				w   y
          H		w   z	  	  z
    */
    vec4 E = inTexel(q);
    vec4 D = inTexel(q + ivec2(-1, 0)), D0 = inTexel(q + ivec2(-2, 0)), D1 = inTexel(q + ivec2(-3, 0));
    vec4 F = inTexel(q + ivec2(1, 0)), F0 = inTexel(q + ivec2(2, 0)), F1 = inTexel(q + ivec2(3, 0));
    vec4 B = inTexel(q + ivec2(0, -1)), B0 = inTexel(q + ivec2(0, -2)), B1 = inTexel(q + ivec2(0, -3));
    vec4 H = inTexel(q + ivec2(0, 1)), H0 = inTexel(q + ivec2(0, 2)), H1 = inTexel(q + ivec2(0, 3));

    // extract data
    bvec4 Ec = loadCorn(E), Eh = loadHori(E), Ev = loadVert(E), Eo = loadOr(E);
    bvec4 Dc = loadCorn(D), Dh = loadHori(D), Do = loadOr(D), D0c = loadCorn(D0), D0h = loadHori(D0), D1h = loadHori(D1);
    bvec4 Fc = loadCorn(F), Fh = loadHori(F), Fo = loadOr(F), F0c = loadCorn(F0), F0h = loadHori(F0), F1h = loadHori(F1);
    bvec4 Bc = loadCorn(B), Bv = loadVert(B), Bo = loadOr(B), B0c = loadCorn(B0), B0v = loadVert(B0), B1v = loadVert(B1);
    bvec4 Hc = loadCorn(H), Hv = loadVert(H), Ho = loadOr(H), H0c = loadCorn(H0), H0v = loadVert(H0), H1v = loadVert(H1);

    // lvl1 corners (hori, vert)
    bool lvl1x = Ec.x && (Dc.z || Bc.z || SFX_SCN == 1.);
    bool lvl1y = Ec.y && (Fc.w || Bc.w || SFX_SCN == 1.);
    bool lvl1z = Ec.z && (Fc.x || Hc.x || SFX_SCN == 1.);
    bool lvl1w = Ec.w && (Dc.y || Hc.y || SFX_SCN == 1.);
    // lvl2 mid (left, right / up, down)
    bvec2 lvl2x = bvec2((Ec.x && Eh.y) && Dc.z, (Ec.y && Eh.x) && Fc.w);
    bvec2 lvl2y = bvec2((Ec.y && Ev.z) && Bc.w, (Ec.z && Ev.y) && Hc.x);
    bvec2 lvl2z = bvec2((Ec.w && Eh.z) && Dc.y, (Ec.z && Eh.w) && Fc.x);
    bvec2 lvl2w = bvec2((Ec.x && Ev.w) && Bc.z, (Ec.w && Ev.x) && Hc.y);
    // lvl3 corners (hori, vert)
    bvec2 lvl3x = bvec2(lvl2x.y && (Dh.y && Dh.x) && Fh.z, lvl2w.y && (Bv.w && Bv.x) && Hv.z);
    bvec2 lvl3y = bvec2(lvl2x.x && (Fh.x && Fh.y) && Dh.w, lvl2y.y && (Bv.z && Bv.y) && Hv.w);
    bvec2 lvl3z = bvec2(lvl2z.x && (Fh.w && Fh.z) && Dh.x, lvl2y.x && (Hv.y && Hv.z) && Bv.x);
    bvec2 lvl3w = bvec2(lvl2z.y && (Dh.z && Dh.w) && Fh.y, lvl2w.x && (Hv.x && Hv.w) && Bv.y);
    // lvl4 corners (hori, vert)
    bvec2 lvl4x = bvec2((Dc.x && Dh.y && Eh.x && Eh.y && Fh.x && Fh.y) && (D0c.z && D0h.w), (Bc.x && Bv.w && Ev.x && Ev.w && Hv.x && Hv.w) && (B0c.z && B0v.y));
    bvec2 lvl4y = bvec2((Fc.y && Fh.x && Eh.y && Eh.x && Dh.y && Dh.x) && (F0c.w && F0h.z), (Bc.y && Bv.z && Ev.y && Ev.z && Hv.y && Hv.z) && (B0c.w && B0v.x));
    bvec2 lvl4z = bvec2((Fc.z && Fh.w && Eh.z && Eh.w && Dh.z && Dh.w) && (F0c.x && F0h.y), (Hc.z && Hv.y && Ev.z && Ev.y && Bv.z && Bv.y) && (H0c.x && H0v.w));
    bvec2 lvl4w = bvec2((Dc.w && Dh.z && Eh.w && Eh.z && Fh.w && Fh.z) && (D0c.y && D0h.x), (Hc.w && Hv.x && Ev.w && Ev.x && Bv.w && Bv.x) && (H0c.y && H0v.z));
    // lvl5 mid (left, right / up, down)
    bvec2 lvl5x = bvec2(lvl4x.x && (F0h.x && F0h.y) && (D1h.z && D1h.w), lvl4y.x && (D0h.y && D0h.x) && (F1h.w && F1h.z));
    bvec2 lvl5y = bvec2(lvl4y.y && (H0v.y && H0v.z) && (B1v.w && B1v.x), lvl4z.y && (B0v.z && B0v.y) && (H1v.x && H1v.w));
    bvec2 lvl5z = bvec2(lvl4w.x && (F0h.w && F0h.z) && (D1h.y && D1h.x), lvl4z.x && (D0h.z && D0h.w) && (F1h.x && F1h.y));
    bvec2 lvl5w = bvec2(lvl4x.y && (H0v.x && H0v.w) && (B1v.z && B1v.y), lvl4w.y && (B0v.w && B0v.x) && (H1v.y && H1v.z));
    // lvl6 corners (hori, vert)
    bvec2 lvl6x = bvec2(lvl5x.y && (D1h.y && D1h.x), lvl5w.y && (B1v.w && B1v.x));
    bvec2 lvl6y = bvec2(lvl5x.x && (F1h.x && F1h.y), lvl5y.y && (B1v.z && B1v.y));
    bvec2 lvl6z = bvec2(lvl5z.x && (F1h.w && F1h.z), lvl5y.x && (H1v.y && H1v.z));
    bvec2 lvl6w = bvec2(lvl5z.y && (D1h.z && D1h.w), lvl5w.x && (H1v.x && H1v.w));

    // subpixels - 0 = E, 1 = D, 2 = D0, 3 = F, 4 = F0, 5 = B, 6 = B0, 7 = H, 8 = H0
    vec4 crn;
    crn.x = (lvl1x && Eo.x || lvl3x.x && Eo.y || lvl4x.x && Do.x || lvl6x.x && Fo.y) ? 5. : (lvl1x || lvl3x.y && !Eo.w || lvl4x.y && !Bo.x || lvl6x.y && !Ho.w) ? 1. : lvl3x.x ? 3. : lvl3x.y ? 7. : lvl4x.x ? 2. : lvl4x.y ? 6. : lvl6x.x ? 4. : lvl6x.y ? 8. : 0.;
    crn.y = (lvl1y && Eo.y || lvl3y.x && Eo.x || lvl4y.x && Fo.y || lvl6y.x && Do.x) ? 5. : (lvl1y || lvl3y.y && !Eo.z || lvl4y.y && !Bo.y || lvl6y.y && !Ho.z) ? 3. : lvl3y.x ? 1. : lvl3y.y ? 7. : lvl4y.x ? 4. : lvl4y.y ? 6. : lvl6y.x ? 2. : lvl6y.y ? 8. : 0.;
    crn.z = (lvl1z && Eo.z || lvl3z.x && Eo.w || lvl4z.x && Fo.z || lvl6z.x && Do.w) ? 7. : (lvl1z || lvl3z.y && !Eo.y || lvl4z.y && !Ho.z || lvl6z.y && !Bo.y) ? 3. : lvl3z.x ? 1. : lvl3z.y ? 5. : lvl4z.x ? 4. : lvl4z.y ? 8. : lvl6z.x ? 2. : lvl6z.y ? 6. : 0.;
    crn.w = (lvl1w && Eo.w || lvl3w.x && Eo.z || lvl4w.x && Do.w || lvl6w.x && Fo.z) ? 7. : (lvl1w || lvl3w.y && !Eo.x || lvl4w.y && !Ho.w || lvl6w.y && !Bo.x) ? 1. : lvl3w.x ? 3. : lvl3w.y ? 5. : lvl4w.x ? 2. : lvl4w.y ? 8. : lvl6w.x ? 4. : lvl6w.y ? 6. : 0.;

    vec4 mid;
    mid.x = (lvl2x.x && Eo.x || lvl2x.y && Eo.y || lvl5x.x && Do.x || lvl5x.y && Fo.y) ? 5. : lvl2x.x ? 1. : lvl2x.y ? 3. : lvl5x.x ? 2. : lvl5x.y ? 4. : (Ec.x && Dc.z && Ec.y && Fc.w) ? (Eo.x ? (Eo.y ? 5. : 3.) : 1.) : 0.;
    mid.y = (lvl2y.x && !Eo.y || lvl2y.y && !Eo.z || lvl5y.x && !Bo.y || lvl5y.y && !Ho.z) ? 3. : lvl2y.x ? 5. : lvl2y.y ? 7. : lvl5y.x ? 6. : lvl5y.y ? 8. : (Ec.y && Bc.w && Ec.z && Hc.x) ? (!Eo.y ? (!Eo.z ? 3. : 7.) : 5.) : 0.;
    mid.z = (lvl2z.x && Eo.w || lvl2z.y && Eo.z || lvl5z.x && Do.w || lvl5z.y && Fo.z) ? 7. : lvl2z.x ? 1. : lvl2z.y ? 3. : lvl5z.x ? 2. : lvl5z.y ? 4. : (Ec.z && Fc.x && Ec.w && Dc.y) ? (Eo.z ? (Eo.w ? 7. : 1.) : 3.) : 0.;
    mid.w = (lvl2w.x && !Eo.x || lvl2w.y && !Eo.w || lvl5w.x && !Bo.x || lvl5w.y && !Ho.w) ? 1. : lvl2w.x ? 5. : lvl2w.y ? 7. : lvl5w.x ? 6. : lvl5w.y ? 8. : (Ec.w && Hc.y && Ec.x && Bc.z) ? (!Eo.w ? (!Eo.x ? 1. : 5.) : 7.) : 0.;

    // Label: crn in 0..8 and mid in 0..8 packed as crn + 9 * mid, divided by 80.
    return (crn + 9. * mid) / 80.;
}

void main() {
    uint pass = fx.params.x;
    if (pass == 0u)
        outColor = passMetric();
    else if (pass == 1u)
        outColor = passStrength();
    else if (pass == 2u)
        outColor = passJunction();
    else
        outColor = passLabels();
}
