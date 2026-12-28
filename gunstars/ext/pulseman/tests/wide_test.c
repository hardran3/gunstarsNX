/* Widescreen through the composition: mdrt_set_wide(10) presents 400x224 with the original
 * 320x224 picture at x + 40, and the state stays the narrow console's state. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "check.h"
#include "mdrt/mdrt.h"

#define FRAMES 5
static uint16_t narrow[FRAMES][320 * 240];

typedef struct run {
    int wide, frames, bad;
    int width[FRAMES], height[FRAMES], pitch[FRAMES];
} run;

static void present(void *user, const uint16_t *px, int w, int h, int pitch)
{
    run *r = user;
    int f = r->frames++;
    if (f >= FRAMES) return;
    r->width[f] = w; r->height[f] = h; r->pitch[f] = pitch;
    if (w < 320 || h > 240) { r->bad++; return; }
    if (r->wide) {
        if (w != 400 || pitch != 400) { r->bad++; return; }
        for (int y = 0; y < h; y++)
            for (int x = 0; x < 320; x++)
                if (px[y * pitch + 40 + x] != narrow[f][y * 320 + x]) { r->bad++; return; }
    } else {
        if (w != 320 || pitch != 320) { r->bad++; return; }
        for (int y = 0; y < h; y++) memcpy(narrow[f] + y * 320, px + y * pitch, 320 * sizeof *px);
    }
}

static void game(mdrt *m)
{
    mdrt_vdp *v = mdrt_get_vdp(m);
    static const uint8_t regs[] = { 0x04, 0x44, 0x30, 0x3C, 0x07, 0x6C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0x37, 0x00, 0x02, 0x01 };
    for (int r = 0; r < (int)sizeof regs; r++) mdrt_vdp_ctrl16(v, (uint16_t)(0x8000 | r << 8 | regs[r]));
    mdrt_vdp_ctrl32(v, 0xC0000000);                       /* CRAM */
    for (int c = 0; c < 16; c++) mdrt_vdp_data16(v, (uint16_t)((c & 7) << 1 | (c >> 1 & 7) << 5 | (7 - (c & 7)) << 9));
    mdrt_vdp_ctrl32(v, 0x40200000);                       /* tile 1: stripes */
    for (int i = 0; i < 16; i++) mdrt_vdp_data16(v, (uint16_t)(0x1234 * (i + 1)));
    mdrt_vdp_ctrl32(v, 0x40400000);                       /* tile 2: solid */
    for (int i = 0; i < 16; i++) mdrt_vdp_data16(v, 0x8888);
    mdrt_vdp_ctrl32(v, 0x40000003);                       /* plane A at $C000: 64 x 32 cells */
    for (int i = 0; i < 64 * 32; i++) mdrt_vdp_data16(v, (uint16_t)((i % 64) < 32 ? 1 : 2));
    for (int f = 0; f < FRAMES; f++) {
        mdrt_vdp_ctrl32(v, 0x5C000003);                   /* hscroll table at $DC00 */
        mdrt_vdp_data16(v, (uint16_t)(f * 3));
        mdrt_vdp_data16(v, (uint16_t)(f * 5));
        mdrt_vblank_end(m);
        mdrt_wait_vblank(m);
    }
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

static void one(int wide, uint64_t *hash, size_t *size)
{
    run r = { .wide = wide };
    mdrt_config c = { 0 };
    c.audio_rate = 48000;
    c.platform = (mdrt_platform){ .user = &r, .present = present };
    mdrt *m = mdrt_new(&c);
    CHECK(m != NULL);
    if (!m) return;
    CHECK_EQ(mdrt_wide(m), 0);
    CHECK_EQ(mdrt_set_wide(m, wide ? 10 : 0), 0);
    CHECK_EQ(mdrt_wide(m), wide ? 10 : 0);
    CHECK_EQ(mdrt_set_wide(m, -1), -1);
    CHECK_EQ(mdrt_set_wide(m, MDRT_VDP_MAX_EXTRA + 1), -1);
    CHECK_EQ(mdrt_wide(m), wide ? 10 : 0);
    game(m);
    CHECK_EQ(r.frames, FRAMES);
    CHECK_EQ(r.bad, 0);
    for (int f = 0; f < FRAMES; f++) {
        CHECK_EQ(r.width[f], wide ? 400 : 320);
        CHECK_EQ(r.height[f], 224);
        CHECK_EQ(r.pitch[f], wide ? 400 : 320);
    }
    *size = mdrt_get_state(m, NULL, 0);
    uint8_t *b = malloc(*size);
    CHECK(b != NULL);
    if (b) *hash = fnv(0xCBF29CE484222325ull, b, mdrt_get_state(m, b, *size));
    free(b);
    mdrt_free(m);
}

int main(void)
{
    uint64_t hn = 0, hw = 0;
    size_t nn = 0, nw = 0;
    one(0, &hn, &nn);
    one(1, &hw, &nw);
    CHECK_EQ(nn, nw);
    CHECK(hn == hw);
    return check_done("wide_test");
}
