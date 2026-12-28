/* Minimal OpenGL ES2 renderer for the Switch SDL2 platform: textured quads, FBO targets,
 * and GPU upscalers (Scale2x, Scale3x, MMPX, xBR). Used only under __SWITCH__; other platforms
 * keep using SDL's renderer. */
#ifndef GUNSTARS_SWITCH_GLES_H
#define GUNSTARS_SWITCH_GLES_H
#include <SDL2/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct swgl_renderer swgl_renderer;
typedef struct swgl_texture swgl_texture;

enum { SWGL_BLEND_NONE, SWGL_BLEND_BLEND, SWGL_BLEND_MOD, SWGL_BLEND_ADD };
enum { SWGL_FILTER_NEAREST, SWGL_FILTER_LINEAR };

/* GPU upscalers; each value is its factor (1 for none), in mdrt_upscale's method order. */
enum { SWGL_UP_NONE, SWGL_UP_SCALE2X, SWGL_UP_SCALE3X, SWGL_UP_MMPX2X, SWGL_UP_MMPX4X,
       SWGL_UP_XBR2X, SWGL_UP_XBR3X, SWGL_UP_XBR4X };

int swgl_init(swgl_renderer **out, SDL_Window *win);
void swgl_shutdown(swgl_renderer *r);
void swgl_output_size(swgl_renderer *r, int *w, int *h);
void swgl_present(swgl_renderer *r);
void swgl_set_vsync(swgl_renderer *r, int on);
void swgl_clear(swgl_renderer *r);

swgl_texture *swgl_texture_create(swgl_renderer *r, int w, int h, int target, int blend, int filter);
void swgl_texture_destroy(swgl_renderer *r, swgl_texture *t);
void swgl_texture_update(swgl_renderer *r, swgl_texture *t, int x, int y, int w, int h, const void *px, int pitch);
void swgl_texture_set_blend(swgl_texture *t, int blend);
void swgl_texture_set_filter(swgl_texture *t, int filter);
void swgl_texture_set_mod(swgl_texture *t, int rr, int gg, int bb);

/* Render t into the bound target (or the screen when t == NULL); src/dst are pixels from the
 * top-left. src w/h <= 0 means the whole texture; dst w/h <= 0 means the whole target/output. */
void swgl_bind_target(swgl_renderer *r, swgl_texture *t);
void swgl_draw(swgl_renderer *r, swgl_texture *t, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh);

/* 1 when the shader for the GPU upscaler is ready. */
int swgl_upscale_supported(swgl_renderer *r, int method);
/* Upscale the active w x h region of src to dst ((w x h) times the method's factor) on the GPU.
 * mid is only used by MMPX 4x: its halfway target of (w * 2) by (h * 2). Other methods pass NULL. */
int swgl_upscale_render(swgl_renderer *r, int method, swgl_texture *src, swgl_texture *dst, swgl_texture *mid, int w, int h);

#ifdef __cplusplus
}
#endif
#endif
