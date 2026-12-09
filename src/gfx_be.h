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
enum { GB_BLEND_NONE, GB_BLEND_ALPHA, GB_BLEND_SCREEN, GB_BLEND_ADD, GB_BLEND_MUL };
/* texture pixel formats (= GU_PSM_*): 16-bit ones are R in the low bits, A in the top ones */
enum { GB_PSM_5551 = 1, GB_PSM_4444 = 2, GB_PSM_8888 = 3 };

typedef struct {
    const void* tex;              /* tw x th texels in format psm, powers of two up to 512; NULL: no texture */
    int tw, th, psm;              /* GB_PSM_*; 8888 is 0xAABBGGRR */
    int wrap_s, wrap_t;           /* 1 repeat, 0 clamp */
    int linear;
    int tbw;                      /* texels per row when not tw: a picture (gb_shown), GB_W x GB_H of it valid */
    float su, sv, ou, ov;         /* triangles: texture coordinate = vertex uv * scale + offset (0..1 = the texture) */
    int tfx, tex_alpha;           /* GB_TFX_*, use the texel alpha */
    uint32_t env;                 /* texture environment colour (GB_TFX_BLEND) */
    int alpha_test, alpha_ref;    /* draw only alpha > ref */
    int blend;                    /* GB_BLEND_*: source alpha over destination, or the destination mixed in */
    int depth_test, depth_write;  /* test: nearer or equal passes */
    int depth_bias;               /* decals: added to the depth before the test */
} GbState;

int  gb_init(void);                         /* 0 when the screen is ready */
void gb_begin(uint32_t clear_color);        /* start a frame: colour cleared, depth 0 */
void gb_present(void);                      /* end the frame and show it */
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
const uint32_t* gb_shown(int* stride);      /* the last frame presented (RGBA8888, stride in pixels); NULL before the first */
const uint32_t* gb_drawn(int* stride);
const uint32_t* gb_row(const uint32_t* p, int n);   /* n pixels from p (of gb_shown/gb_drawn), read at CPU speed */
void gb_wait_gpu(void);                     /* the GPU has drawn everything sent so far (textures it used may be reused) */      /* the frame being drawn, with everything sent so far drawn (RGBA8888); NULL outside a frame */

/* Backend statistics for the log: time waiting for the GPU at the end of frames, display list
 * peak bytes and restarts, triangles dropped for lack of index space. */
extern uint64_t gb_sync_us;
extern uint32_t gb_list_peak, gb_list_restarts, gb_dropped, gb_mid_syncs;
extern uint32_t gb_wrong_target;   /* frames that ended with the GE drawing into another picture (must stay 0) */

#endif
