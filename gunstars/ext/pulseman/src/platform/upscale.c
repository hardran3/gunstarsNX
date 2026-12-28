/* Pixel-art magnification (mdrt/upscale.h).
 *
 * MMPX follows the authors' reference C++ (the code supplement of the paper), which carries this
 * notice:
 *
 *   Copyright 2020 Morgan McGuire & Mara Gagiu
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy of this software
 *   and associated documentation files (the "Software"), to deal in the Software without
 *   restriction, including without limitation the rights to use, copy, modify, merge, publish,
 *   distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
 *   Software is furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all copies or
 *   substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
 *   BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 *   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 *   DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * xBR follows Hyllian's xBR-lv2 shader (libretro's glsl-shaders, xbr/shaders/xbr-lv2.glsl), which
 * carries this notice:
 *
 *   Copyright (C) 2011-2016 Hyllian - sergiogdb@gmail.com
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy of this software
 *   and associated documentation files (the "Software"), to deal in the Software without
 *   restriction, including without limitation the rights to use, copy, modify, merge, publish,
 *   distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
 *   Software is furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all copies or
 *   substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
 *   BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 *   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 *   DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 *   Incorporates some of the ideas from SABR shader. Thanks to Joshua Street. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef __SWITCH__
#include <pthread.h>
#include <switch.h>
#endif
#include "mdrt/upscale.h"

static const struct { int factor; const char *name, *label; } methods[MDRT_UPSCALE_COUNT] = {
    { 1, "off", "off" }, { 2, "scale2x", "Scale2x" }, { 3, "scale3x", "Scale3x" },
    { 2, "mmpx2x", "MMPX 2x" }, { 4, "mmpx4x", "MMPX 4x" },
    { 2, "xbr2x", "xBR 2x" }, { 3, "xbr3x", "xBR 3x" }, { 4, "xbr4x", "xBR 4x" },
};

int mdrt_upscale_factor(int method) { return method > 0 && method < MDRT_UPSCALE_COUNT ? methods[method].factor : 1; }
const char *mdrt_upscale_name(int method) { return methods[method > 0 && method < MDRT_UPSCALE_COUNT ? method : 0].name; }
const char *mdrt_upscale_label(int method) { return methods[method > 0 && method < MDRT_UPSCALE_COUNT ? method : 0].label; }

typedef struct image { const uint32_t *px; int w, h, pitch; } image;

/* ---- the padded copy: three pixels of repeated edge around the picture -------------------------- */

#define UP_PAD 3
static uint32_t *up_pad_buf;
static size_t up_pad_cap;

/* On the Switch, the draw thread splits the rows over the three cores. */
static void parallel_rows(void (*fn)(const void *, int, int), const void *ctx, int h);

static uint32_t *padded_copy(const image *im, int *pw_out)
{
    int pw = im->w + 2 * UP_PAD, ph = im->h + 2 * UP_PAD;
    size_t need = (size_t)pw * (size_t)ph;
    if (need > up_pad_cap) {
        uint32_t *p = realloc(up_pad_buf, need * sizeof *p);
        if (!p) return NULL;
        up_pad_buf = p;
        up_pad_cap = need;
    }
    uint32_t *pad = up_pad_buf;
    for (int y = 0; y < im->h; y++) {
        const uint32_t *srcrow = im->px + y * im->pitch;
        uint32_t *dst = pad + (size_t)(y + UP_PAD) * (size_t)pw + UP_PAD;
        memcpy(dst, srcrow, (size_t)im->w * sizeof *dst);
        uint32_t l = dst[0], r = dst[im->w - 1];
        for (int i = 1; i <= UP_PAD; i++) { dst[-i] = l; dst[im->w - 1 + i] = r; }
    }
    for (int i = 0; i < UP_PAD; i++) {
        memcpy(pad + (size_t)i * (size_t)pw, pad + (size_t)UP_PAD * (size_t)pw, (size_t)pw * sizeof *pad);
        memcpy(pad + (size_t)(im->h + UP_PAD + i) * (size_t)pw,
               pad + (size_t)(im->h + UP_PAD - 1) * (size_t)pw, (size_t)pw * sizeof *pad);
    }
    *pw_out = pw;
    return pad;
}

/* ---- Scale2x and Scale3x: B above E, D left, F right, H below; A C G I the corners ------------ */

struct up_ctx { const uint32_t *pad; int pw, w, h; uint32_t *out; int op; };
#define UP_P(c, x, y, dx, dy) ((c)->pad[(size_t)((y) + (dy) + UP_PAD) * (size_t)(c)->pw + (size_t)((x) + (dx) + UP_PAD)])

static void scale2x_rows(const void *vc, int y0, int y1)
{
    const struct up_ctx *c = vc;
    int w = c->w, op = c->op;
    uint32_t *out = c->out;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < w; x++) {
            uint32_t B = UP_P(c, x, y, 0, -1), D = UP_P(c, x, y, -1, 0), E = UP_P(c, x, y, 0, 0);
            uint32_t F = UP_P(c, x, y, 1, 0), H = UP_P(c, x, y, 0, 1);
            uint32_t *o = out + (size_t)(2 * y) * (size_t)op + 2 * x;
            o[0] = D == B && B != F && D != H ? D : E;
            o[1] = B == F && B != D && F != H ? F : E;
            o[op] = D == H && D != B && H != F ? D : E;
            o[op + 1] = H == F && D != H && B != F ? F : E;
        }
}

static void scale3x_rows(const void *vc, int y0, int y1)
{
    const struct up_ctx *c = vc;
    int w = c->w, op = c->op;
    uint32_t *out = c->out;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < w; x++) {
            uint32_t A = UP_P(c, x, y, -1, -1), B = UP_P(c, x, y, 0, -1), C = UP_P(c, x, y, 1, -1);
            uint32_t D = UP_P(c, x, y, -1, 0), E = UP_P(c, x, y, 0, 0), F = UP_P(c, x, y, 1, 0);
            uint32_t G = UP_P(c, x, y, -1, 1), H = UP_P(c, x, y, 0, 1), I = UP_P(c, x, y, 1, 1);
            int db = D == B && B != F && D != H, bf = B == F && B != D && F != H;   /* the four corners' rules */
            int dh = D == H && D != B && H != F, hf = H == F && D != H && B != F;
            uint32_t *o = out + (size_t)(3 * y) * (size_t)op + 3 * x;
            o[0] = db ? D : E;
            o[1] = (db && E != C) || (bf && E != A) ? B : E;
            o[2] = bf ? F : E;
            o[op] = (db && E != G) || (dh && E != A) ? D : E;
            o[op + 1] = E;
            o[op + 2] = (bf && E != I) || (hf && E != C) ? F : E;
            o[2 * op] = dh ? D : E;
            o[2 * op + 1] = (dh && E != I) || (hf && E != G) ? H : E;
            o[2 * op + 2] = hf ? F : E;
        }
}

/* ---- MMPX: the 3 x 3 grid A-I around E, and P, Q, R, S two away above, left, right, below -------- */

/* coarse brightness with transparency: dark or opaque pixels are the foreground */
static uint32_t luma(uint32_t c) { return ((c >> 16 & 0xFF) + (c >> 8 & 0xFF) + (c & 0xFF) + 1) * (256 - (c >> 24)); }
static int all_eq2(uint32_t b, uint32_t a0, uint32_t a1) { return ((b ^ a0) | (b ^ a1)) == 0; }
static int all_eq3(uint32_t b, uint32_t a0, uint32_t a1, uint32_t a2) { return ((b ^ a0) | (b ^ a1) | (b ^ a2)) == 0; }
static int all_eq4(uint32_t b, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) { return ((b ^ a0) | (b ^ a1) | (b ^ a2) | (b ^ a3)) == 0; }
static int any_eq3(uint32_t b, uint32_t a0, uint32_t a1, uint32_t a2) { return b == a0 || b == a1 || b == a2; }
static int none_eq2(uint32_t b, uint32_t a0, uint32_t a1) { return b != a0 && b != a1; }
static int none_eq4(uint32_t b, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) { return b != a0 && b != a1 && b != a2 && b != a3; }

static void mmpx_rows(const void *vc, int y0, int y1)
{
    const struct up_ctx *c = vc;
    int w = c->w, op = c->op;
    uint32_t *out = c->out;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < w; x++) {
            uint32_t A = UP_P(c, x, y, -1, -1), B = UP_P(c, x, y, 0, -1), C = UP_P(c, x, y, 1, -1);
            uint32_t D = UP_P(c, x, y, -1, 0), E = UP_P(c, x, y, 0, 0), F = UP_P(c, x, y, 1, 0);
            uint32_t G = UP_P(c, x, y, -1, 1), H = UP_P(c, x, y, 0, 1), I = UP_P(c, x, y, 1, 1);
            uint32_t J = E, K = E, L = E, M = E;          /* the outputs, top left to bottom right */
            if (((A ^ E) | (B ^ E) | (C ^ E) | (D ^ E) | (F ^ E) | (G ^ E) | (H ^ E) | (I ^ E)) != 0) {
                uint32_t P = UP_P(c, x, y, 0, -2), Q = UP_P(c, x, y, -2, 0);
                uint32_t R = UP_P(c, x, y, 2, 0), S = UP_P(c, x, y, 0, 2);
                uint32_t Bl = luma(B), Dl = luma(D), El = luma(E), Fl = luma(F), Hl = luma(H);

                /* 1:1 slopes, EPX's corners with more conditions */
                if ((D == B && D != H && D != F) && (El >= Dl || E == A) && any_eq3(E, A, C, G) && (El < Dl || A != D || E != P || E != Q)) J = D;
                if ((B == F && B != D && B != H) && (El >= Bl || E == C) && any_eq3(E, A, C, I) && (El < Bl || C != B || E != P || E != R)) K = B;
                if ((H == D && H != F && H != B) && (El >= Hl || E == G) && any_eq3(E, A, G, I) && (El < Hl || G != H || E != S || E != Q)) L = H;
                if ((F == H && F != B && F != D) && (El >= Fl || E == I) && any_eq3(E, C, G, I) && (El < Fl || I != H || E != R || E != S)) M = F;

                /* intersections, then triangle tips */
                if ((E != F && all_eq4(E, C, I, D, Q) && all_eq2(F, B, H)) && F != UP_P(c, x, y, 3, 0)) K = M = F;
                if ((E != D && all_eq4(E, A, G, F, R) && all_eq2(D, B, H)) && D != UP_P(c, x, y, -3, 0)) J = L = D;
                if ((E != H && all_eq4(E, G, I, B, P) && all_eq2(H, D, F)) && H != UP_P(c, x, y, 0, 3)) L = M = H;
                if ((E != B && all_eq4(E, A, C, H, S) && all_eq2(B, D, F)) && B != UP_P(c, x, y, 0, -3)) J = K = B;
                if (Bl < El && all_eq4(E, G, H, I, S) && none_eq4(E, A, D, C, F)) J = K = B;
                if (Hl < El && all_eq4(E, A, B, C, P) && none_eq4(E, D, G, I, F)) L = M = H;
                if (Fl < El && all_eq4(E, A, D, G, Q) && none_eq4(E, B, C, I, H)) K = M = F;
                if (Dl < El && all_eq4(E, C, F, I, R) && none_eq4(E, B, A, G, H)) J = L = D;

                /* 2:1 slopes */
                if (H != B) {
                    if (H != A && H != E && H != C) {
                        if (all_eq3(H, G, F, R) && none_eq2(H, D, UP_P(c, x, y, 2, -1))) L = M;
                        if (all_eq3(H, I, D, Q) && none_eq2(H, F, UP_P(c, x, y, -2, -1))) M = L;
                    }
                    if (B != I && B != G && B != E) {
                        if (all_eq3(B, A, F, R) && none_eq2(B, D, UP_P(c, x, y, 2, 1))) J = K;
                        if (all_eq3(B, C, D, Q) && none_eq2(B, F, UP_P(c, x, y, -2, 1))) K = J;
                    }
                }
                if (F != D) {
                    if (D != I && D != E && D != C) {
                        if (all_eq3(D, A, H, S) && none_eq2(D, B, UP_P(c, x, y, 1, 2))) J = L;
                        if (all_eq3(D, G, B, P) && none_eq2(D, H, UP_P(c, x, y, 1, -2))) L = J;
                    }
                    if (F != E && F != A && F != G) {
                        if (all_eq3(F, C, H, S) && none_eq2(F, B, UP_P(c, x, y, -1, 2))) K = M;
                        if (all_eq3(F, I, B, P) && none_eq2(F, H, UP_P(c, x, y, -1, -2))) M = K;
                    }
                }
            }
            uint32_t *o = out + (size_t)(2 * y) * (size_t)op + 2 * x;
            o[0] = J; o[1] = K; o[op] = L; o[op + 1] = M;
        }
}

/* ---- xBR (lv2): the shader's sums of four corners at once, a corner a lane: lane 0 the lower
 * right (H below E, F right), 1 the upper right, 2 the upper left, 3 the lower left. Its defaults:
 * corner rule C, smooth tips, the luma weights (14.352, 28.176, 5.472), a threshold of 15, the
 * level 2 coefficient 2; its blend a pixel of the output wide (XBR_SCALE = the factor). Its
 * decisions are made here in whole numbers (the lumas times 255000), so a tie is a tie: a
 * console's colour levels are evenly spaced, so its comparisons often come out exactly equal,
 * where a GPU's last bit decides one way or the other. The blends are in double precision. */

static int32_t yw(uint32_t c) { return (int32_t)(c >> 16 & 0xFF) * 14352 + (int32_t)(c >> 8 & 0xFF) * 28176 + (int32_t)(c & 0xFF) * 5472; }
static int32_t df(int32_t a, int32_t b) { return a > b ? a - b : b - a; }
static int eqt(int32_t a, int32_t b) { return df(a, b) <= 15 * 255000; }   /* eq(): within the threshold */
static int neqt(int32_t a, int32_t b) { return df(a, b) > 15 * 255000; }   /* neq() */
static double clamp01(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

/* each point's blend for each corner, by the rules that hold there (a mask: 1 45 inner, 2 45,
 * 4 30, 8 60), the furthest of theirs; the same table for a factor every time */
static double (*xbr_ramp(int n))[4][4][16]
{
    static const double Ao[4] = { 1, -1, -1, 1 }, Bo[4] = { 1, 1, -1, -1 }, Co[4] = { 1.5, 0.5, -0.5, 0.5 };
    static const double Bx[4] = { 0.5, 2, -0.5, -2 }, Cx[4] = { 1, 1, -0.5, 0 };
    static const double By[4] = { 2, 0.5, -2, -0.5 }, Cy[4] = { 2, 0, -1, 0.5 };
    static double ramps[5][4][4][4][16];
    static int ready[5];
    if (ready[n]) return ramps[n];
    double dl = 1.0 / n, dh = 0.5 / n;
    double delta[4] = { dl, dl, dl, dl }, delta_l[4] = { dh, dl, dh, dl }, delta_u[4] = { dl, dh, dl, dh };
    for (int sy = 0; sy < n; sy++)
        for (int sx = 0; sx < n; sx++)
            for (int k = 0; k < 4; k++) {
                double fpx = (sx + 0.5) / n, fpy = (sy + 0.5) / n, v[4];
                double fx = Ao[k] * fpy + Bo[k] * fpx, fx_l = Ao[k] * fpy + Bx[k] * fpx, fx_u = Ao[k] * fpy + By[k] * fpx;
                v[0] = clamp01((fx + delta[k] - Co[k] - 0.25) / (2 * delta[k]));
                v[1] = clamp01((fx + delta[k] - Co[k]) / (2 * delta[k]));
                v[2] = clamp01((fx_l + delta_l[k] - Cx[k]) / (2 * delta_l[k]));
                v[3] = clamp01((fx_u + delta_u[k] - Cy[k]) / (2 * delta_u[k]));
                for (int mask = 0; mask < 16; mask++) {
                    double best = 0;
                    for (int q = 0; q < 4; q++) if ((mask >> q & 1) && v[q] > best) best = v[q];
                    ramps[n][sy][sx][k][mask] = best;
                }
            }
    ready[n] = 1;
    return ramps[n];
}

struct xbr_ctx {
    const uint32_t *pad;
    int pw, w, h;
    uint32_t *out;
    int op, n;
    const int32_t *luma;
    int lw;
    double (*ramp)[4][4][16];
};

static void xbr_rows(const void *vc, int y0, int y1)
{
    const struct xbr_ctx *c = vc;
    const uint32_t *pad = c->pad;
    int pw = c->pw, w = c->w, op = c->op, n = c->n, lw = c->lw;
    const int32_t *xbr_luma = c->luma;
    double (*ramp)[4][4][16] = c->ramp;
    uint32_t *out = c->out;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < w; x++) {
            const int32_t *L = xbr_luma + (y + 2) * lw + x + 2;
            #define Y(dx, dy) L[(dy) * lw + (dx)]
            #define P(dx, dy) pad[(size_t)((y) + (dy) + UP_PAD) * (size_t)pw + (size_t)((x) + (dx) + UP_PAD)]
            int32_t e = Y(0, 0);
            int32_t b[4] = { Y(0, -1), Y(-1, 0), Y(0, 1), Y(1, 0) };
            if (e == b[0] && e == b[1] && e == b[2] && e == b[3]) {   /* (flat here: no edge, the pixel as it is) */
                uint32_t E = P(0, 0) | 0xFF000000u;
                for (int sy = 0; sy < n; sy++)
                    for (int sx = 0; sx < n; sx++) out[(y * n + sy) * op + x * n + sx] = E;
                continue;
            }
            int32_t c4[4] = { Y(1, -1), Y(-1, -1), Y(-1, 1), Y(1, 1) };
            int32_t i4[4] = { Y(2, 1), Y(1, -2), Y(-2, -1), Y(-1, 2) };
            int32_t i5[4] = { Y(1, 2), Y(2, -1), Y(-1, -2), Y(-2, 1) };
            int32_t h5[4] = { Y(0, 2), Y(2, 0), Y(0, -2), Y(-2, 0) };
            #undef Y
            uint32_t E = P(0, 0), B = P(0, -1), D = P(-1, 0), F = P(1, 0), H = P(0, 1);
            uint32_t col_h[4] = { H, F, B, D }, col_f[4] = { F, B, D, H };
            int rules[4], any = 0;                          /* each corner's rules that hold (ramp's mask) */
            uint32_t to[4];                                 /* each corner's colour to blend towards */
            for (int k = 0; k < 4; k++) {                   /* (& and |, not && and ||: no branches to guess) */
                int32_t d = b[(k + 1) & 3], f = b[(k + 3) & 3], g = c4[(k + 2) & 3], h = b[(k + 2) & 3], i = c4[(k + 3) & 3], f4 = h5[(k + 1) & 3];
                int irlv0 = (e != f) & (e != h);
                int irlv1 = irlv0 & (((neqt(f, b[k]) & neqt(f, c4[k])) | (neqt(h, d) & neqt(h, g))
                                      | (eqt(e, i) & ((neqt(f, f4) & neqt(f, i4[k])) | (neqt(h, h5[k]) & neqt(h, i5[k]))))
                                      | eqt(e, g) | eqt(e, c4[k])));
                int irlv2l = (e != g) & (d != g), irlv2u = (e != c4[k]) & (b[k] != c4[k]);
                int32_t wd1 = df(e, c4[k]) + df(e, g) + df(i, h5[k]) + df(i, f4) + 4 * df(h, f);
                int32_t wd2 = df(h, d) + df(h, i5[k]) + df(f, i4[k]) + df(f, b[k]) + 4 * df(e, i);
                int r45i = (wd2 >= wd1) & irlv0, r45 = (wd2 >= wd1 + 25500) & irlv1;   /* (0.1) */
                int r30 = (df(h, c4[k]) >= 2 * df(f, g)) & irlv2l & r45, r60 = (df(f, g) >= 2 * df(h, c4[k])) & irlv2u & r45;
                rules[k] = r45i | r45 << 1 | r30 << 2 | r60 << 3;
                to[k] = df(e, h) >= df(e, f) ? col_f[k] : col_h[k];   /* (px) */
                any |= rules[k];
            }
            if (!any) {
                for (int sy = 0; sy < n; sy++)
                    for (int sx = 0; sx < n; sx++) out[(y * n + sy) * op + x * n + sx] = E | 0xFF000000u;
                continue;
            }
            double ecd[3], td[4][3];
            for (int ch = 0; ch < 3; ch++) {
                int sh = 16 - 8 * ch;
                ecd[ch] = (double)(E >> sh & 0xFF);
                for (int k = 0; k < 4; k++) td[k][ch] = (double)(to[k] >> sh & 0xFF);
            }
            for (int sy = 0; sy < n; sy++)
                for (int sx = 0; sx < n; sx++) {
                    double m[4] = { ramp[sy][sx][0][rules[0]], ramp[sy][sx][1][rules[1]], ramp[sy][sx][2][rules[2]], ramp[sy][sx][3][rules[3]] };
                    if (m[0] == 0 && m[1] == 0 && m[2] == 0 && m[3] == 0) { out[(y * n + sy) * op + x * n + sx] = E | 0xFF000000u; continue; }
                    double r1[3], r2[3], d1 = 0, d2 = 0;
                    int h1 = m[0] != 0 || m[2] != 0, h2 = m[1] != 0 || m[3] != 0;
                    if (h1) {
                        if (m[0] != 0 && m[2] != 0) {
                            double om0 = 1 - m[0], om2 = 1 - m[2];
                            for (int ch = 0; ch < 3; ch++) {
                                double ec = ecd[ch];
                                double v = ec * om0 + td[0][ch] * m[0];
                                r1[ch] = v * om2 + td[2][ch] * m[2];
                                d1 += fabs(ec - r1[ch]);
                            }
                        } else {
                            int k = m[2] != 0 ? 2 : 0;
                            double mk = m[k], omk = 1 - mk;
                            for (int ch = 0; ch < 3; ch++) {
                                double ec = ecd[ch];
                                r1[ch] = ec * omk + td[k][ch] * mk;
                                d1 += fabs(ec - r1[ch]);
                            }
                        }
                    } else for (int ch = 0; ch < 3; ch++) r1[ch] = ecd[ch];
                    if (h2) {
                        if (m[1] != 0 && m[3] != 0) {
                            double om1 = 1 - m[1], om3 = 1 - m[3];
                            for (int ch = 0; ch < 3; ch++) {
                                double ec = ecd[ch];
                                double v = ec * om1 + td[1][ch] * m[1];
                                r2[ch] = v * om3 + td[3][ch] * m[3];
                                d2 += fabs(ec - r2[ch]);
                            }
                        } else {
                            int k = m[3] != 0 ? 3 : 1;
                            double mk = m[k], omk = 1 - mk;
                            for (int ch = 0; ch < 3; ch++) {
                                double ec = ecd[ch];
                                r2[ch] = ec * omk + td[k][ch] * mk;
                                d2 += fabs(ec - r2[ch]);
                            }
                        }
                    } else for (int ch = 0; ch < 3; ch++) r2[ch] = ecd[ch];
                    const double *r = d2 >= d1 - 1e-9 ? r2 : r1;   /* (the one further from E; a tie, the second) */
                    uint32_t o = 0xFF000000u;
                    for (int ch = 0; ch < 3; ch++) o |= (uint32_t)(r[ch] + 0.5 + 1e-7) << (16 - 8 * ch);   /* (a half up, as exact sums round) */
                    out[(y * n + sy) * op + x * n + sx] = o;
                }
            #undef P
        }
}

/* ---- the row work: the draw thread and, on the Switch, two workers ---------------------------------- */

#ifdef __SWITCH__
#define UP_MAX_WORKERS 2
struct up_call { void (*fn)(const void *, int, int); const void *ctx; int next, end, chunk; };
static pthread_mutex_t up_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t up_go = PTHREAD_COND_INITIALIZER, up_done_cv = PTHREAD_COND_INITIALIZER, up_ready_cv = PTHREAD_COND_INITIALIZER;
static struct up_call up_call;
static int up_inited, up_active, up_ready[3];
static int up_nw = -1;
static unsigned up_gen, up_done;
static pthread_t up_threads[UP_MAX_WORKERS];
static int up_thread_n, up_quit;

/* take the next rows of the frame; the three cores share them as they get free */
static int up_take(int *y0, int *y1)
{
    int a = up_call.next;
    if (a >= up_call.end) return 0;
    int b = a + up_call.chunk;
    if (b > up_call.end) b = up_call.end;
    up_call.next = b;
    *y0 = a;
    *y1 = b;
    return 1;
}

static void *up_worker(void *arg)
{
    int id = (int)(intptr_t)arg;
    Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, id, 1u << id);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x35);       /* (below the game and the sound: it uses their idle time) */
    pthread_mutex_lock(&up_mu);
    up_ready[id] = R_SUCCEEDED(rc) ? 1 : 2;
    pthread_cond_broadcast(&up_ready_cv);
    if (up_ready[id] != 1) { pthread_mutex_unlock(&up_mu); return NULL; }
    unsigned seen = 0;
    for (;;) {
        while (up_gen == seen && !up_quit) pthread_cond_wait(&up_go, &up_mu);
        if (up_quit) break;
        seen = up_gen;
        void (*fn)(const void *, int, int) = up_call.fn;
        const void *ctx = up_call.ctx;
        pthread_mutex_unlock(&up_mu);
        for (;;) {
            int y0, y1;
            pthread_mutex_lock(&up_mu);
            int got = up_take(&y0, &y1);
            pthread_mutex_unlock(&up_mu);
            if (!got) break;
            fn(ctx, y0, y1);
        }
        pthread_mutex_lock(&up_mu);
        if (++up_done == (unsigned)up_active) pthread_cond_signal(&up_done_cv);
        pthread_mutex_unlock(&up_mu);
    }
    return NULL;
}

static void parallel_rows(void (*fn)(const void *, int, int), const void *ctx, int h)
{
    if (h < 24) { fn(ctx, 0, h); return; }
    if (!up_inited) {
        up_inited = 1;
        for (int id = 1; id <= UP_MAX_WORKERS; id++) {
            pthread_t t;
            if (pthread_create(&t, NULL, up_worker, (void *)(intptr_t)id) != 0) continue;
            up_threads[up_thread_n++] = t;
            pthread_mutex_lock(&up_mu);
            while (!up_ready[id]) pthread_cond_wait(&up_ready_cv, &up_mu);
            int ok = up_ready[id] == 1;
            pthread_mutex_unlock(&up_mu);
            if (ok) up_active++;
        }
        up_nw = up_active;
    }
    if (up_nw <= 0) { fn(ctx, 0, h); return; }
    pthread_mutex_lock(&up_mu);
    up_call.fn = fn;
    up_call.ctx = ctx;
    up_call.next = 0;
    up_call.end = h;
    up_call.chunk = 8;
    up_done = 0;
    up_gen++;
    pthread_cond_broadcast(&up_go);
    pthread_mutex_unlock(&up_mu);
    for (;;) {
        int y0, y1;
        pthread_mutex_lock(&up_mu);
        int got = up_take(&y0, &y1);
        pthread_mutex_unlock(&up_mu);
        if (!got) break;
        fn(ctx, y0, y1);
    }
    pthread_mutex_lock(&up_mu);
    while (up_done < (unsigned)up_active) pthread_cond_wait(&up_done_cv, &up_mu);
    pthread_mutex_unlock(&up_mu);
}
#else
static void parallel_rows(void (*fn)(const void *, int, int), const void *ctx, int h)
{
    fn(ctx, 0, h);
}

void mdrt_upscale_shutdown(void) {}
#endif

#ifdef __SWITCH__
/* stop the worker threads and wait for them before exit (left running, they keep stacks
 * that the homebrew loader reuses for hbmenu) */
void mdrt_upscale_shutdown(void)
{
    if (!up_inited) return;
    pthread_mutex_lock(&up_mu);
    up_quit = 1;
    pthread_cond_broadcast(&up_go);
    pthread_mutex_unlock(&up_mu);
    for (int i = 0; i < up_thread_n; i++) pthread_join(up_threads[i], NULL);
    up_thread_n = 0;
    up_active = 0;
    up_nw = -1;
    up_gen = 0;
    up_done = 0;
    for (int i = 0; i < 3; i++) up_ready[i] = 0;
    up_quit = 0;
    up_inited = 0;
}
#endif

void mdrt_upscale(int method, const uint32_t *in, int w, int h, int pitch, uint32_t *out, int out_pitch, uint32_t *scratch)
{
    if (w <= 0 || h <= 0 || method <= MDRT_UPSCALE_OFF || method >= MDRT_UPSCALE_COUNT) {
        if (w > 0 && h > 0)
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) out[y * out_pitch + x] = in[y * pitch + x];
        return;
    }
    int pw = 0;
    struct up_ctx c;
    c.pad = padded_copy(&(image){ in, w, h, pitch }, &pw);
    if (!c.pad) return;
    c.pw = pw; c.w = w; c.h = h; c.out = out; c.op = out_pitch;
    switch (method) {
    case MDRT_UPSCALE_SCALE2X: parallel_rows(scale2x_rows, &c, h); break;
    case MDRT_UPSCALE_SCALE3X: parallel_rows(scale3x_rows, &c, h); break;
    case MDRT_UPSCALE_MMPX2X: parallel_rows(mmpx_rows, &c, h); break;
    case MDRT_UPSCALE_MMPX4X: {
        if (!scratch) return;
        struct up_ctx c1 = c;
        c1.out = scratch; c1.op = 2 * w;
        parallel_rows(mmpx_rows, &c1, h);
        image twice = { scratch, 2 * w, 2 * h, 2 * w };
        int pw2 = 0;
        const uint32_t *pad2 = padded_copy(&twice, &pw2);
        if (!pad2) return;
        struct up_ctx c2 = { pad2, pw2, 2 * w, 2 * h, out, out_pitch };
        parallel_rows(mmpx_rows, &c2, 2 * h);
        break;
    }
    case MDRT_UPSCALE_XBR2X: case MDRT_UPSCALE_XBR3X: case MDRT_UPSCALE_XBR4X: {
        int n = methods[method].factor;
        int lw = w + 4, lh = h + 4;
        int32_t *xbr_luma = scratch && lw * lh <= 4 * w * h ? (int32_t *)(void *)scratch : malloc((size_t)lw * lh * sizeof *xbr_luma);
        if (!xbr_luma) return;
        for (int y = -2; y < h + 2; y++)
            for (int x = -2; x < w + 2; x++)
                xbr_luma[(y + 2) * lw + x + 2] = yw(c.pad[(size_t)(y + UP_PAD) * (size_t)pw + (size_t)(x + UP_PAD)]);
        struct xbr_ctx xc = { c.pad, pw, w, h, out, out_pitch, n, xbr_luma, lw, xbr_ramp(n) };
        parallel_rows(xbr_rows, &xc, h);
        if ((void *)xbr_luma != (void *)scratch) free(xbr_luma);
        break;
    }
    default: break;
    }
}
