/* Rendering backend: the PSP's GE (gfx_gu.c) or a software renderer on the Mac (gfx_sw.c) that works
 * the same way, so a Mac run shows what the PSP will draw (MT_SHOTS saves PNG screenshots).
 *
 * gfx.c sends triangles with camera-space positions (the N64 modelview applied on the CPU, so
 * vertices loaded under different matrices can share a triangle); the backend applies the
 * projection, the viewport and the depth test, interpolates with perspective, textures and blends.
 * Triangles arrive clipped: inside the near and far planes and a guard band, w > 0.
 * Screen coordinates are PSP pixels (480x272); depth 0..65535, larger = nearer (cleared to 0). */
#ifndef GFX_BE_H
#define GFX_BE_H

#include <stdint.h>

#define GB_W 480
#define GB_H 272

typedef struct { float u, v; uint32_t color; float x, y, z; } GbVertex;   /* color 0xAABBGGRR; GE vertex order */

enum { GB_TFX_MODULATE, GB_TFX_DECAL, GB_TFX_BLEND, GB_TFX_REPLACE, GB_TFX_ADD };   /* = GU_TFX_* */
/* SCREEN: src + dst * (1 - src); ADD: src + dst; MUL: src * dst */
enum { GB_BLEND_NONE, GB_BLEND_ALPHA, GB_BLEND_SCREEN, GB_BLEND_ADD, GB_BLEND_MUL, GB_BLEND_FIX };   /* FIX: source + destination * blend_fix */
/* texture pixel formats (= GU_PSM_*): 16-bit ones are R in the low bits, A in the top ones */
enum { GB_PSM_5650 = 0, GB_PSM_5551 = 1, GB_PSM_4444 = 2, GB_PSM_8888 = 3 };

typedef struct {
    const void* tex;              /* tw x th texels in format psm, powers of two up to 512; NULL: no texture */
    int tw, th, psm;              /* GB_PSM_*; 8888 is 0xAABBGGRR */
    int wrap_s, wrap_t;           /* 1 repeat, 0 clamp */
    int linear;
    int tbw;                      /* texels per row when not tw (a picture, or an image the GPU draws) */
    int pic;                      /* the texture is a picture of the screen (gb_shown/gb_drawn): GB_W x GB_H valid */
    float su, sv, ou, ov;         /* triangles: texture coordinate = vertex uv * scale + offset (0..1 = the texture) */
    int tfx, tex_alpha;           /* GB_TFX_*, use the texel alpha */
    uint32_t env;                 /* texture environment colour (GB_TFX_BLEND) */
    int alpha_test, alpha_ref;    /* draw only alpha > ref */
    int blend;                    /* GB_BLEND_*: source alpha over destination, or the destination mixed in */
    uint32_t blend_fix;           /* GB_BLEND_FIX: the destination's factor per channel (0xBBGGRR) */
    int depth_test, depth_write;  /* test: nearer or equal passes */
    int depth_bias;               /* decals: added to the depth before the test */
    int alpha_write, alpha_val;   /* draws into an image (gb_target_bind): the alpha written where drawn */
} GbState;

/* Images the GPU draws into and then textures from (the N64 game draws shadows and effects into
 * small images): the PSP renders them in VRAM. stride and h are powers of two, stride >= 64;
 * psm GB_PSM_5551 or GB_PSM_8888. px is also the texture pointer (GbState.tex with tbw = stride). */
typedef struct { void* px; int stride, h, psm; } GbTarget;

int  gb_init(void);                         /* 0 when the screen is ready */
void gb_begin(uint32_t clear_color);        /* start a frame: colour cleared, depth 0 */
void gb_present(uint64_t due_us, uint64_t game_us);   /* end the frame; show it at the vblank nearest due_us
                                            * (0: the next one), at most one frame waiting (a second waits
                                            * here); game_us: its game time, for gfx_shown */
void gfx_shown(uint64_t game_us, uint64_t shown_us);   /* backend (any thread): a frame went on screen */
void gb_text_mode(void);                    /* stop drawing and give the screen back to the debug text (errors) */
void gb_viewport(float cx, float cy, float hw, float hh);   /* x = cx + ndc.x * hw, y = cy - ndc.y * hh */
void gb_scissor(int x0, int y0, int x1, int y1);            /* PSP pixels, x1 and y1 excluded */
void gb_projection(const float m[16]);      /* N64 layout: clip = (x, y, z, 1) * m (row vectors) */
void gb_state(const GbState* s);
GbVertex* gb_arena(int* capacity);          /* this frame's vertex store; indices count from its start */
void gb_draw(const uint16_t* idx, int n);   /* n indices into the arena, 3 per triangle; idx may be reused after */
void gb_rect(const GbVertex v[2], int flip);   /* 2D rectangle: corners x, y in PSP pixels (z = depth),
                                                * u, v in texels; flip: u runs down, v across */
void gb_clear_depth(void);
void gb_fill_depth(int x0, int y0, int x1, int y1, float z);   /* depth z (0 far .. 65535 near) in PSP pixels, colour kept */
void gb_texture_ready(const void* p, int bytes);  /* the CPU wrote a texture: make it visible to the GPU */
uint32_t gb_frame(void);                    /* frames presented so far */
const void* gb_shown(int* stride);      /* the last frame presented (RGBA8888, stride in pixels); NULL before the first */
/* The picture on screen with img (w x h, 0xAARRGGBB) blended over it, scaled to dw x dh at x0, y0;
 * the game is stopped (no frame being drawn). gb_notice_off: the picture as it was. */
void gb_notice(const uint32_t* img, int w, int h, int x0, int y0, int dw, int dh);
void gb_notice_off(void);
const void* gb_drawn(int* stride);
const void* gb_row(const void* p, int n);   /* n pixels from p (of gb_shown/gb_drawn), read at CPU speed */
int  gb_target_new(GbTarget* t, int stride, int h, int psm);   /* 0: done; the pixels are undefined */
void gb_target_free(GbTarget* t);
void gb_target_bind(const GbTarget* t);    /* draws go into t from here (NULL: the frame's picture); send the
                                            * scissor, viewport and state again after it (t's pixels) */
void gb_target_put(const GbTarget* t, int y0, int y1, const void* rows);   /* CPU pixels into rows [y0, y1), t's format */
const void* gb_target_row(const GbTarget* t, int y);    /* row y as the CPU reads it (after gb_wait_gpu) */
uint32_t gb_target_free_bytes(void);
int gb_picture_psm(void);                 /* the pictures' format: GB_PSM_5650 (PSP) or GB_PSM_8888 */
const void* gb_picture(int drawn, int* stride);   /* the picture being drawn (1) or the last shown, for the GPU to
                                                       * texture from later in this frame: no wait */
void gb_wait_gpu(void);                     /* the GPU has drawn everything sent so far (textures it used may be reused) */      /* the frame being drawn, with everything sent so far drawn (RGBA8888); NULL outside a frame */

/* Backend statistics for the log: time waiting for the GPU at the end of frames, display list
 * peak bytes and restarts, triangles dropped for lack of index space. */
extern uint64_t gb_sync_us;
extern uint32_t gb_list_peak, gb_list_restarts, gb_dropped, gb_mid_syncs;
extern uint32_t gb_ge_resets;            /* PSP: GE queues the watchdog cancelled */
extern volatile uint64_t gb_sync_since;  /* PSP: when the GE wait in progress started (0: none) */
void gb_ge_unstick(char* buf, int n);    /* PSP: what the GE was given last, then its queue cancelled */
extern uint32_t gb_wrong_target;   /* frames that ended with the GE drawing into another picture (must stay 0) */
extern uint64_t gb_hold_us;        /* time a finished frame waited for the one before to go on screen */
extern uint32_t gb_replaced;       /* frames replaced by a newer one before they were shown */

#endif
