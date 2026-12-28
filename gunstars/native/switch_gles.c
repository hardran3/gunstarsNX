/* OpenGL ES2 renderer for the Switch build (see switch_gles.h). */
#include <GLES2/gl2.h>
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "switch_gles.h"

#ifndef GL_TEXTURE1
#define GL_TEXTURE1 0x84C1
#endif

struct swgl_texture {
    GLuint tex, fbo;
    int w, h, target, blend, filter;
    int cr, cg, cb;
};

/* a GPU upscaler's shader and the places of its inputs */
typedef struct {
    GLuint prog;
    GLint u_tex, u_srcsize, u_texsize, u_scale, u_idx, u_idxsize;
} swgl_up_prog;

struct swgl_renderer {
    SDL_Window *win;
    SDL_GLContext ctx;
    int w, h, vsync;
    int bgra;
    GLuint prog_tex, vbo;
    GLint tex_dst, tex_out, tex_target, tex_src, tex_texsize, tex_sampler, tex_color;
    swgl_up_prog up_scale2, up_scale3, up_mmpx, up_mmpx_comb, up_xbr;
    swgl_texture *mmpx_idx, *mmpx_idx2;
    swgl_texture *cur_target;
    unsigned char *scratch;
    size_t scratch_cap;
};

static const char *const vs_tex =
    "attribute vec2 a_unit;\n"
    "uniform vec4 u_dst;\n"
    "uniform vec2 u_out;\n"
    "uniform float u_target;\n"
    "uniform vec4 u_src;\n"
    "uniform vec2 u_texsize;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 px = u_dst.xy + a_unit * u_dst.zw;\n"
    "    float nx = px.x / u_out.x * 2.0 - 1.0;\n"
    "    float ny = px.y / u_out.y;\n"
    "    float gy = mix(1.0 - 2.0 * ny, 2.0 * ny - 1.0, u_target);\n"
    "    gl_Position = vec4(nx, gy, 0.0, 1.0);\n"
    "    v_uv = (u_src.xy + a_unit * u_src.zw) / u_texsize;\n"
    "}\n";

static const char *const fs_tex =
    "precision highp float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec3 u_color;\n"
    "void main() {\n"
    "    vec4 c = texture2D(u_tex, v_uv);\n"
    "    gl_FragColor = vec4(c.rgb * u_color, c.a);\n"
    "}\n";

static const char *const vs_xbr =
    "attribute vec2 a_unit;\n"
    "void main() {\n"
    "    gl_Position = vec4(a_unit.x * 2.0 - 1.0, a_unit.y * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

/* xBR (2x, 3x, 4x), following mdrt_upscale's xbr_rows (Hyllian's xBR-lv2 defaults). Output
 * pixels are addressed top-down in the FBO; source pixels are clamped to the active w x h region. */
static const char *const fs_xbr =
    "precision highp float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec2 u_srcsize;\n"
    "uniform vec2 u_texsize;\n"
    "uniform float u_scale;\n"
    "const float TH = 3825000.0;\n"
    "float luma(vec3 c) { return dot(c, vec3(14352.0, 28176.0, 5472.0)); }\n"
    "vec3 pix(vec2 p) {\n"
    "    vec2 q = clamp(p, vec2(0.0), u_srcsize - vec2(1.0));\n"
    "    return floor(texture2D(u_tex, (q + vec2(0.5)) / u_texsize).rgb * 255.0 + 0.5);\n"
    "}\n"
    "vec4 corner(float e, float bk, float d, float f, float g, float h, float i, float f4, float i4k, float i5k, float h5k, float c4k) {\n"
    "    bool neqfb = abs(f - bk) > TH;\n"
    "    bool neqfc = abs(f - c4k) > TH;\n"
    "    bool neqhd = abs(h - d) > TH;\n"
    "    bool neqhg = abs(h - g) > TH;\n"
    "    bool eqei = abs(e - i) <= TH;\n"
    "    bool neqff = abs(f - f4) > TH;\n"
    "    bool neqfi = abs(f - i4k) > TH;\n"
    "    bool neqhh = abs(h - h5k) > TH;\n"
    "    bool neqhi = abs(h - i5k) > TH;\n"
    "    bool irlv0 = (e != f) && (e != h);\n"
    "    bool irlv1 = irlv0 && ((neqfb && neqfc) || (neqhd && neqhg) ||\n"
    "                  (eqei && ((neqff && neqfi) || (neqhh && neqhi))) ||\n"
    "                  (abs(e - g) <= TH) || (abs(e - c4k) <= TH));\n"
    "    bool irlv2l = (e != g) && (d != g);\n"
    "    bool irlv2u = (e != c4k) && (bk != c4k);\n"
    "    float wd1 = abs(e - c4k) + abs(e - g) + abs(i - h5k) + abs(i - f4) + 4.0 * abs(h - f);\n"
    "    float wd2 = abs(h - d) + abs(h - i5k) + abs(f - i4k) + abs(f - bk) + 4.0 * abs(e - i);\n"
    "    bool r45i = (wd2 >= wd1) && irlv0;\n"
    "    bool r45 = (wd2 >= wd1 + 25500.0) && irlv1;\n"
    "    bool r30 = (abs(h - c4k) >= 2.0 * abs(f - g)) && irlv2l && r45;\n"
    "    bool r60 = (abs(f - g) >= 2.0 * abs(h - c4k)) && irlv2u && r45;\n"
    "    return vec4(r45i ? 1.0 : 0.0, r45 ? 1.0 : 0.0, r30 ? 1.0 : 0.0, r60 ? 1.0 : 0.0);\n"
    "}\n"
    "float rampVal(float fpx, float fpy, float Ao, float Bo, float Co, float Bx, float Cx, float By, float Cy, float dl, float dul, float du, vec4 rules) {\n"
    "    float fx = Ao * fpy + Bo * fpx;\n"
    "    float fxl = Ao * fpy + Bx * fpx;\n"
    "    float fxu = Ao * fpy + By * fpx;\n"
    "    float v0 = clamp((fx + dl - Co - 0.25) / (2.0 * dl), 0.0, 1.0);\n"
    "    float v1 = clamp((fx + dl - Co) / (2.0 * dl), 0.0, 1.0);\n"
    "    float v2 = clamp((fxl + dul - Cx) / (2.0 * dul), 0.0, 1.0);\n"
    "    float v3 = clamp((fxu + du - Cy) / (2.0 * du), 0.0, 1.0);\n"
    "    return max(max(rules.x * v0, rules.y * v1), max(rules.z * v2, rules.w * v3));\n"
    "}\n"
    "void main() {\n"
    "    float sc = u_scale;\n"
    "    vec2 outpx = floor(gl_FragCoord.xy);\n"
    "    /* (+ 0.5: a GPU may use a lower precision reciprocal for the division, which\n"
    "       would pull exact multiples of 3 just below the integer) */\n"
    "    vec2 sp = floor((outpx + 0.5) / sc);\n"
    "    vec2 sub = outpx - sp * sc;\n"
    "    float fpx = (sub.x + 0.5) / sc;\n"
    "    float fpy = (sub.y + 0.5) / sc;\n"
    "    vec3 E = pix(sp);\n"
    "    vec3 Bc = pix(sp + vec2(0.0, -1.0));\n"
    "    vec3 Dc = pix(sp + vec2(-1.0, 0.0));\n"
    "    vec3 Fc = pix(sp + vec2(1.0, 0.0));\n"
    "    vec3 Hc = pix(sp + vec2(0.0, 1.0));\n"
    "    float e = luma(E), b0 = luma(Bc), b1 = luma(Dc), b2 = luma(Hc), b3 = luma(Fc);\n"
    "    if (e == b0 && e == b1 && e == b2 && e == b3) { gl_FragColor = vec4(E / 255.0, 1.0); return; }\n"
    "    vec3 c40v = pix(sp + vec2(1.0, -1.0));\n"
    "    vec3 c41v = pix(sp + vec2(-1.0, -1.0));\n"
    "    vec3 c42v = pix(sp + vec2(-1.0, 1.0));\n"
    "    vec3 c43v = pix(sp + vec2(1.0, 1.0));\n"
    "    float c40 = luma(c40v), c41 = luma(c41v), c42 = luma(c42v), c43 = luma(c43v);\n"
    "    vec3 i40v = pix(sp + vec2(2.0, 1.0));\n"
    "    vec3 i41v = pix(sp + vec2(1.0, -2.0));\n"
    "    vec3 i42v = pix(sp + vec2(-2.0, -1.0));\n"
    "    vec3 i43v = pix(sp + vec2(-1.0, 2.0));\n"
    "    float i40 = luma(i40v), i41 = luma(i41v), i42 = luma(i42v), i43 = luma(i43v);\n"
    "    vec3 i50v = pix(sp + vec2(1.0, 2.0));\n"
    "    vec3 i51v = pix(sp + vec2(2.0, -1.0));\n"
    "    vec3 i52v = pix(sp + vec2(-1.0, -2.0));\n"
    "    vec3 i53v = pix(sp + vec2(-2.0, 1.0));\n"
    "    float i50 = luma(i50v), i51 = luma(i51v), i52 = luma(i52v), i53 = luma(i53v);\n"
    "    vec3 h50v = pix(sp + vec2(0.0, 2.0));\n"
    "    vec3 h51v = pix(sp + vec2(2.0, 0.0));\n"
    "    vec3 h52v = pix(sp + vec2(0.0, -2.0));\n"
    "    vec3 h53v = pix(sp + vec2(-2.0, 0.0));\n"
    "    float h50 = luma(h50v), h51 = luma(h51v), h52 = luma(h52v), h53 = luma(h53v);\n"
    "    vec4 r0 = corner(e, b0, b1, b3, c42, b2, c43, h51, i40, i50, h50, c40);\n"
    "    vec4 r1 = corner(e, b1, b2, b0, c43, b3, c40, h52, i41, i51, h51, c41);\n"
    "    vec4 r2 = corner(e, b2, b3, b1, c40, b0, c41, h53, i42, i52, h52, c42);\n"
    "    vec4 r3 = corner(e, b3, b0, b2, c41, b1, c42, h50, i43, i53, h53, c43);\n"
    "    float dl = 1.0 / sc;\n"
    "    float dh = 0.5 / sc;\n"
    "    float m0 = rampVal(fpx, fpy, 1.0, 1.0, 1.5, 0.5, 1.0, 2.0, 2.0, dl, dh, dl, r0);\n"
    "    float m1 = rampVal(fpx, fpy, -1.0, 1.0, 0.5, 2.0, 1.0, 0.5, 0.0, dl, dl, dh, r1);\n"
    "    float m2 = rampVal(fpx, fpy, -1.0, -1.0, -0.5, -0.5, -0.5, -2.0, -1.0, dl, dh, dl, r2);\n"
    "    float m3 = rampVal(fpx, fpy, 1.0, -1.0, 0.5, -2.0, 0.0, -0.5, 0.5, dl, dl, dh, r3);\n"
    "    vec3 to0 = (abs(e - b2) >= abs(e - b3)) ? Fc : Hc;\n"
    "    vec3 to1 = (abs(e - b3) >= abs(e - b0)) ? Bc : Fc;\n"
    "    vec3 to2 = (abs(e - b0) >= abs(e - b1)) ? Dc : Bc;\n"
    "    vec3 to3 = (abs(e - b1) >= abs(e - b2)) ? Hc : Dc;\n"
    "    vec3 rr1 = E, rr2 = E;\n"
    "    float d1 = 0.0, d2 = 0.0;\n"
    "    if (m0 != 0.0 || m2 != 0.0) {\n"
    "        if (m0 != 0.0 && m2 != 0.0) rr1 = mix(mix(E, to0, m0), to2, m2);\n"
    "        else if (m2 != 0.0) rr1 = mix(E, to2, m2);\n"
    "        else rr1 = mix(E, to0, m0);\n"
    "        d1 = abs(E.r - rr1.r) + abs(E.g - rr1.g) + abs(E.b - rr1.b);\n"
    "    }\n"
    "    if (m1 != 0.0 || m3 != 0.0) {\n"
    "        if (m1 != 0.0 && m3 != 0.0) rr2 = mix(mix(E, to1, m1), to3, m3);\n"
    "        else if (m3 != 0.0) rr2 = mix(E, to3, m3);\n"
    "        else rr2 = mix(E, to1, m1);\n"
    "        d2 = abs(E.r - rr2.r) + abs(E.g - rr2.g) + abs(E.b - rr2.b);\n"
    "    }\n"
    "    /* (0.001: the CPU's sums are exact rationals; a GPU's float error is ~1e-5. The\n"
    "       gaps between unequal sums and from a half are >= 1/256, so 0.001 is safe.) */\n"
    "    vec3 rr = (d2 >= d1 - 0.001) ? rr2 : rr1;\n"
    "    gl_FragColor = vec4(floor(rr + 0.5 + 0.001) / 255.0, 1.0);\n"
    "}\n";

/* shared header of Scale2x, Scale3x and MMPX: source pixels as rounded RGBA bytes */
#define UP_PIX_HEAD \
    "precision highp float;\n" \
    "uniform sampler2D u_tex;\n" \
    "uniform vec2 u_srcsize;\n" \
    "uniform vec2 u_texsize;\n" \
    "vec4 pix(vec2 p) {\n" \
    "    vec2 q = clamp(p, vec2(0.0), u_srcsize - vec2(1.0));\n" \
    "    return floor(texture2D(u_tex, (q + vec2(0.5)) / u_texsize) * 255.0 + 0.5);\n" \
    "}\n"

/* Scale2x: each source pixel to 2 x 2 (EPX rules, copied from mdrt_upscale's scale2x_rows) */
static const char *const fs_scale2 =
    UP_PIX_HEAD
    "bool eq4(vec4 a, vec4 b) { return all(equal(a, b)); }\n"
    "void main() {\n"
    "    vec2 outpx = floor(gl_FragCoord.xy);\n"
    "    vec2 sp = floor(outpx * 0.5);\n"
    "    vec2 sub = outpx - sp * 2.0;\n"
    "    vec4 B = pix(sp + vec2(0.0, -1.0));\n"
    "    vec4 D = pix(sp + vec2(-1.0, 0.0));\n"
    "    vec4 E = pix(sp);\n"
    "    vec4 F = pix(sp + vec2(1.0, 0.0));\n"
    "    vec4 H = pix(sp + vec2(0.0, 1.0));\n"
    "    bool db = eq4(D, B) && !eq4(B, F) && !eq4(D, H);\n"
    "    bool bf = eq4(B, F) && !eq4(B, D) && !eq4(F, H);\n"
    "    bool dh = eq4(D, H) && !eq4(D, B) && !eq4(H, F);\n"
    "    bool hf = eq4(H, F) && !eq4(D, H) && !eq4(B, F);\n"
    "    vec4 o;\n"
    "    if (sub.y < 0.5) o = (sub.x < 0.5) ? (db ? D : E) : (bf ? F : E);\n"
    "    else o = (sub.x < 0.5) ? (dh ? D : E) : (hf ? F : E);\n"
    "    gl_FragColor = o / 255.0;\n"
    "}\n";

/* Scale3x: each source pixel to 3 x 3 (copied from mdrt_upscale's scale3x_rows) */
static const char *const fs_scale3 =
    UP_PIX_HEAD
    "bool eq4(vec4 a, vec4 b) { return all(equal(a, b)); }\n"
    "void main() {\n"
    "    vec2 outpx = floor(gl_FragCoord.xy);\n"
    "    vec2 sp = floor((outpx + 0.5) / 3.0);\n"
    "    vec2 sub = outpx - sp * 3.0;\n"
    "    vec4 A = pix(sp + vec2(-1.0, -1.0));\n"
    "    vec4 B = pix(sp + vec2(0.0, -1.0));\n"
    "    vec4 C = pix(sp + vec2(1.0, -1.0));\n"
    "    vec4 D = pix(sp + vec2(-1.0, 0.0));\n"
    "    vec4 E = pix(sp);\n"
    "    vec4 F = pix(sp + vec2(1.0, 0.0));\n"
    "    vec4 G = pix(sp + vec2(-1.0, 1.0));\n"
    "    vec4 H = pix(sp + vec2(0.0, 1.0));\n"
    "    vec4 I = pix(sp + vec2(1.0, 1.0));\n"
    "    bool db = eq4(D, B) && !eq4(B, F) && !eq4(D, H);\n"
    "    bool bf = eq4(B, F) && !eq4(B, D) && !eq4(F, H);\n"
    "    bool dh = eq4(D, H) && !eq4(D, B) && !eq4(H, F);\n"
    "    bool hf = eq4(H, F) && !eq4(D, H) && !eq4(B, F);\n"
    "    vec4 o = E;\n"
    "    if (sub.y < 0.5) {\n"
    "        if (sub.x < 0.5) o = db ? D : E;\n"
    "        else if (sub.x < 1.5) o = ((db && !eq4(E, C)) || (bf && !eq4(E, A))) ? B : E;\n"
    "        else o = bf ? F : E;\n"
    "    } else if (sub.y < 1.5) {\n"
    "        if (sub.x < 0.5) o = ((db && !eq4(E, G)) || (dh && !eq4(E, A))) ? D : E;\n"
    "        else if (sub.x < 1.5) o = E;\n"
    "        else o = ((bf && !eq4(E, I)) || (hf && !eq4(E, C))) ? F : E;\n"
    "    } else {\n"
    "        if (sub.x < 0.5) o = dh ? D : E;\n"
    "        else if (sub.x < 1.5) o = ((dh && !eq4(E, I)) || (hf && !eq4(E, G))) ? H : E;\n"
    "        else o = hf ? F : E;\n"
    "    }\n"
    "    gl_FragColor = o / 255.0;\n"
    "}\n";

/* MMPX, pass 1: one fragment per source pixel. It computes the four results (top left J,
 * top right K, bottom left L, bottom right M) once and packs them into one RGBA8 texel.
 * Each byte is the index of one of the five pixels around E (0 E, 1 B, 2 D, 3 F, 4 H).
 * In MMPX every result is a copy of one of those five pixels (see mdrt_upscale's mmpx_rows),
 * so the cheap 2x pass can get its color with one more fetch. Rules follow mmpx_rows in the
 * same order, without branches: each guarded assignment is a select. */
static const char *const fs_mmpx =
    UP_PIX_HEAD
    "float lum(vec4 c) { return (c.r + c.g + c.b + 1.0) * (256.0 - c.a); }\n"
    "bool ceq(vec4 a, vec4 b) { return all(equal(a, b)); }\n"
    "float isel(bool c, float a, float b) { return c ? a : b; }\n"
    "bool all2(vec4 b, vec4 a0, vec4 a1) { return ceq(b, a0) && ceq(b, a1); }\n"
    "bool all3(vec4 b, vec4 a0, vec4 a1, vec4 a2) { return ceq(b, a0) && ceq(b, a1) && ceq(b, a2); }\n"
    "bool all4(vec4 b, vec4 a0, vec4 a1, vec4 a2, vec4 a3) { return ceq(b, a0) && ceq(b, a1) && ceq(b, a2) && ceq(b, a3); }\n"
    "bool any3(vec4 b, vec4 a0, vec4 a1, vec4 a2) { return ceq(b, a0) || ceq(b, a1) || ceq(b, a2); }\n"
    "bool none2(vec4 b, vec4 a0, vec4 a1) { return !ceq(b, a0) && !ceq(b, a1); }\n"
    "bool none4(vec4 b, vec4 a0, vec4 a1, vec4 a2, vec4 a3) { return !ceq(b, a0) && !ceq(b, a1) && !ceq(b, a2) && !ceq(b, a3); }\n"
    "void main() {\n"
    "    vec2 sp = floor(gl_FragCoord.xy);\n"
    "    vec4 A = pix(sp + vec2(-1.0, -1.0));\n"
    "    vec4 B = pix(sp + vec2(0.0, -1.0));\n"
    "    vec4 C = pix(sp + vec2(1.0, -1.0));\n"
    "    vec4 D = pix(sp + vec2(-1.0, 0.0));\n"
    "    vec4 E = pix(sp);\n"
    "    vec4 F = pix(sp + vec2(1.0, 0.0));\n"
    "    vec4 G = pix(sp + vec2(-1.0, 1.0));\n"
    "    vec4 H = pix(sp + vec2(0.0, 1.0));\n"
    "    vec4 I = pix(sp + vec2(1.0, 1.0));\n"
    "    if (ceq(A, E) && ceq(B, E) && ceq(C, E) && ceq(D, E) && ceq(F, E) && ceq(G, E) && ceq(H, E) && ceq(I, E)) {\n"
    "        gl_FragColor = vec4(0.0);\n"
    "        return;\n"
    "    }\n"
    "    vec4 P = pix(sp + vec2(0.0, -2.0));\n"
    "    vec4 Q = pix(sp + vec2(-2.0, 0.0));\n"
    "    vec4 R = pix(sp + vec2(2.0, 0.0));\n"
    "    vec4 S = pix(sp + vec2(0.0, 2.0));\n"
    "    float Bl = lum(B), Dl = lum(D), El = lum(E), Fl = lum(F), Hl = lum(H);\n"
    "    float J = isel(ceq(D, B) && !ceq(D, H) && !ceq(D, F) && (El >= Dl || ceq(E, A)) && any3(E, A, C, G) && (El < Dl || !ceq(A, D) || !ceq(E, P) || !ceq(E, Q)), 2.0, 0.0);\n"
    "    float K = isel(ceq(B, F) && !ceq(B, D) && !ceq(B, H) && (El >= Bl || ceq(E, C)) && any3(E, A, C, I) && (El < Bl || !ceq(C, B) || !ceq(E, P) || !ceq(E, R)), 1.0, 0.0);\n"
    "    float L = isel(ceq(H, D) && !ceq(H, F) && !ceq(H, B) && (El >= Hl || ceq(E, G)) && any3(E, A, G, I) && (El < Hl || !ceq(G, H) || !ceq(E, S) || !ceq(E, Q)), 4.0, 0.0);\n"
    "    float M = isel(ceq(F, H) && !ceq(F, B) && !ceq(F, D) && (El >= Fl || ceq(E, I)) && any3(E, C, G, I) && (El < Fl || !ceq(I, H) || !ceq(E, R) || !ceq(E, S)), 3.0, 0.0);\n"
    "    bool m1 = !ceq(E, F) && all4(E, C, I, D, Q) && all2(F, B, H) && !ceq(F, pix(sp + vec2(3.0, 0.0)));\n"
    "    K = isel(m1, 3.0, K); M = isel(m1, 3.0, M);\n"
    "    bool m2 = !ceq(E, D) && all4(E, A, G, F, R) && all2(D, B, H) && !ceq(D, pix(sp + vec2(-3.0, 0.0)));\n"
    "    J = isel(m2, 2.0, J); L = isel(m2, 2.0, L);\n"
    "    bool m3 = !ceq(E, H) && all4(E, G, I, B, P) && all2(H, D, F) && !ceq(H, pix(sp + vec2(0.0, 3.0)));\n"
    "    L = isel(m3, 4.0, L); M = isel(m3, 4.0, M);\n"
    "    bool m4 = !ceq(E, B) && all4(E, A, C, H, S) && all2(B, D, F) && !ceq(B, pix(sp + vec2(0.0, -3.0)));\n"
    "    J = isel(m4, 1.0, J); K = isel(m4, 1.0, K);\n"
    "    bool m5 = Bl < El && all4(E, G, H, I, S) && none4(E, A, D, C, F);\n"
    "    J = isel(m5, 1.0, J); K = isel(m5, 1.0, K);\n"
    "    bool m6 = Hl < El && all4(E, A, B, C, P) && none4(E, D, G, I, F);\n"
    "    L = isel(m6, 4.0, L); M = isel(m6, 4.0, M);\n"
    "    bool m7 = Fl < El && all4(E, A, D, G, Q) && none4(E, B, C, I, H);\n"
    "    K = isel(m7, 3.0, K); M = isel(m7, 3.0, M);\n"
    "    bool m8 = Dl < El && all4(E, C, F, I, R) && none4(E, B, A, G, H);\n"
    "    J = isel(m8, 2.0, J); L = isel(m8, 2.0, L);\n"
    "    bool s1 = !ceq(H, B);\n"
    "    bool s2 = s1 && !ceq(H, A) && !ceq(H, E) && !ceq(H, C);\n"
    "    L = isel(s2 && all3(H, G, F, R) && none2(H, D, pix(sp + vec2(2.0, -1.0))), M, L);\n"
    "    M = isel(s2 && all3(H, I, D, Q) && none2(H, F, pix(sp + vec2(-2.0, -1.0))), L, M);\n"
    "    bool s3 = s1 && !ceq(B, I) && !ceq(B, G) && !ceq(B, E);\n"
    "    J = isel(s3 && all3(B, A, F, R) && none2(B, D, pix(sp + vec2(2.0, 1.0))), K, J);\n"
    "    K = isel(s3 && all3(B, C, D, Q) && none2(B, F, pix(sp + vec2(-2.0, 1.0))), J, K);\n"
    "    bool s4 = !ceq(F, D);\n"
    "    bool s5 = s4 && !ceq(D, I) && !ceq(D, E) && !ceq(D, C);\n"
    "    J = isel(s5 && all3(D, A, H, S) && none2(D, B, pix(sp + vec2(1.0, 2.0))), L, J);\n"
    "    L = isel(s5 && all3(D, G, B, P) && none2(D, H, pix(sp + vec2(1.0, -2.0))), J, L);\n"
    "    bool s6 = s4 && !ceq(F, E) && !ceq(F, A) && !ceq(F, G);\n"
    "    K = isel(s6 && all3(F, C, H, S) && none2(F, B, pix(sp + vec2(-1.0, 2.0))), M, K);\n"
    "    M = isel(s6 && all3(F, I, B, P) && none2(F, H, pix(sp + vec2(-1.0, -2.0))), K, M);\n"
    "    gl_FragColor = vec4(J, K, L, M) / 255.0;\n"
    "}\n";

/* MMPX, pass 2: each output pixel takes its index byte from the 2x2 block of its source
 * pixel and copies the matching neighbor (clamped like pix()). */
static const char *const fs_mmpx_comb =
    "precision highp float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform sampler2D u_idx;\n"
    "uniform vec2 u_srcsize;\n"
    "uniform vec2 u_texsize;\n"
    "uniform vec2 u_idxsize;\n"
    "vec4 pix(vec2 p) {\n"
    "    vec2 q = clamp(p, vec2(0.0), u_srcsize - vec2(1.0));\n"
    "    return floor(texture2D(u_tex, (q + vec2(0.5)) / u_texsize) * 255.0 + 0.5);\n"
    "}\n"
    "void main() {\n"
    "    vec2 outpx = floor(gl_FragCoord.xy);\n"
    "    vec2 sp = floor(outpx * 0.5);\n"
    "    vec2 sub = outpx - sp * 2.0;\n"
    "    vec4 ix = floor(texture2D(u_idx, (sp + vec2(0.5)) / u_idxsize) * 255.0 + 0.5);\n"
    "    float k = (sub.y < 0.5) ? ((sub.x < 0.5) ? ix.x : ix.y) : ((sub.x < 0.5) ? ix.z : ix.w);\n"
    "    vec2 off = vec2(0.0);\n"
    "    off = mix(off, vec2(0.0, -1.0), step(0.5, k));\n"
    "    off = mix(off, vec2(-1.0, 0.0), step(1.5, k));\n"
    "    off = mix(off, vec2(1.0, 0.0), step(2.5, k));\n"
    "    off = mix(off, vec2(0.0, 1.0), step(3.5, k));\n"
    "    gl_FragColor = pix(sp + off) / 255.0;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src, const char *name)
{
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        GLsizei n = 0;
        glGetShaderInfoLog(sh, (GLsizei)sizeof log, &n, log);
        log[sizeof log - 1] = 0;
        fprintf(stderr, "[gles] %s shader failed: %s\n", name, log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint link_program(const char *vs, const char *fs, const char *name)
{
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs, name);
    if (!v) return 0;
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs, name);
    if (!f) { glDeleteShader(v); return 0; }
    GLuint p = glCreateProgram();
    if (!p) { glDeleteShader(v); glDeleteShader(f); return 0; }
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "a_unit");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(v);
    glDeleteShader(f);
    if (!ok) {
        char log[512];
        GLsizei n = 0;
        glGetProgramInfoLog(p, (GLsizei)sizeof log, &n, log);
        log[sizeof log - 1] = 0;
        fprintf(stderr, "[gles] %s link failed: %s\n", name, log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void init_up_prog(swgl_renderer *r, swgl_up_prog *p, const char *fs, const char *name)
{
    (void)r;
    memset(p, 0, sizeof *p);
    p->prog = link_program(vs_xbr, fs, name);
    if (!p->prog) { fprintf(stderr, "[gles] %s GPU shader unavailable, using CPU\n", name); return; }
    p->u_tex = glGetUniformLocation(p->prog, "u_tex");
    p->u_srcsize = glGetUniformLocation(p->prog, "u_srcsize");
    p->u_texsize = glGetUniformLocation(p->prog, "u_texsize");
    p->u_scale = glGetUniformLocation(p->prog, "u_scale");
    p->u_idx = glGetUniformLocation(p->prog, "u_idx");
    p->u_idxsize = glGetUniformLocation(p->prog, "u_idxsize");
}

int swgl_init(swgl_renderer **out, SDL_Window *win)
{
    if (!out || !win) return -1;
    *out = NULL;
    swgl_renderer *r = calloc(1, sizeof *r);
    if (!r) return -1;
    r->win = win;
    r->ctx = SDL_GL_CreateContext(win);
    if (!r->ctx) {
        fprintf(stderr, "[gles] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        free(r);
        return -1;
    }
    if (SDL_GL_MakeCurrent(win, r->ctx) != 0) {
        fprintf(stderr, "[gles] SDL_GL_MakeCurrent failed: %s\n", SDL_GetError());
        SDL_GL_DeleteContext(r->ctx);
        free(r);
        return -1;
    }
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    r->bgra = ext && strstr(ext, "GL_EXT_texture_format_BGRA8888") != NULL;
    fprintf(stderr, "[gles] %s | %s | BGRA8888 %d\n",
            (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER), r->bgra);
    r->prog_tex = link_program(vs_tex, fs_tex, "texture");
    if (!r->prog_tex) { swgl_shutdown(r); return -1; }
    init_up_prog(r, &r->up_scale2, fs_scale2, "scale2x");
    init_up_prog(r, &r->up_scale3, fs_scale3, "scale3x");
    init_up_prog(r, &r->up_mmpx, fs_mmpx, "mmpx");
    init_up_prog(r, &r->up_mmpx_comb, fs_mmpx_comb, "mmpx combine");
    init_up_prog(r, &r->up_xbr, fs_xbr, "xbr");
    int mmpx_ok = r->up_mmpx.prog && r->up_mmpx_comb.prog;
    int any_up = r->up_scale2.prog || r->up_scale3.prog || mmpx_ok || r->up_xbr.prog;
    fprintf(stderr, "[gles] GPU upscalers:%s%s%s%s%s\n",
            r->up_scale2.prog ? " scale2x" : "", r->up_scale3.prog ? " scale3x" : "",
            mmpx_ok ? " mmpx2x mmpx4x" : "", r->up_xbr.prog ? " xbr2x xbr3x xbr4x" : "",
            any_up ? "" : " none");
    r->tex_dst = glGetUniformLocation(r->prog_tex, "u_dst");
    r->tex_out = glGetUniformLocation(r->prog_tex, "u_out");
    r->tex_target = glGetUniformLocation(r->prog_tex, "u_target");
    r->tex_src = glGetUniformLocation(r->prog_tex, "u_src");
    r->tex_texsize = glGetUniformLocation(r->prog_tex, "u_texsize");
    r->tex_sampler = glGetUniformLocation(r->prog_tex, "u_tex");
    r->tex_color = glGetUniformLocation(r->prog_tex, "u_color");
    static const GLfloat quad[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    glGenBuffers(1, &r->vbo);
    glBindBuffer(GL_ARRAY_BUFFER, r->vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof quad, quad, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    SDL_GL_GetDrawableSize(win, &r->w, &r->h);
    if (r->w <= 0 || r->h <= 0) SDL_GetWindowSize(win, &r->w, &r->h);
    glViewport(0, 0, r->w, r->h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    *out = r;
    return 0;
}

void swgl_shutdown(swgl_renderer *r)
{
    if (!r) return;
    if (r->prog_tex) glDeleteProgram(r->prog_tex);
    if (r->up_scale2.prog) glDeleteProgram(r->up_scale2.prog);
    if (r->up_scale3.prog) glDeleteProgram(r->up_scale3.prog);
    if (r->up_mmpx.prog) glDeleteProgram(r->up_mmpx.prog);
    if (r->up_mmpx_comb.prog) glDeleteProgram(r->up_mmpx_comb.prog);
    if (r->up_xbr.prog) glDeleteProgram(r->up_xbr.prog);
    if (r->mmpx_idx) swgl_texture_destroy(r, r->mmpx_idx);
    if (r->mmpx_idx2) swgl_texture_destroy(r, r->mmpx_idx2);
    if (r->vbo) glDeleteBuffers(1, &r->vbo);
    free(r->scratch);
    if (r->ctx) SDL_GL_DeleteContext(r->ctx);
    free(r);
}

void swgl_output_size(swgl_renderer *r, int *w, int *h)
{
    if (!r) { if (w) *w = 0; if (h) *h = 0; return; }
    int ww = 0, hh = 0;
    SDL_GL_GetDrawableSize(r->win, &ww, &hh);
    if (ww <= 0 || hh <= 0) SDL_GetWindowSize(r->win, &ww, &hh);
    if (ww != r->w || hh != r->h) {
        r->w = ww;
        r->h = hh;
        if (!r->cur_target) glViewport(0, 0, ww > 0 ? ww : 1, hh > 0 ? hh : 1);
    }
    if (w) *w = r->w;
    if (h) *h = r->h;
}

void swgl_present(swgl_renderer *r)
{
    if (!r) return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFlush();
    SDL_GL_SwapWindow(r->win);
}

void swgl_set_vsync(swgl_renderer *r, int on)
{
    if (!r) return;
    r->vsync = on != 0;
    SDL_GL_SetSwapInterval(r->vsync ? 1 : 0);
}

void swgl_clear(swgl_renderer *r)
{
    if (!r) return;
    r->cur_target = NULL;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, r->w > 0 ? r->w : 1, r->h > 0 ? r->h : 1);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

swgl_texture *swgl_texture_create(swgl_renderer *r, int w, int h, int target, int blend, int filter)
{
    if (!r || w <= 0 || h <= 0) return NULL;
    swgl_texture *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->w = w;
    t->h = h;
    t->target = target;
    t->blend = blend;
    t->filter = filter;
    t->cr = t->cg = t->cb = 255;
    glGenTextures(1, &t->tex);
    if (!t->tex) { free(t); return NULL; }
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter == SWGL_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter == SWGL_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    if (target) {
        glGenFramebuffers(1, &t->fbo);
        if (!t->fbo) { glDeleteTextures(1, &t->tex); free(t); return NULL; }
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (st != GL_FRAMEBUFFER_COMPLETE) {
            fprintf(stderr, "[gles] FBO incomplete 0x%x (%dx%d)\n", (unsigned)st, w, h);
            glDeleteFramebuffers(1, &t->fbo);
            glDeleteTextures(1, &t->tex);
            free(t);
            return NULL;
        }
    }
    return t;
}

void swgl_texture_destroy(swgl_renderer *r, swgl_texture *t)
{
    if (!r || !t) return;
    if (t->fbo) glDeleteFramebuffers(1, &t->fbo);
    if (t->tex) glDeleteTextures(1, &t->tex);
    free(t);
}

void swgl_texture_update(swgl_renderer *r, swgl_texture *t, int x, int y, int w, int h, const void *px, int pitch)
{
    if (!r || !t || !px) return;
    if (w <= 0) { x = 0; w = t->w; }
    if (h <= 0) { y = 0; h = t->h; }
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > t->w || y + h > t->h) return;
    glBindTexture(GL_TEXTURE_2D, t->tex);
    int direct = r->bgra && pitch == w * 4;
    const void *data = px;
    GLenum fmt = GL_RGBA;
    if (r->bgra) fmt = 0x80E1;                      /* GL_BGRA_EXT */
    if (!direct) {
        size_t need = (size_t)w * (size_t)h * 4u;
        if (need > r->scratch_cap) {
            unsigned char *nb = realloc(r->scratch, need);
            if (!nb) return;
            r->scratch = nb;
            r->scratch_cap = need;
        }
        const unsigned char *src = px;
        unsigned char *dst = r->scratch;
        for (int row = 0; row < h; row++) {
            const unsigned char *in = src + (size_t)row * (size_t)pitch;
            if (r->bgra) {
                memcpy(dst, in, (size_t)w * 4u);
            } else {
                for (int col = 0; col < w; col++) {
                    dst[col * 4 + 0] = in[col * 4 + 2];
                    dst[col * 4 + 1] = in[col * 4 + 1];
                    dst[col * 4 + 2] = in[col * 4 + 0];
                    dst[col * 4 + 3] = in[col * 4 + 3];
                }
            }
            dst += (size_t)w * 4u;
        }
        data = r->scratch;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, fmt, GL_UNSIGNED_BYTE, data);
}

void swgl_texture_set_blend(swgl_texture *t, int blend) { if (t) t->blend = blend; }
void swgl_texture_set_filter(swgl_texture *t, int filter) { if (t) t->filter = filter; }
void swgl_texture_set_mod(swgl_texture *t, int rr, int gg, int bb)
{
    if (!t) return;
    t->cr = rr < 0 ? 0 : rr > 255 ? 255 : rr;
    t->cg = gg < 0 ? 0 : gg > 255 ? 255 : gg;
    t->cb = bb < 0 ? 0 : bb > 255 ? 255 : bb;
}

void swgl_bind_target(swgl_renderer *r, swgl_texture *t)
{
    if (!r) return;
    r->cur_target = t;
    if (t) {
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        glViewport(0, 0, t->w, t->h);
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, r->w > 0 ? r->w : 1, r->h > 0 ? r->h : 1);
    }
}

void swgl_draw(swgl_renderer *r, swgl_texture *t, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh)
{
    if (!r || !t || !r->prog_tex) return;
    if (sw <= 0) { sx = 0; sw = t->w; }
    if (sh <= 0) { sy = 0; sh = t->h; }
    int out_w, out_h, target_flag;
    if (r->cur_target) {
        out_w = r->cur_target->w;
        out_h = r->cur_target->h;
        target_flag = 1;
    } else {
        out_w = r->w;
        out_h = r->h;
        target_flag = 0;
    }
    if (dw <= 0) { dx = 0; dw = out_w; }
    if (dh <= 0) { dy = 0; dh = out_h; }
    glUseProgram(r->prog_tex);
    glUniform4f(r->tex_dst, (float)dx, (float)dy, (float)dw, (float)dh);
    glUniform2f(r->tex_out, (float)out_w, (float)out_h);
    glUniform1f(r->tex_target, (float)target_flag);
    glUniform4f(r->tex_src, (float)sx, (float)sy, (float)sw, (float)sh);
    glUniform2f(r->tex_texsize, (float)t->w, (float)t->h);
    glUniform1i(r->tex_sampler, 0);
    glUniform3f(r->tex_color, (float)t->cr / 255.0f, (float)t->cg / 255.0f, (float)t->cb / 255.0f);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    GLint flt = t->filter == SWGL_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, flt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, flt);
    if (t->blend == SWGL_BLEND_NONE) {
        glDisable(GL_BLEND);
    } else {
        glEnable(GL_BLEND);
        if (t->blend == SWGL_BLEND_MOD) glBlendFunc(GL_DST_COLOR, GL_ZERO);
        else if (t->blend == SWGL_BLEND_ADD) glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        else glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }
    glBindBuffer(GL_ARRAY_BUFFER, r->vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

int swgl_upscale_supported(swgl_renderer *r, int method)
{
    if (!r) return 0;
    switch (method) {
    case SWGL_UP_SCALE2X: return r->up_scale2.prog != 0;
    case SWGL_UP_SCALE3X: return r->up_scale3.prog != 0;
    case SWGL_UP_MMPX2X: case SWGL_UP_MMPX4X: return r->up_mmpx.prog && r->up_mmpx_comb.prog;
    case SWGL_UP_XBR2X: case SWGL_UP_XBR3X: case SWGL_UP_XBR4X: return r->up_xbr.prog != 0;
    }
    return 0;
}

static int up_draw(swgl_renderer *r, swgl_up_prog *p, swgl_texture *src, swgl_texture *dst,
                   float scale, int w, int h)
{
    if (!p->prog || !src || !dst || !dst->fbo || w <= 0 || h <= 0) return 0;
    glBindFramebuffer(GL_FRAMEBUFFER, dst->fbo);
    glViewport(0, 0, dst->w, dst->h);
    glDisable(GL_BLEND);
    glUseProgram(p->prog);
    glUniform1i(p->u_tex, 0);
    glUniform2f(p->u_srcsize, (float)w, (float)h);
    glUniform2f(p->u_texsize, (float)src->w, (float)src->h);
    if (p->u_scale >= 0) glUniform1f(p->u_scale, scale);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindBuffer(GL_ARRAY_BUFFER, r->vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}

/* the internal target for MMPX's index pass, resized when the picture size changes */
static int mmpx_idx_ready(swgl_renderer *r, swgl_texture **slot, int w, int h)
{
    if (*slot && ((*slot)->w != w || (*slot)->h != h)) { swgl_texture_destroy(r, *slot); *slot = NULL; }
    if (!*slot) *slot = swgl_texture_create(r, w, h, 1, SWGL_BLEND_NONE, SWGL_FILTER_NEAREST);
    return *slot != NULL;
}

/* expand the packed index target and its source to 2x into dst */
static int up_draw_mmpx_comb(swgl_renderer *r, swgl_texture *src, swgl_texture *idx,
                              swgl_texture *dst, int w, int h)
{
    swgl_up_prog *p = &r->up_mmpx_comb;
    if (!p->prog || !src || !idx || !dst || !dst->fbo || w <= 0 || h <= 0) return 0;
    glBindFramebuffer(GL_FRAMEBUFFER, dst->fbo);
    glViewport(0, 0, dst->w, dst->h);
    glDisable(GL_BLEND);
    glUseProgram(p->prog);
    glUniform1i(p->u_tex, 0);
    glUniform1i(p->u_idx, 1);
    glUniform2f(p->u_srcsize, (float)w, (float)h);
    glUniform2f(p->u_texsize, (float)src->w, (float)src->h);
    glUniform2f(p->u_idxsize, (float)idx->w, (float)idx->h);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, idx->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE0);
    glBindBuffer(GL_ARRAY_BUFFER, r->vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}

int swgl_upscale_render(swgl_renderer *r, int method, swgl_texture *src, swgl_texture *dst,
                        swgl_texture *mid, int w, int h)
{
    if (!r || !src || !dst || !dst->fbo || w <= 0 || h <= 0) return 0;
    int f = 0, ok = 0;
    switch (method) {
    case SWGL_UP_SCALE2X: case SWGL_UP_MMPX2X: case SWGL_UP_XBR2X: f = 2; break;
    case SWGL_UP_SCALE3X: case SWGL_UP_XBR3X: f = 3; break;
    case SWGL_UP_MMPX4X: case SWGL_UP_XBR4X: f = 4; break;
    default: return 0;
    }
    if (dst->w < w * f || dst->h < h * f) return 0;
    switch (method) {
    case SWGL_UP_SCALE2X: ok = up_draw(r, &r->up_scale2, src, dst, 2.0f, w, h); break;
    case SWGL_UP_SCALE3X: ok = up_draw(r, &r->up_scale3, src, dst, 3.0f, w, h); break;
    case SWGL_UP_MMPX2X:
        if (!mmpx_idx_ready(r, &r->mmpx_idx, w, h)) return 0;
        ok = up_draw(r, &r->up_mmpx, src, r->mmpx_idx, 2.0f, w, h)
             && up_draw_mmpx_comb(r, src, r->mmpx_idx, dst, w, h);
        break;
    case SWGL_UP_MMPX4X:
        if (!mid || !mid->fbo || mid->w < w * 2 || mid->h < h * 2) return 0;
        if (!mmpx_idx_ready(r, &r->mmpx_idx, w, h) || !mmpx_idx_ready(r, &r->mmpx_idx2, w * 2, h * 2)) return 0;
        ok = up_draw(r, &r->up_mmpx, src, r->mmpx_idx, 2.0f, w, h)
             && up_draw_mmpx_comb(r, src, r->mmpx_idx, mid, w, h)
             && up_draw(r, &r->up_mmpx, mid, r->mmpx_idx2, 2.0f, w * 2, h * 2)
             && up_draw_mmpx_comb(r, mid, r->mmpx_idx2, dst, w * 2, h * 2);
        break;
    case SWGL_UP_XBR2X: ok = up_draw(r, &r->up_xbr, src, dst, 2.0f, w, h); break;
    case SWGL_UP_XBR3X: ok = up_draw(r, &r->up_xbr, src, dst, 3.0f, w, h); break;
    case SWGL_UP_XBR4X: ok = up_draw(r, &r->up_xbr, src, dst, 4.0f, w, h); break;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, r->w > 0 ? r->w : 1, r->h > 0 ? r->h : 1);
    r->cur_target = NULL;
    return ok;
}
