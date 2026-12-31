/* The picture, a line at a time, from the VDP state as it stands when the line is drawn: the
 * composition draws each line as its clock passes the line's start (mdrt_vdp_line_start), so
 * writes made during the display change the lines after them; a client that writes only in the
 * vertical blank gets the whole frame drawn at the handshake. Layers from back to front: the
 * backdrop (R7), then per pixel the highest of B low, A low, sprites low, B high, A high, sprites
 * high that is not transparent (genvdp.txt "priority"). Plane A is replaced by the window inside
 * its area. No shadow / highlight or interlace yet. */
#include <string.h>
#include "mdrt/vdp.h"

#define MDRT_LINE_MCLKS_VDP 3420                         /* master clocks a line */

static uint16_t vword(const mdrt_vdp *v, uint32_t a)
{
    a &= 0xFFFE;
    return (uint16_t)(v->s.vram[a] << 8 | v->s.vram[a + 1]);
}

/* the colour index (0-15) of pixel x, y of the tile named by name table entry e (4 bits per
 * pixel, the left pixel in the high nibble; bits 11 / 12 flip) */
static int tile_pixel(const mdrt_vdp *v, uint16_t e, int x, int y)
{
    if (e & 0x0800) x = 7 - x;
    if (e & 0x1000) y = 7 - y;
    uint8_t b = v->s.vram[(uint32_t)((e & 0x7FF) << 5) + (uint32_t)(y << 2) + (uint32_t)(x >> 1)];
    return (x & 1) ? (b & 0xF) : (b >> 4);
}

/* a layer's line: colour (palette << 4 | index, 0 = transparent) and priority per pixel */
struct layer { uint8_t col[MDRT_VDP_MAX_WIDTH], pri[MDRT_VDP_MAX_WIDTH]; };

static int clamp_extra(int extra_columns)
{
    if (extra_columns < 0) return 0;
    if (extra_columns > MDRT_VDP_MAX_EXTRA) return MDRT_VDP_MAX_EXTRA;
    return extra_columns;
}

static int output_width(const mdrt_vdp *v, int extra_columns)
{
    int base = mdrt_vdp_width(v);
    if (base != 320 || extra_columns <= 0) return base;
    return 320 + clamp_extra(extra_columns) * 8;
}

int mdrt_vdp_render_width(const mdrt_vdp *v, int extra_columns) { return output_width(v, extra_columns); }

/* the x of the original picture's left edge: the side bands are equal, shifted right by x_shift
 * (clamped so the active width stays inside the output) */
static int wide_center(const mdrt_vdp *v, int extra_columns, int x_shift)
{
    int base_w = mdrt_vdp_width(v), out_w = output_width(v, extra_columns);
    int center = (out_w - base_w) / 2;
    if (base_w != 320 || extra_columns <= 0) return center;
    if (x_shift < 0) x_shift = 0;
    if (x_shift > center) x_shift = center;
    return center + x_shift;
}

/* a tile's pixels in a layer from output x: px is its source pixel at x and the run stays inside
 * one tile (so the name table entry and the tile's row are read once for the run) */
static void scroll_run(const mdrt_vdp *v, struct layer *out, int x, int px, int py, int run, uint16_t e)
{
    const uint8_t *vram = v->s.vram;
    int fy = py & 7, y = (e & 0x1000) ? 7 - fy : fy;
    const uint8_t *row = vram + ((uint32_t)(e & 0x7FF) << 5) + ((uint32_t)y << 2);
    uint8_t pal = (uint8_t)(((e >> 13) & 3) << 4), pr = (uint8_t)(e >> 15);
    int flip = (e & 0x0800) != 0;
    for (int i = 0; i < run; i++) {
        int tx = (px + i) & 7;
        if (flip) tx = 7 - tx;
        uint8_t b = row[tx >> 1];
        uint8_t c = (uint8_t)((tx & 1) ? (b & 0xF) : (b >> 4));
        out->col[x + i] = (uint8_t)(c ? (pal | c) : 0);
        out->pri[x + i] = pr;
    }
}

/* how many pixels from x to end keep one source tile (with the window bug's jump and wrap) */
static int scroll_run_len(int x, int end, int center, int hscroll, int bug_x, int fine, int xmask, int *px_out)
{
    int sx = x - center;
    int px = (sx - hscroll + (bug_x && sx >= bug_x && sx < bug_x + fine ? 16 : 0)) & xmask;
    int run = 8 - (px & 7);
    if (run > end - x) run = end - x;
    if (bug_x && fine) {
        if (sx < bug_x && sx + run > bug_x) run = bug_x - sx;
        else if (sx >= bug_x && sx < bug_x + fine && sx + run > bug_x + fine) run = bug_x + fine - sx;
    }
    *px_out = px;
    return run;
}

/* bug_x: plane A's left edge next to a window on the left (0 when none), in the plane's source
 * pixels. The partly shown plane A column there shows the tiles of the column after it (the
 * "window bug": the vdptest vector, docs/HARDWARE.md). In wide mode the output x is the source x
 * plus center; side columns clamp per-cell VSRAM columns to the active area's 0..19. */
static void scroll_plane(const mdrt_vdp *v, int line, uint32_t table, int hscroll, int plane, int out_w, int base_w, int center, int bug_x, int wide, struct layer *out)
{
    static const int cells[4] = { 32, 64, 32, 128 };      /* R16: 00 32, 01 64, 11 128 */
    int w = cells[v->s.reg[16] & 3], h = cells[(v->s.reg[16] >> 4) & 3];
    /* R11 bit 2: vertical scroll per 2-cell column. The columns are the plane's, moved by its fine
     * horizontal scroll: column c starts at x = (hscroll & 15) + 16 c and uses VSRAM word 2c (A) or
     * 2c + 1 (B). A partly shown column at the left takes, in H40, the AND of VSRAM words 38 and
     * 39 for both planes, and in H32 no vertical scroll (the vdptest vector; docs/HARDWARE.md). */
    int fine = hscroll & 15;
    int left = (base_w == 320) ? (v->s.vsram[38] & v->s.vsram[39]) : 0;
    int lastcol = (base_w >> 4) - 1;
    int ymask = h * 8 - 1, xmask = w * 8 - 1;
    if (!(v->s.reg[11] & 4)) {                            /* the plane's one vertical scroll */
        int py = (line + v->s.vsram[plane]) & ymask;
        for (int x = 0; x < out_w; ) {
            int px, run = scroll_run_len(x, out_w, center, hscroll, bug_x, fine, xmask, &px);
            uint16_t e = vword(v, table + (uint32_t)(((py >> 3) * w + (px >> 3)) << 1));
            scroll_run(v, out, x, px, py, run, e);
            x += run;
        }
        return;
    }
    /* vertical scroll per 2-cell column: each column holds one VSRAM word for its 16 pixels */
    int x = 0, col_end = center + fine;
    while (x < out_w) {
        int vs, end;
        if (x < center) {                                 /* the wide left columns clamp to column 0 */
            vs = v->s.vsram[plane];
            end = center;
        } else if (fine > 0 && x < col_end) {             /* the partly shown column at the left */
            vs = wide ? v->s.vsram[plane] : left;
            end = col_end;
        } else {
            int sx = x - center;
            int col = (sx - fine) >> 4;
            if (col < 0) col = 0;
            if (col > lastcol) col = lastcol;
            vs = v->s.vsram[(col * 2 + plane) % 40];
            end = col == lastcol ? out_w : center + fine + (col + 1) * 16;
        }
        if (end > out_w) end = out_w;
        if (end <= x) end = x + 1;
        int py = (line + vs) & ymask;
        while (x < end) {
            int px, run = scroll_run_len(x, end, center, hscroll, bug_x, fine, xmask, &px);
            uint16_t e = vword(v, table + (uint32_t)(((py >> 3) * w + (px >> 3)) << 1));
            scroll_run(v, out, x, px, py, run, e);
            x += run;
        }
    }
}

/* the window's columns on this line (R17: right / left of a 2-cell column, R18: below / above a
 * cell row; a line inside the vertical area is all window) */
static void window_span(const mdrt_vdp *v, int line, int width, int *x0, int *x1)
{
    int wy = (v->s.reg[18] & 0x1F) * 8;
    if ((v->s.reg[18] & 0x80) ? line >= wy : line < wy) { *x0 = 0; *x1 = width; return; }
    int wx = (v->s.reg[17] & 0x1F) * 16;
    if (wx > width) wx = width;
    if (v->s.reg[17] & 0x80) { *x0 = wx; *x1 = width; } else { *x0 = 0; *x1 = wx; }
}

/* the sprites on a line, in link order from entry 0; the first opaque pixel wins. Y, size and
 * link come from the sprite cache, tile and X from VRAM. Per line at most 20 sprites and 320
 * pixels in H40 (16 and 256 in H32); a sprite at X 0 (raw) after another sprite on the line hides
 * the rest of the line's sprites. Sprite tiles go down the columns first. */
static void sprites(const mdrt_vdp *v, int line, int out_w, int center, struct layer *out)
{
    int h40 = mdrt_vdp_width(v) == 320;
    uint32_t base = h40 ? (uint32_t)(v->s.reg[5] & 0x7E) << 9 : (uint32_t)(v->s.reg[5] & 0x7F) << 9;
    int total = h40 ? 80 : 64, per_line = h40 ? 20 : 16, dots = h40 ? 320 : 256;
    memset(out->col, 0, sizeof out->col);
    int link = 0, seen = 0, shown = 0, masked = 0;
    while (seen++ < total) {
        const uint8_t *c = v->sat + link * 8;
        int y = ((c[0] << 8 | c[1]) & 0x3FF) - 128;
        int sh = (c[2] & 3) + 1, sw = ((c[2] >> 2) & 3) + 1;
        int next = c[3] & 0x7F;
        if (line >= y && line < y + sh * 8) {
            if (++shown > per_line) break;
            uint32_t s = base + (uint32_t)(link << 3);
            uint16_t e = vword(v, s + 4);
            int rawx = vword(v, s + 6) & 0x1FF, x = rawx - 128 + center;
            if (rawx == 0 && shown > 1) masked = 1;
            int row = line - y;
            if (e & 0x1000) row = sh * 8 - 1 - row;
            for (int cx = 0; cx < sw * 8; cx++) {
                if (dots-- <= 0) break;
                int sx = x + cx;
                if (masked || sx < 0 || sx >= out_w || out->col[sx]) continue;
                int tx = (e & 0x0800) ? sw * 8 - 1 - cx : cx;
                uint16_t t = (uint16_t)((e & 0x7FF) + (tx >> 3) * sh + (row >> 3));
                int p = tile_pixel(v, (uint16_t)(t & 0x7FF), tx & 7, row & 7);
                if (!p) continue;
                out->col[sx] = (uint8_t)((((e >> 13) & 3) << 4) | p);
                out->pri[sx] = (uint8_t)(e >> 15);
            }
            if (masked || dots <= 0) break;
        }
        if (!next || next >= total) break;
        link = next;
    }
}

/* one line into o (active width, or wide with extra columns); each pixel's colour (palette << 4 |
 * index, 0 the backdrop) into idx too when it is given */
static void draw_line(const mdrt_vdp *v, int line, int extra_columns, uint16_t *o, uint8_t *idx, int x_shift, int left_clamp)
{
    int base_w = mdrt_vdp_width(v), out_w = output_width(v, extra_columns);
    int center = wide_center(v, extra_columns, x_shift);
    uint16_t back = v->s.cram[v->s.reg[7] & 0x3F];
    if (!(v->s.reg[1] & 0x40)) {                          /* R1 DISP off: the backdrop */
        for (int x = 0; x < out_w; x++) o[x] = back;
        if (idx) memset(idx, 0, (size_t)out_w);
        return;
    }
    uint32_t ta = (uint32_t)(v->s.reg[2] & 0x38) << 10, tb = (uint32_t)(v->s.reg[4] & 7) << 13;
    uint32_t tw = base_w == 320 ? (uint32_t)(v->s.reg[3] & 0x3C) << 10 : (uint32_t)(v->s.reg[3] & 0x3E) << 10;
    uint32_t hs = (uint32_t)(v->s.reg[13] & 0x3F) << 10;
    int wcells = base_w == 320 ? 64 : 32;
    struct layer a, b, s;
    int hl = 0;                                           /* R11 bits 1-0: per cell (2) or line (3) */
    if ((v->s.reg[11] & 3) == 2) hl = line & ~7;
    else if ((v->s.reg[11] & 3) == 3) hl = line;
    int hsa = vword(v, hs + (uint32_t)(hl << 2)) & 0x3FF, hsb = vword(v, hs + (uint32_t)(hl << 2) + 2) & 0x3FF;
    int sw0, sw1;
    window_span(v, line, base_w, &sw0, &sw1);
    int full = sw0 == 0 && sw1 == base_w;              /* (the HUD bar spans the screen) */
    int w0 = full && extra_columns > 0 ? 0 : center + sw0;
    int w1 = full && extra_columns > 0 ? out_w : center + sw1;
    scroll_plane(v, line, tb, hsb, 1, out_w, base_w, center, 0, extra_columns > 0, &b);
    if (left_clamp && extra_columns > 0 && center > 0 && b.col[center] == 0) {
        for (int x = 0; x < center; x++) { b.col[x] = 0; b.pri[x] = 0; }
    }
    scroll_plane(v, line, ta, hsa, 0, out_w, base_w, center, (sw0 == 0 && sw1 > 0 && sw1 < base_w) ? sw1 : 0, extra_columns > 0, &a);
    int lastw = (base_w >> 3) - 1;
    for (int x = w0; x < w1; x++) {
        int sx = x - center;
        int col = sx < 0 ? 0 : sx >> 3;                  /* (the side columns copy the HUD's edge) */
        if (full && extra_columns > 0 && col > lastw) col = lastw;
        uint16_t e = vword(v, tw + (uint32_t)(((line >> 3) * wcells + col) << 1));
        int c = tile_pixel(v, e, sx & 7, line & 7);
        a.col[x] = (uint8_t)(c ? (((e >> 13) & 3) << 4) | c : 0);
        a.pri[x] = (uint8_t)(e >> 15);
    }
    sprites(v, line, out_w, center, &s);
    const uint8_t *scol = s.col, *spri = s.pri, *acol = a.col, *apri = a.pri, *bcol = b.col, *bpri = b.pri;
    const uint16_t *cram = v->s.cram;
    int lcb = (v->s.reg[0] & 0x20) != 0;
    for (int x = 0; x < out_w; x++) {
        uint8_t sc = scol[x], ac = acol[x], bc = bcol[x], c;
        if (sc && spri[x]) c = sc;
        else if (ac && apri[x]) c = ac;
        else if (bc && bpri[x]) c = bc;
        else if (sc) c = sc;
        else if (ac) c = ac;
        else c = bc;
        int sx = x - center;
        if (lcb && sx >= 0 && sx < 8) c = 0;              /* R0 LCB: the left column blanked */
        o[x] = c ? cram[c] : back;
        if (idx) idx[x] = c;
    }
}

void mdrt_vdp_render_lines_wide_shift(const mdrt_vdp *v, uint16_t *out, int pitch, int from, int to, int extra_columns, int x_shift)
{
    int height = mdrt_vdp_height(v);
    if (from < 0) from = 0;
    if (to > height) to = height;
    for (int line = from; line < to; line++) draw_line(v, line, extra_columns, out + line * pitch, NULL, x_shift, 0);
}

void mdrt_vdp_render_lines_wide(const mdrt_vdp *v, uint16_t *out, int pitch, int from, int to, int extra_columns)
{
    mdrt_vdp_render_lines_wide_shift(v, out, pitch, from, to, extra_columns, 0);
}

void mdrt_vdp_render_lines(const mdrt_vdp *v, uint16_t *out, int pitch, int from, int to)
{
    mdrt_vdp_render_lines_wide(v, out, pitch, from, to, 0);
}

void mdrt_vdp_render(const mdrt_vdp *v, uint16_t *out, int pitch) { mdrt_vdp_render_lines(v, out, pitch, 0, mdrt_vdp_height(v)); }

void mdrt_vdp_render_wide_shift(const mdrt_vdp *v, uint16_t *out, int pitch, int extra_columns, int x_shift)
{
    mdrt_vdp_render_lines_wide_shift(v, out, pitch, 0, mdrt_vdp_height(v), extra_columns, x_shift);
}

void mdrt_vdp_render_wide(const mdrt_vdp *v, uint16_t *out, int pitch, int extra_columns)
{
    mdrt_vdp_render_wide_shift(v, out, pitch, extra_columns, 0);
}

/* ---- the beam: a frame drawn a line at a time ------------------------------------------------ */

#define HBLANK_MCLKS 860                                  /* a line's horizontal blank, from its start */

static uint8_t *beam_idx(mdrt_vdp_beam *b) { return b->extra > 0 ? b->widx : b->idx; }

/* keep the active-width line (idx and the narrow picture) in step with a wide line */
static void sync_narrow(mdrt_vdp_beam *b, int line)
{
    if (b->extra <= 0) return;
    const mdrt_vdp *v = b->v;
    int base_w = mdrt_vdp_width(v);
    int center = wide_center(v, b->extra, b->shift);
    memcpy(b->idx, b->widx + center, (size_t)base_w);
    if (b->narrow) {
        const uint16_t *src = b->out + line * b->pitch + center;
        uint16_t *dst = b->narrow + line * b->narrow_pitch;
        memcpy(dst, src, (size_t)base_w * sizeof *dst);
    }
}

static void recolour(mdrt_vdp_beam *b, int line)
{
    const mdrt_vdp *v = b->v;
    int width = output_width(v, b->extra);
    uint16_t *o = b->out + line * b->pitch, back = v->s.cram[v->s.reg[7] & 0x3F];
    uint8_t *idx = beam_idx(b);
    for (int x = 0; x < width; x++) o[x] = idx[x] ? v->s.cram[idx[x]] : back;
    sync_narrow(b, line);
}

static void blank(mdrt_vdp_beam *b, int line, int from, int to)
{
    const mdrt_vdp *v = b->v;
    int width = output_width(v, b->extra);
    if (from < 0) from = 0;
    if (to > width) to = width;
    uint16_t *o = b->out + line * b->pitch, back = v->s.cram[v->s.reg[7] & 0x3F];
    uint8_t *idx = beam_idx(b);
    for (int x = from; x < to; x++) { o[x] = back; idx[x] = 0; }
    sync_narrow(b, line);
}

static void beam_draw_line(mdrt_vdp_beam *b, int line)
{
    draw_line(b->v, line, b->extra, b->out + line * b->pitch, beam_idx(b), b->shift, b->left_clamp);
    sync_narrow(b, line);
}

/* a write in the line last drawn, at b->now: the oracle's rules (docs/HARDWARE.md, 2026-10-16) */
static void beam_hook(void *user, int what, unsigned changed)
{
    mdrt_vdp_beam *b = user;
    const mdrt_vdp *v = b->v;
    int line = b->drawn - 1;
    if (line < 0 || !changed || b->quiet) return;
    uint32_t start = mdrt_vdp_line_start(v, line);
    if (b->now < start || b->now - start >= MDRT_LINE_MCLKS_VDP) return;
    uint32_t offset = b->now - start;
    int disp = v->s.reg[1] & 0x40;
    int base_w = mdrt_vdp_width(v), out_w = output_width(v, b->extra);
    int center = wide_center(v, b->extra, b->shift);
    if (what >= 64) {                                     /* CRAM: recoloured */
        if (offset <= HBLANK_MCLKS && (disp || what - 64 == (v->s.reg[7] & 0x3F))) recolour(b, line);
    } else if (what == 7) {                               /* the backdrop: recoloured */
        if ((changed & 0x3F) && offset <= HBLANK_MCLKS) recolour(b, line);
    } else if (what >= 2 && what <= 4) {                  /* a name table: drawn again */
        if (disp && offset <= HBLANK_MCLKS) beam_draw_line(b, line);
    } else if (what == 1 && (changed & 0x40)) {           /* the display on or off */
        if (offset <= HBLANK_MCLKS) { beam_draw_line(b, line); return; }
        int px = (int)(offset - HBLANK_MCLKS) / ((v->s.reg[12] & 1) ? 8 : 10) + 16;
        if (px >= base_w) return;
        int ax = center + px;
        if (disp) { beam_draw_line(b, line); blank(b, line, 0, ax); }
        else blank(b, line, ax, out_w);
    }
}

static void beam_start(mdrt_vdp_beam *b, mdrt_vdp *v, uint16_t *out, int pitch, int extra_columns)
{
    b->v = v;
    b->out = out;
    b->pitch = pitch;
    b->drawn = 0;
    b->now = 0;
    b->quiet = 0;
    b->extra = clamp_extra(extra_columns);
    b->shift = 0;
    b->left_clamp = 0;
    b->narrow = NULL;
    b->narrow_pitch = 0;
    memset(b->idx, 0, sizeof b->idx);
    memset(b->widx, 0, sizeof b->widx);
    mdrt_vdp_set_write_hook(v, beam_hook, b);
}

void mdrt_vdp_beam_start(mdrt_vdp_beam *b, mdrt_vdp *v, uint16_t *out, int pitch)
{
    beam_start(b, v, out, pitch, 0);
}

void mdrt_vdp_beam_start_wide(mdrt_vdp_beam *b, mdrt_vdp *v, uint16_t *out, int pitch, int extra_columns)
{
    beam_start(b, v, out, pitch, extra_columns);
}

void mdrt_vdp_beam_set_narrow(mdrt_vdp_beam *b, uint16_t *out, int pitch)
{
    b->narrow = out;
    b->narrow_pitch = pitch;
}

void mdrt_vdp_beam_set_shift(mdrt_vdp_beam *b, int x_shift)
{
    b->shift = b->extra > 0 ? x_shift : 0;
}

void mdrt_vdp_beam_set_left_clamp(mdrt_vdp_beam *b, int clamp)
{
    b->left_clamp = b->extra > 0 && clamp != 0;
}

void mdrt_vdp_beam_line(mdrt_vdp_beam *b)
{
    if (b->drawn >= mdrt_vdp_height(b->v)) return;
    if (!b->quiet) beam_draw_line(b, b->drawn);
    b->drawn++;
}

void mdrt_vdp_beam_to(mdrt_vdp_beam *b, uint32_t t)
{
    int height = mdrt_vdp_height(b->v);
    while (b->drawn < height && mdrt_vdp_line_start(b->v, b->drawn) <= t) mdrt_vdp_beam_line(b);
    b->now = t;
}

uint32_t mdrt_vdp_rgb(uint16_t colour, int curve)
{
    static const uint8_t linear[8] = { 0, 36, 73, 109, 146, 182, 219, 255 };
    static const uint8_t gpgx[8] = { 0, 34, 68, 102, 136, 170, 204, 238 };
    static const uint8_t console[8] = { 0, 52, 87, 116, 144, 172, 206, 255 };
    const uint8_t *t = curve == MDRT_RGB_CONSOLE ? console : curve == MDRT_RGB_GPGX ? gpgx : linear;
    return (uint32_t)t[(colour >> 1) & 7] << 16 | (uint32_t)t[(colour >> 5) & 7] << 8 | t[(colour >> 9) & 7];
}
