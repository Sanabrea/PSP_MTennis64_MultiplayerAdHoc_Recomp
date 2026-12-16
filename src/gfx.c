/* F3DEX2 display lists -> the GE (gfx_gu.c) or the Mac's software renderer (gfx_sw.c).
 *
 * The game builds display lists for the RSP's F3DEX2 microcode (fifo/xbus 2.08) in its RAM; we read
 * them like the RSP would (physical addresses, 16 segments) and never write the game's RAM, so
 * drawing cannot change the game's state (needed for ad hoc lockstep).
 *
 *  - Vertices: the modelview is applied here (skinned models mix vertices loaded under different
 *    matrices in one triangle), the projection by the backend. Lighting, texture generation and fog
 *    are computed here as the RSP does. Triangles that cross the near or far plane or leave a guard
 *    band are clipped here: the GE drops any triangle with a vertex outside its depth range.
 *  - Textures: TMEM is emulated (LOADBLOCK with its odd-line word swap, LOADTILE, LOADTLUT), tiles
 *    are decoded to GE formats (16-bit where nothing is lost, else 8888) and cached by the hash of
 *    the TMEM bytes they use. Textures made from the screen or from images the CPU drew change
 *    every frame: they go to a per-frame area, not the cache.
 *  - Colour combiner: the GE has one texture stage with fixed functions, so each N64 combiner
 *    formula (two cycles) is reduced to "texel * M + K" per vertex and drawn as MODULATE (K = 0),
 *    ADD (M = 1), BLEND (M + K uniform) or MODULATE with M (approximation). See reduce(). The
 *    shadows (black at alpha a * (1 - silhouette)) multiply the screen by (1 - a) + a * silhouette.
 *
 *  - Images the game draws and then reads as textures (scoreboards, the speed sign, glows): the
 *    CPU draws their rectangles into shadow copies (never the game's RAM, own 768 KB block) and
 *    TMEM loads read the shadows. Copies of the screen read the backend's picture: the frame being
 *    drawn (the GE finishes what it was sent first) or the last one shown. Effects that copy the
 *    screen under a rectangle and mix it in the combiner are drawn with GE blending.
 *
 *  - Images drawn by the GE in VRAM (the players' shadow silhouettes, the VS screen's scratch
 *    image in the depth buffer's memory): drawn inside their own bounds only (the GE stops only at
 *    the scissor), read straight from VRAM, mirrored tiles by running the coordinate backwards.
 *
 * Not done yet: fog blending, the 304-wide menu layout centring, two-texture combiners (TEXEL1 is
 * taken as TEXEL0), LOD. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef __psp__
#include <malloc.h>
#endif
#include <string.h>
#include "lobby.h"
#include "rt.h"
#include "gfx.h"
#include "gfx_be.h"
#include "audio.h"

/* ---------- where the time goes (profiling build: prof.c samples g_gfx_phase) ---------- */

volatile uint8_t g_gfx_phase;
uint32_t g_gfx_phase_samples[GPH_N];
#define PHASE(p) uint8_t ph_prev_ = g_gfx_phase; g_gfx_phase = (p)
#define PHASE_END() (g_gfx_phase = ph_prev_)

/* ---------- RDRAM as the RSP/RDP see it: physical addresses, our word-swapped layout ---------- */

#define PMASK (RDRAM_SIZE - 1u)
static uint32_t bad_addr, bad_cmd_w0, cur_w0, cur_w1, bad_cmd_w1;
static uint8_t bad_phase;
static void note_bad(uint32_t pa);
static inline uint32_t chk(uint32_t pa) { if (pa >= RDRAM_SIZE && !bad_addr) note_bad(pa); return pa & PMASK; }
static inline uint32_t P32(uint32_t pa) { return *(const uint32_t*)(g_rdram + (chk(pa) & ~3u)); }
static inline uint32_t P16(uint32_t pa) { return *(const uint16_t*)(g_rdram + ((chk(pa) ^ 2) & ~1u)); }
static inline uint32_t P8(uint32_t pa) { return g_rdram[chk(pa) ^ 3]; }

/* ---------- RSP state ---------- */

typedef struct { float m[4][4]; } Mat;
#define MV_DEPTH 32
static Mat mv[MV_DEPTH] __attribute__((aligned(16))), proj __attribute__((aligned(16))), mp __attribute__((aligned(16)));   /* 16: the VFPU loads them */
static int mv_top, mp_dirty = 1, lights_dirty = 1, lookat_dirty = 1;
static uint32_t seg[16];
static uint32_t geom;
static float vp_sx, vp_sy, vp_sz, vp_tx, vp_ty, vp_tz;     /* N64 pixels (x, y), raw z units */
static int nlights = 1;
static uint8_t light_col[8][3];
static int8_t light_dir[8][3], lookat_dir[2][3];
static float light_coef[8][3], lookat_coef[2][3];
static int16_t fog_mul, fog_off;
static struct { int on, tile, level; uint32_t sc, tc; } texs;

/* F3DEX2 geometry mode */
#define G_ZBUFFER      0x00000001u
#define G_SHADE        0x00000004u
#define G_CULL_FRONT   0x00000200u
#define G_CULL_BACK    0x00000400u
#define G_FOG          0x00010000u
#define G_LIGHTING     0x00020000u
#define G_TEXTURE_GEN  0x00040000u
#define G_TEXTURE_GEN_LINEAR 0x00080000u

/* ---------- RDP state ---------- */

static uint32_t om_h, om_l, cc_hi, cc_lo;
static uint8_t prim_rgba[4], env_rgba[4], fog_rgba[4], blend_rgba[4], prim_lod;
static uint32_t fill_color, prim_z;
static struct { uint32_t fmt, siz, width, addr; } timg, cimg, bad_t;
static void note_bad(uint32_t pa) { bad_addr = pa; bad_cmd_w0 = cur_w0; bad_cmd_w1 = cur_w1; bad_phase = g_gfx_phase; bad_t = timg; }
static uint32_t zimg;
typedef struct { uint32_t fmt, siz, line, tmem, pal, cms, cmt, masks, maskt, shifts, shiftt, uls, ult, lrs, lrt; } Tile;
static Tile tiles[8];
static uint8_t tmem[4096] __attribute__((aligned(8)));   /* TMEM bytes in N64 order */
static uint32_t tmem_gen;
static void tmem_sync(uint32_t lo, uint32_t hi);
static void tmem_sync_all(void);
static int tl_key(uint32_t lo, uint32_t n, uint32_t* k);
static int scis_x0, scis_y0, scis_x1, scis_y1;  /* N64 pixels */

#define CYC_1 0
#define CYC_2 1
#define CYC_COPY 2
#define CYC_FILL 3
#define CYCLE_TYPE() ((om_h >> 20) & 3)

/* ---------- vertices ---------- */

typedef struct {
    float cx, cy, cz, cw;          /* clip space (first and 16-byte aligned: the VFPU stores them at once) */
    float vx, vy, vz;              /* camera space (the VFPU's store of them writes 1 into s, set after) */
    float s, t;                    /* texels (before the tile's shift and origin) */
    uint8_t c[4];                  /* shade colour after lighting / fog */
    uint8_t rej, clip;             /* outside the frustum (bits per plane); needs clipping */
    uint16_t ge;                   /* index in the backend's vertex arena */
    uint32_t ver;                  /* colour version of that copy (0: none) */
} V;
_Static_assert(sizeof(V) % 16 == 0 && offsetof(V, vx) == 16, "the VFPU's stores into a vertex");
#define NV 64
static V vb[NV] __attribute__((aligned(16)));
static uint8_t vlazy[NV];              /* record + 1 of a vertex not transformed yet (load_vertices); 0: transformed */
static void vtx_late(int i);

static GbVertex* arena;
static int arena_cap, arena_used;
static uint16_t batch[3 * 2048];
static int batch_n;
static uint32_t color_ver = 1;
static int state_dirty = 1, on_screen, drew_screen, frame_open, inited, init_failed;
/* The state commands (combiner, other modes, geometry mode, prim, env, blend colour, prim depth,
 * G_TEXTURE) only set soft_dirty; the first draw after them compares the state with the one it was
 * last drawn with, and a new GE batch (state_dirty) and new vertex colours (color_ver) follow only
 * when it changed. The game sets the same values again and again (each piece of a player's model
 * sets its combiner and turns culling off and on): each of those cut the batch and made every
 * vertex's colour again. */
static int soft_dirty = 1;
static void soft_settle(void);
static uint32_t task_vi;

/* ---------- the N64 picture on the PSP's 16:9 screen ----------
 *
 * The game draws a 384x224 image that the N64's video interface shows across a 4:3 TV (its
 * picture shape comes from the video mode, see aspect_from_vi). Like MK64 Portable:
 *  - wide (default): the 3D view gets a wider field of view (the projection's x is scaled down),
 *    so the PSP shows more of the scene with correct proportions instead of stretching it;
 *    2D (menus, scores, text) keeps its proportions, centred; things that span the whole N64
 *    width (clears, full-screen scissors and viewports) span the whole PSP width.
 *  - 4:3: the picture with correct proportions between black bars.
 *  - stretch: the picture stretched to 480x272.
 * The game still decides what to draw for its own 4:3 view, so objects can appear late at the
 * sides in wide mode. */
enum { ASPECT_WIDE, ASPECT_43, ASPECT_STRETCH };
static int aspect = ASPECT_WIDE;
static float n64_w = 384, n64_h = 224;
static float kx, ky, x_org;       /* proportional N64 x -> PSP x = x_org + x * kx; y -> y * ky */
static float wide = 1;            /* projection x factor (wide mode < 1) */
static uint32_t aspect_mode_seen = 0xFFFFFFFFu;
static float pic_aspect = 0;      /* width / height of the N64 picture on a TV */
static uint32_t cimg_w_seen;      /* image width the mapping was made for */
static float n64_x0, n64_y0;      /* first pixel the TV shows (the VI origin) */

static void aspect_update(void) {
    uint32_t m = g_vi_mode;
    if (m != aspect_mode_seen) {
        aspect_mode_seen = m;
        pic_aspect = 0;
        if (m) {
            /* OSViMode: hStart at +0x1C (start << 16 | end, in 1/640 of the line), field 1 vStart
             * at +0x30 (half-lines). A 4:3 TV picture is 640 dots wide and 240 lines high. */
            uint32_t h = rd32(m + 0x1C), v = rd32(m + 0x30), ys = rd32(m + 0x2C) & 0xFFF;
            float dots = (float)((h & 0x3FF) - ((h >> 16) & 0x3FF)), lines = (float)((v & 0x3FF) - ((v >> 16) & 0x3FF)) * 0.5f;
            float fb_lines = lines * (float)ys / 1024.0f;    /* framebuffer lines shown */
            if (dots > 300 && dots <= 800 && lines > 150 && lines <= 300) pic_aspect = (dots / 640.0f * 4.0f / 3.0f * 240.0f) / lines;
            if (fb_lines >= 160 && fb_lines <= 480) n64_h = (float)(int)(fb_lines + 0.5f);
            LOGI(LOG_GFX, "video mode 0x%08X (origin +0x%X): %.0f dots x %.0f lines showing %.0f image lines, picture %.3f:1 (%s)", (unsigned)m, (unsigned)rd32(m + 0x28), dots, lines,
                 fb_lines, pic_aspect ? pic_aspect : 4.0f / 3.0f, pic_aspect ? "from the mode" : "assumed 4:3");
        }
        if (pic_aspect < 1.2f || pic_aspect > 1.8f) pic_aspect = 4.0f / 3.0f;
    }
    /* The TV shows the first width * xscale pixels of each line (osViSetXScale: 0.792 of 384 = 304). */
    if (cimg.width >= 300 && cimg.width <= 640) {
        cimg_w_seen = cimg.width;
        float xs = g_vi_xscale > 0.3f && g_vi_xscale <= 1.0f ? g_vi_xscale : 1.0f;
        n64_w = (float)(int)((float)cimg.width * xs + 0.5f);
        /* The TV starts at the swapped address + the mode's origin: here one line into the image. */
        uint32_t fb = vi_shown_fb();
        if (g_vi_mode && fb >= cimg.addr && fb < cimg.addr + cimg.width * 2 * 8) {
            uint32_t off = (fb - cimg.addr + rd32(g_vi_mode + 0x28)) / 2;
            if (off < cimg.width * 8) { n64_x0 = (float)(off % cimg.width); n64_y0 = (float)(off / cimg.width); }
        }
    }
    ky = (float)GB_H / n64_h;
    float pw = (float)GB_H * pic_aspect;            /* PSP width of the picture with correct proportions */
    if (pw > GB_W) pw = GB_W;
    if (aspect == ASPECT_STRETCH) { kx = (float)GB_W / n64_w; x_org = 0; wide = 1; }
    else { kx = pw / n64_w; x_org = ((float)GB_W - pw) * 0.5f; wide = aspect == ASPECT_WIDE ? pw / (float)GB_W : 1; }
}
static inline float map_x(float x) { return x_org + (x - n64_x0) * kx; }
/* A frame that draws a 2D picture before its first triangle (menus: a background, then 3D
 * characters over it) keeps its 3D inside the 4:3 picture too, or models would show in the bars. */
static int layout2d, frame_tris;
static float frame_rect_area;
static void set_scissor(void);
static inline float map_y(float y) { return (y - n64_y0) * ky; }
/* Edges of things that may span the whole width: in wide mode the N64 screen edges become the PSP's. */
static inline float map_x0(float x) { return aspect == ASPECT_WIDE && x <= n64_x0 + 0.5f ? 0 : map_x(x); }
static inline float map_x1(float x) { return aspect == ASPECT_WIDE && x >= n64_x0 + n64_w - 0.5f ? (float)GB_W : map_x(x); }

/* ---------- statistics (PERF window) ---------- */

static struct {
    uint32_t tex_srckey, tex_key_vol, tex_key_mixed, tl_deferred, tl_applied, tl_eager, tl_dropped, soft_same, state_kept;
    uint32_t tasks, cmds, vtx, tris, culled, rejected, clipped, offscreen, rects, tex_decoded, tex_hits,
             past_end, off_tris, tex_bytes_peak, tex_frame_peak, tex_frame_new, ring_bytes, ring_waits, tex_ring, arena_full, dl_depth, bad_cmd, frames, batches, menu_frames, arena_peak, color_full,
             off_rects, off_px, off_reads, under, under_missed, under_memo, rb_px, scr_rows, scr_fills, depth_fills, off_idle_rects, vtx_hidden, vtx_wait, vtx_late, stale_tris, wide_rects, pass2_tris, pass2_skipped,
             gi_tris, gi_rects, gi_loads, gi_tex, gi_spills, gi_alias_fills, gi_zfills, gi_fills_noted, scr_waits, gi_dma_drops, gi_ram_reads, gi_ram_rows, tl_sampled, tl_hashed, tl_stale, tmem_wrap_rects, tmem_rows_skipped, gi_ram_again, gi_spill_rows, skipped, skipped2, skipped_alone, gi_scis_clamped, gi_mirror;
    uint32_t scr_other, scr_other_rows;   /* copies of another screen whose last picture holds a different N64 frame */
    uint32_t mo_n, mo_even, mo_fast, mo_slow, mo_lat_max;
    uint64_t us, skip_us, mo_lat;
} st;

/* ---------- matrices ---------- */

#ifdef __psp__
static int vmm_mode;                  /* 0: C; 1-4: the VFPU's vmmul in the operand form checked at boot (vfpu_fast_check) */
static void vfpu_matmul(Mat* r, const Mat* a, const Mat* b, int form);
#endif
static void mat_mul(Mat* r, const Mat* a, const Mat* b) {         /* r = a * b (row vectors) */
#ifdef __psp__
    if (vmm_mode && !(((uintptr_t)r | (uintptr_t)a | (uintptr_t)b) & 15)) { vfpu_matmul(r, a, b, vmm_mode); return; }
#endif
    Mat t;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            t.m[i][j] = a->m[i][0] * b->m[0][j] + a->m[i][1] * b->m[1][j] + a->m[i][2] * b->m[2][j] + a->m[i][3] * b->m[3][j];
    *r = t;
}
static void mat_ident(Mat* m) { memset(m, 0, sizeof(*m)); m->m[0][0] = m->m[1][1] = m->m[2][2] = m->m[3][3] = 1; }
static void mat_read(Mat* m, uint32_t a) {
    for (int k = 0; k < 16; k++) {
        int32_t hi = (int16_t)P16(a + 2 * k);
        uint32_t lo = P16(a + 32 + 2 * k);
        m->m[k >> 2][k & 3] = (float)(int32_t)(((uint32_t)hi << 16) | lo) * (1.0f / 65536.0f);
    }
}

static Mat proj_ge __attribute__((aligned(16)));   /* the projection with the wide-screen x factor */
typedef struct Gi Gi;
static Gi* bound_gi;               /* the image the GE draws into (NULL: the picture) */
static Gi* gi_cur;                 /* the colour image, when the GE draws it */
static int gi_cur_idle(void);
static void gi_state(GbState* s);
static int gi_begin(Gi* g, int rows);
static void update_proj(void) {
    proj_ge = proj;
    if (!bound_gi) for (int i = 0; i < 4; i++) proj_ge.m[i][0] *= wide;   /* images: the N64's own view */
    gb_projection((const float*)proj_ge.m);
}
static void update_mp(void) { mat_mul(&mp, &mv[mv_top], &proj_ge); mp_dirty = 0; }

/* Light directions into model space (the RSP dots them with the untransformed normal). */
static void dir_coef(const int8_t d[3], float out[3]) {
    const Mat* m = &mv[mv_top];
    for (int i = 0; i < 3; i++) out[i] = d[0] * m->m[i][0] + d[1] * m->m[i][1] + d[2] * m->m[i][2];
    float l = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    if (l > 0) { out[0] /= l; out[1] /= l; out[2] /= l; }
}
static void update_lights(void) {
    for (int i = 0; i < nlights && i < 7; i++) dir_coef(light_dir[i], light_coef[i]);
    lights_dirty = 0;
}
static void update_lookat(void) {
    dir_coef(lookat_dir[0], lookat_coef[0]);
    dir_coef(lookat_dir[1], lookat_coef[1]);
    lookat_dirty = 0;
}

/* ---------- colour combiner reduction ---------- */

/* Each value is m * texel + k per channel (texel colour for r, g, b; texel alpha for a). */
typedef struct { float m[4], k[4]; } Aff;
typedef struct { float shade[4], prim[4], env[4]; } CcIn;
static float ta_color = 1.0f;     /* texel alpha used in a colour slot: 1, or 0 while working out a DECAL's vertex colour */
/* TEXEL1 taken as a constant (t1_val) instead of the texture: for combiners that multiply by it,
 * drawn as two passes (the second multiplies the screen by tile + 1, see two_pass). */
static int t1_const;
static float t1_val = 1.0f;

static void cc_input(Aff* o, int code, int slot, int alpha, const CcIn* in, const Aff* comb) {
    /* slot: 0 A, 1 B, 2 C, 3 D. Returns the value for channels 0-2 (colour) or 3 (alpha). */
    memset(o, 0, sizeof(*o));
    float v = 0; int tex = 0, use_comb = 0, ch = alpha ? 3 : -1;
    if (!alpha) {
        switch (code) {
        case 0: use_comb = 1; break;
        case 2: if (t1_const) { v = t1_val; break; } tex = 1; break;
        case 1: tex = 1; break;
        case 3: for (int i = 0; i < 3; i++) o->k[i] = in->prim[i]; return;
        case 4: for (int i = 0; i < 3; i++) o->k[i] = in->shade[i]; return;
        case 5: for (int i = 0; i < 3; i++) o->k[i] = in->env[i]; return;
        case 6: v = slot == 0 || slot == 3 ? 1.0f : 0.0f; break;    /* A, D: ONE; B: KEY_CENTER; C: KEY_SCALE */
        case 7:
            if (slot == 0) v = 0.5f;                                 /* NOISE */
            else if (slot == 2) { for (int i = 0; i < 3; i++) { o->m[i] = comb->m[3]; o->k[i] = comb->k[3]; } return; }
            else v = 0;
            break;
        default:
            if (slot != 2) { v = 0; break; }
            switch (code) {
            case 8: v = ta_color; break;                             /* texel alpha in a colour slot: taken as 1 (but see DECAL) */
            case 9: v = t1_const ? t1_val : ta_color; break;
            case 10: v = in->prim[3]; break;
            case 11: v = in->shade[3]; break;
            case 12: v = in->env[3]; break;
            case 14: v = prim_lod / 255.0f; break;
            default: v = 0; break;
            }
        }
        if (use_comb) { for (int i = 0; i < 3; i++) { o->m[i] = comb->m[i]; o->k[i] = comb->k[i]; } return; }
        for (int i = 0; i < 3; i++) { if (tex) o->m[i] = 1.0f; else o->k[i] = v; }
        return;
    }
    if (slot == 2) {                                                 /* alpha C */
        switch (code) {
        case 0: v = 0; break;                                        /* LOD_FRACTION */
        case 2: if (t1_const) { v = 1.0f; break; } tex = 1; break;
        case 1: tex = 1; break;
        case 3: v = in->prim[3]; break;
        case 4: v = in->shade[3]; break;
        case 5: v = in->env[3]; break;
        case 6: v = prim_lod / 255.0f; break;
        default: v = 0; break;
        }
    } else {
        switch (code) {
        case 0: o->m[ch] = comb->m[3]; o->k[ch] = comb->k[3]; return;
        case 2: if (t1_const) { v = 1.0f; break; } tex = 1; break;
        case 1: tex = 1; break;
        case 3: v = in->prim[3]; break;
        case 4: v = in->shade[3]; break;
        case 5: v = in->env[3]; break;
        case 6: v = 1.0f; break;
        default: v = 0; break;
        }
    }
    if (tex) o->m[ch] = 1.0f; else o->k[ch] = v;
}

static void aff_combine(Aff* r, const Aff* a, const Aff* b, const Aff* c, const Aff* d, int lo, int hi) {
    for (int i = lo; i < hi; i++) {
        float sm = a->m[i] - b->m[i], sk = a->k[i] - b->k[i];
        /* (sm T + sk)(cm T + ck): T^2 is taken as T */
        r->m[i] = sm * c->m[i] + sm * c->k[i] + sk * c->m[i] + d->m[i];
        r->k[i] = sk * c->k[i] + d->k[i];
    }
}

static void cc_eval(Aff* out, const CcIn* in) {
    int cyc = CYCLE_TYPE() == CYC_2 ? 2 : 1;
    Aff comb; memset(&comb, 0, sizeof(comb));
    for (int c = 0; c < cyc; c++) {
        int a, b, cc, d, aa, ab, ac, ad;
        if (c == 0) {
            a = (cc_hi >> 20) & 0xF; cc = (cc_hi >> 15) & 0x1F; b = (cc_lo >> 28) & 0xF; d = (cc_lo >> 15) & 7;
            aa = (cc_hi >> 12) & 7; ac = (cc_hi >> 9) & 7; ab = (cc_lo >> 12) & 7; ad = (cc_lo >> 9) & 7;
        } else {
            a = (cc_hi >> 5) & 0xF; cc = cc_hi & 0x1F; b = (cc_lo >> 24) & 0xF; d = (cc_lo >> 6) & 7;
            aa = (cc_lo >> 21) & 7; ac = (cc_lo >> 18) & 7; ab = (cc_lo >> 3) & 7; ad = cc_lo & 7;
        }
        Aff A, B, C, D, r;
        cc_input(&A, a, 0, 0, in, &comb); cc_input(&B, b, 1, 0, in, &comb);
        cc_input(&C, cc, 2, 0, in, &comb); cc_input(&D, d, 3, 0, in, &comb);
        aff_combine(&r, &A, &B, &C, &D, 0, 3);
        cc_input(&A, aa, 0, 1, in, &comb); cc_input(&B, ab, 1, 1, in, &comb);
        cc_input(&C, ac, 2, 1, in, &comb); cc_input(&D, ad, 3, 1, in, &comb);
        aff_combine(&r, &A, &B, &C, &D, 3, 4);
        comb = r;
    }
    *out = comb;
}

/* How the current combiner is drawn, from three probes with different shade, prim and env. */
static struct {
    uint32_t hi, lo, cyc;
    int tex_rgb, tex_a, tfx, use_k_rgb, use_k_a, blend_env, decal;
    int uses_t1_only;
    int mul_t1;                   /* the result is (everything else) * TEXEL1: a second pass multiplies by it */
    int inv_ta;                   /* black at alpha a * (1 - texel): the characters' shadows (see make_state) */
} red;

static void reduce(void) {
    uint32_t cyc = CYCLE_TYPE();
    if (red.hi == cc_hi && red.lo == cc_lo && red.cyc == cyc) return;
    red.hi = cc_hi; red.lo = cc_lo; red.cyc = cyc;
    static const CcIn probe[3] = {
        { { .2f, .4f, .6f, .3f }, { .7f, .5f, .3f, .8f }, { .1f, .9f, .4f, .6f } },
        { { .9f, .1f, .5f, .7f }, { .7f, .5f, .3f, .8f }, { .1f, .9f, .4f, .6f } },
        { { .2f, .4f, .6f, .3f }, { .3f, .6f, .9f, .2f }, { .8f, .2f, .7f, .4f } },
    };
    const float e = 1e-4f;
    Aff r[3];
    /* Both textures (the grass of the intro: a noise tile times a striped colour tile at another
     * scale, which no single texture can hold): when TEXEL1 = 0 makes the colour 0 everywhere,
     * the result is TEXEL1 times the rest. */
    {
        uint32_t k[8] = { (cc_hi >> 20) & 0xF, (cc_hi >> 15) & 0x1F, (cc_lo >> 28) & 0xF, (cc_lo >> 15) & 7,
                          (cc_hi >> 5) & 0xF, cc_hi & 0x1F, (cc_lo >> 24) & 0xF, (cc_lo >> 6) & 7 };
        int n = cyc == CYC_2 ? 8 : 4, u0 = 0, u1 = 0;
        for (int i = 0; i < n; i++) {
            int cslot = (i & 3) == 1;
            if (k[i] == 1 || (cslot && k[i] == 8)) u0 = 1;
            if (k[i] == 2 || (cslot && k[i] == 9)) u1 = 1;
        }
        /* TEXEL1 is then 1 for everything worked out here; whether the rest is a multiple of it
         * depends on prim and env too (mul_t1_now, when the state is sent). */
        red.mul_t1 = u0 && u1 && cyc < CYC_COPY;
        t1_const = red.mul_t1; t1_val = 1.0f;
    }
    for (int p = 0; p < 3; p++) cc_eval(&r[p], &probe[p]);
    int tex_rgb = 0, k0 = 1, m1 = 1, top_uni = 1, tex_a = 0;
    for (int p = 0; p < 3; p++) {
        for (int i = 0; i < 3; i++) {
            if (fabsf(r[p].m[i]) > e) tex_rgb = 1;
            if (fabsf(r[p].k[i]) > e) k0 = 0;
            if (fabsf(r[p].m[i] - 1) > e) m1 = 0;
        }
        if (fabsf(r[p].m[3]) > e) tex_a = 1;
    }
    for (int i = 0; i < 3; i++)       /* probes 0 and 1 differ only in shade */
        if (fabsf((r[0].m[i] + r[0].k[i]) - (r[1].m[i] + r[1].k[i])) > e) top_uni = 0;
    red.tex_rgb = tex_rgb; red.tex_a = tex_a; red.blend_env = 0;
    if (!tex_rgb) { red.tfx = GB_TFX_MODULATE; red.use_k_rgb = 1; }            /* white texture colour (if alpha is textured) */
    else if (k0) { red.tfx = GB_TFX_MODULATE; red.use_k_rgb = 0; }
    else if (m1) { red.tfx = GB_TFX_ADD; red.use_k_rgb = 1; }
    else if (top_uni) { red.tfx = GB_TFX_BLEND; red.use_k_rgb = 1; red.blend_env = 1; }
    else { red.tfx = GB_TFX_MODULATE; red.use_k_rgb = 0; }
    red.use_k_a = !tex_a;
    /* Black, with alpha a * (1 - texel): the shadows (a silhouette, dark on white, in an 8-bit
     * image). The GE cannot invert a texel's alpha; over the screen it is the screen times
     * (1 - a) + a * texel, which its BLEND texture function gives from the vertex colour 1 - a. */
    red.inv_ta = 0;
    if (!tex_rgb && tex_a) {
        int inv = 1, some = 0;
        for (int p = 0; p < 3; p++) {
            for (int i = 0; i < 3; i++) if (fabsf(r[p].k[i]) > e) inv = 0;
            if (fabsf(r[p].m[3] + r[p].k[3]) > e) inv = 0;
            if (r[p].k[3] > e) some = 1;
        }
        red.inv_ta = inv && some;
    }
    /* (TEXEL0 - X) * TEXEL0_ALPHA + X with X = prim, shade or env: the GE's DECAL with vertex colour X */
    {
        uint32_t a0 = (cc_hi >> 20) & 0xF, c0 = (cc_hi >> 15) & 0x1F, b0 = (cc_lo >> 28) & 0xF, d0 = (cc_lo >> 15) & 7;
        uint32_t a1 = (cc_hi >> 5) & 0xF, c1 = cc_hi & 0x1F, b1 = (cc_lo >> 24) & 0xF, d1 = (cc_lo >> 6) & 7;
        int pass2 = cyc != CYC_2 || (d1 == 0 && (c1 >= 16 || a1 == b1));
        red.decal = pass2 && a0 == 1 && c0 == 8 && b0 == d0 && b0 >= 3 && b0 <= 5;
        if (red.decal) { red.tfx = GB_TFX_DECAL; red.use_k_rgb = 1; red.blend_env = 0; red.tex_rgb = 1; }
    }
    /* TEXEL1 alone (no TEXEL0): sample tile + 1 */
    uint32_t c0 = (cc_hi >> 20) & 0xF, c1 = (cc_hi >> 15) & 0x1F, c2 = (cc_lo >> 28) & 0xF, c3 = (cc_lo >> 15) & 7;
    int t0 = c0 == 1 || c1 == 1 || c1 == 8 || c2 == 1 || c3 == 1, t1 = c0 == 2 || c1 == 2 || c1 == 9 || c2 == 2 || c3 == 2;
    red.uses_t1_only = t1 && !t0;
    LOG_N(60, LV_INFO, LOG_GFX, "combiner %06X:%08X (%s): texel %s%s, drawn as %s%s",
          (unsigned)cc_hi, (unsigned)cc_lo, cyc == CYC_2 ? "2-cycle" : "1-cycle",
          tex_rgb ? "colour" : "", tex_a ? (tex_rgb ? "+alpha" : "alpha") : (tex_rgb ? "" : "unused"),
          red.inv_ta ? "the screen times 1 - alpha (a shadow)" :
          red.tfx == GB_TFX_ADD ? "ADD" : red.tfx == GB_TFX_BLEND ? "BLEND" : red.tfx == GB_TFX_DECAL ? "DECAL" : "MODULATE",
          tex_rgb && !k0 && !m1 && !top_uni && !red.decal ? " (approximate)" : "");
}

/* Through int: the value is 0.5 .. 255.5 there, and a conversion to an unsigned type is about 20
 * instructions on the PSP (two paths for values past 2^31) against 2 for a signed one. */
static inline uint8_t f2b(float f) { return f <= 0 ? 0 : f >= 1 ? 255 : (uint8_t)(int)(f * 255.0f + 0.5f); }

/* The GE vertex colour (before conversion to bytes) of a shade colour under the current combiner. */
static void cc_vertex(const float sh[4], float out[4]) {
    CcIn in;
    for (int i = 0; i < 4; i++) { in.shade[i] = sh[i]; in.prim[i] = prim_rgba[i] * (1.0f / 255); in.env[i] = env_rgba[i] * (1.0f / 255); }
    Aff r;
    ta_color = red.decal ? 0.0f : 1.0f;
    cc_eval(&r, &in);
    ta_color = 1.0f;
    if (red.inv_ta) {                 /* 1 - a in the colour (see make_state) */
        out[0] = out[1] = out[2] = 1.0f - r.k[3]; out[3] = 1.0f;
        return;
    }
    for (int i = 0; i < 3; i++) out[i] = red.use_k_rgb ? r.k[i] : r.m[i];
    out[3] = red.use_k_a ? r.k[3] : r.m[3];
}

/* Nearly every combiner gives each channel as base + slope * the same shade channel: worked out
 * once per combiner state (color_ver) and checked with two probes; otherwise the full formula per
 * vertex (hundreds of operations: it was most of the PSP's vertex cost). */
static uint32_t gc_ver;
static int gc_lin, gc_inv;            /* gc_inv: a shadow's colour, 1 - alpha (see cc_vertex) */
/* The last result of the linear form (valid until gc_update): a quarter of the vertices repeat the
 * shade before them, and a combiner whose slopes are all 0 (the players' shadows: a quarter of a
 * doubles match's vertices) gives one colour whatever the shade. */
static int gc_flat, gm_ok;
static uint32_t gm_in, gm_out;
static float gc_base[4], gc_slope[4];
/* The same few states come back every frame (about 140 updates a frame on the Bowser Stage): the
 * results are kept by combiner, cycle type, prim, env and prim LOD. */
typedef struct { uint32_t k[5]; float base[4], slope[4]; int lin, inv; } GcEnt;
static GcEnt gc_cache[64];
static void gc_compute(void);
static void gc_update(void) {
    uint32_t k[5] = { cc_hi | CYCLE_TYPE() << 24 | 1u << 31, cc_lo,
                      (uint32_t)prim_rgba[0] << 24 | (uint32_t)prim_rgba[1] << 16 | (uint32_t)prim_rgba[2] << 8 | prim_rgba[3],
                      (uint32_t)env_rgba[0] << 24 | (uint32_t)env_rgba[1] << 16 | (uint32_t)env_rgba[2] << 8 | env_rgba[3], prim_lod };
    GcEnt* e = &gc_cache[((k[0] ^ k[1] * 3u ^ k[2] * 5u ^ k[3] * 7u ^ k[4]) * 2654435761u) >> 26];
    if (memcmp(e->k, k, sizeof(k)) != 0) {
        gc_compute();
        memcpy(e->k, k, sizeof(k)); memcpy(e->base, gc_base, sizeof(gc_base)); memcpy(e->slope, gc_slope, sizeof(gc_slope)); e->lin = gc_lin; e->inv = gc_inv;
    } else {
        memcpy(gc_base, e->base, sizeof(gc_base)); memcpy(gc_slope, e->slope, sizeof(gc_slope)); gc_lin = e->lin; gc_inv = e->inv;
    }
    gc_ver = color_ver;
    gc_flat = gc_lin && gc_slope[0] == 0 && gc_slope[1] == 0 && gc_slope[2] == 0 && gc_slope[3] == 0;
    gm_ok = 0;
}
static void gc_compute(void) {
    static const float zero[4] = { 0, 0, 0, 0 }, p1[4] = { .25f, .6f, .9f, .4f }, p2[4] = { .8f, .1f, .5f, .95f };
    /* a shadow: worked out as the plain combiner (its alpha, -a here, is linear in the shade's),
     * then 1 - a in ge_color */
    gc_inv = red.inv_ta; red.inv_ta = 0;
    cc_vertex(zero, gc_base);
    for (int i = 0; i < 4; i++) {
        float u[4] = { 0, 0, 0, 0 }, o[4];
        u[i] = 1;
        cc_vertex(u, o);
        gc_slope[i] = o[i] - gc_base[i];
    }
    gc_lin = 1;
    for (int k = 0; k < 2 && gc_lin; k++) {
        const float* p = k ? p2 : p1;
        float o[4];
        cc_vertex(p, o);
        for (int i = 0; i < 4; i++)
            if (fabsf(gc_base[i] + gc_slope[i] * p[i] - o[i]) > 1e-4f) gc_lin = 0;
    }
    red.inv_ta = gc_inv;
}
static uint32_t ge_color(const uint8_t sh[4]) {
    PHASE(GPH_COLOR);
    if (soft_dirty) soft_settle();
    if (gc_ver != color_ver) gc_update();
    uint32_t in = (uint32_t)sh[0] | (uint32_t)sh[1] << 8 | (uint32_t)sh[2] << 16 | (uint32_t)sh[3] << 24;
    if (gm_ok && (gc_flat || in == gm_in)) { PHASE_END(); return gm_out; }
    float o[4];
    if (gc_lin) {
        for (int i = 0; i < 4; i++) o[i] = gc_base[i] + gc_slope[i] * (sh[i] * (1.0f / 255));
        if (gc_inv) { o[0] = o[1] = o[2] = 1.0f + o[3]; o[3] = 1.0f; }
    } else {
        float f[4] = { sh[0] * (1.0f / 255), sh[1] * (1.0f / 255), sh[2] * (1.0f / 255), sh[3] * (1.0f / 255) };
        cc_vertex(f, o);
        st.color_full++;
    }
    PHASE_END();
    uint32_t out = f2b(o[0]) | (uint32_t)f2b(o[1]) << 8 | (uint32_t)f2b(o[2]) << 16 | (uint32_t)f2b(o[3]) << 24;
    if (gc_lin) { gm_ok = 1; gm_in = in; gm_out = out; }
    return out;
}
static uint32_t blend_env_color(void) {
    CcIn in; memset(&in, 0, sizeof(in));
    for (int i = 0; i < 4; i++) { in.prim[i] = prim_rgba[i] * (1.0f / 255); in.env[i] = env_rgba[i] * (1.0f / 255); }
    Aff r; cc_eval(&r, &in);
    return f2b(r.m[0] + r.k[0]) | (uint32_t)f2b(r.m[1] + r.k[1]) << 8 | (uint32_t)f2b(r.m[2] + r.k[2]) << 16 | 0xFF000000u;
}

/* ---------- textures ---------- */

typedef struct TexEnt {
    uint32_t key[4];
    void* px;
    int w, h, psm;
    uint32_t bytes, used;
    struct TexEnt* next;
} TexEnt;
#define TEX_HASH 1024
static TexEnt* tex_tab[TEX_HASH];
static uint32_t tex_total, tex_evictions;
static uint32_t tex_frame_bytes, tex_frame_no;   /* textures used by the frame being drawn */

/* The decoded textures live in their own 2 MiB block (on the PSP the 1 MiB C heap was full after
 * 480 KB of textures, so every later texture went missing; and strip-loaded images were decoded
 * at their 1024x256 tile size, see get_texture). Every texture is a power of two of bytes
 * (power-of-two sides, 4 bytes a texel), so a buddy allocator fits them without waste. */
#ifndef POOL_ORDER
#define POOL_ORDER 21                       /* 2 MiB (smaller only in a test build: the full-cache fallback) */
#endif
#define MIN_ORDER 8                               /* 256 bytes: an 8x8 texture */
static uint8_t* pool;
static int32_t pool_head[POOL_ORDER + 1];         /* first free block of each size (offset), -1: none */
static uint8_t pool_free_ord[1u << (POOL_ORDER - MIN_ORDER)];   /* size order + 1 of a free block starting here */
#define POOL_LINK(off) ((int32_t*)(pool + (off)))   /* a free block holds [0] next, [1] previous */

static void pool_push(int32_t off, int k) {
    POOL_LINK(off)[0] = pool_head[k]; POOL_LINK(off)[1] = -1;
    if (pool_head[k] >= 0) POOL_LINK(pool_head[k])[1] = off;
    pool_head[k] = off;
    pool_free_ord[off >> MIN_ORDER] = (uint8_t)(k + 1);
}
static void pool_unlink(int32_t off, int k) {
    int32_t n = POOL_LINK(off)[0], pr = POOL_LINK(off)[1];
    if (pr >= 0) POOL_LINK(pr)[0] = n; else pool_head[k] = n;
    if (n >= 0) POOL_LINK(n)[1] = pr;
    pool_free_ord[off >> MIN_ORDER] = 0;
}
static int pool_order(uint32_t bytes) { int k = MIN_ORDER; while ((1u << k) < bytes) k++; return k; }
static int pool_init(void) {
    pool = plat_alloc_big(1u << POOL_ORDER, "texture cache");
    if (!pool) return -1;
    for (int k = 0; k <= POOL_ORDER; k++) pool_head[k] = -1;
    pool_push(0, POOL_ORDER);
    return 0;
}
static void* pool_alloc(uint32_t bytes) {
    int k = pool_order(bytes), j = k;
    if (k > POOL_ORDER) return NULL;
    while (j <= POOL_ORDER && pool_head[j] < 0) j++;
    if (j > POOL_ORDER) return NULL;
    int32_t off = pool_head[j];
    pool_unlink(off, j);
    while (j > k) { j--; pool_push(off + (1 << j), j); }
    return pool + off;
}
static void pool_release(void* p, uint32_t bytes) {
    int k = pool_order(bytes);
    int32_t off = (int32_t)((uint8_t*)p - pool);
    while (k < POOL_ORDER) {
        int32_t b = off ^ (1 << k);
        if (pool_free_ord[b >> MIN_ORDER] != k + 1) break;
        pool_unlink(b, k);
        off &= ~(1 << k);
        k++;
    }
    pool_push(off, k);
}

/* Per TMEM word: filled from the screen or from an image the CPU drew. Textures made from those
 * change every frame (copies of the picture, glows drawn at a new size each time): they are decoded
 * into a per-frame area instead of the cache, where they pushed out the frame's real textures. */
static uint8_t tmem_vol[512];
static uint32_t pal_gen = 1;          /* bumped by every write that reaches the palette half of TMEM */
/* The generation of each 16-colour palette (128 bytes of the upper half): pal_gen when a write last
 * reached it. A CI4 texture's palette hash stays valid while its own 128 bytes are untouched. */
static uint32_t pal_gens[16] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static void tmem_mark(uint32_t lo, uint32_t hi, int vol) {
    if (hi > 0x800 || hi - lo >= 4096) {
        pal_gen++;
        if (hi - lo >= 2048 || lo >= 0x1000 || hi > 0x1000) for (int r = 0; r < 16; r++) pal_gens[r] = pal_gen;
        else for (uint32_t r = ((lo < 0x800 ? 0x800 : lo) - 0x800) >> 7; r <= ((hi - 1 - 0x800) >> 7); r++) pal_gens[r] = pal_gen;
    }
    if (hi - lo >= 4096) { memset(tmem_vol, vol, sizeof(tmem_vol)); return; }
    uint32_t a = (lo >> 3) & 511, n = ((hi + 7) >> 3) - (lo >> 3);
    if (a + n <= 512) memset(tmem_vol + a, vol, n);
    else { memset(tmem_vol + a, vol, 512 - a); memset(tmem_vol, vol, a + n - 512); }
}
static int tmem_is_vol(uint32_t lo, uint32_t n) {
    if (n >= 4096) n = 4096;
    uint32_t a = (lo >> 3) & 511, m = ((lo + n + 7) >> 3) - (lo >> 3);
    if (a + m <= 512) return memchr(tmem_vol + a, 1, m) != NULL;
    return memchr(tmem_vol + a, 1, 512 - a) != NULL || memchr(tmem_vol, 1, a + m - 512) != NULL;
}

static inline uint32_t tm8(uint32_t a) { return tmem[a & 0xFFF]; }
static inline uint32_t tm16(uint32_t a) { return (uint32_t)tmem[a & 0xFFF] << 8 | tmem[(a + 1) & 0xFFF]; }
static inline uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }
static inline uint32_t c5551(uint32_t c) {
    uint32_t r = (c >> 11) & 31, g = (c >> 6) & 31, b = (c >> 1) & 31;
    return rgba(r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2, (c & 1) ? 255 : 0);
}
static inline uint32_t tlut_entry(uint32_t i) {
    uint32_t c = tm16(0x800 + i * 8);
    return ((om_h >> 14) & 3) == 3 ? rgba(c >> 8, c >> 8, c >> 8, c & 0xFF) : c5551(c);
}

/* One texel of a tile at (x, y) (x, y inside the tile, already wrapped). */
static uint32_t texel(const Tile* t, uint32_t x, uint32_t y) {
    uint32_t stride = t->line * 8 * (t->siz == 3 ? 2 : 1);
    uint32_t base = t->tmem * 8 + y * stride, sw = (y & 1) ? 4 : 0, v;
    switch (t->siz) {
    case 0: v = tm8((base + x / 2) ^ sw); v = (x & 1) ? v & 0xF : v >> 4; break;
    case 1: v = tm8((base + x) ^ sw); break;
    case 2: v = tm16((base + 2 * x) ^ sw); break;
    default: {
        uint32_t a = (base + 4 * x) ^ sw;
        return rgba(tm8(a), tm8(a + 1), tm8(a + 2), tm8(a + 3));
    }
    }
    switch (t->fmt) {
    case 0:                                         /* RGBA */
        if (t->siz == 2) return c5551(v);
        return rgba(v, v, v, v);
    case 2:                                         /* CI */
        return t->siz == 0 ? tlut_entry(t->pal * 16 + v) : tlut_entry(v & 0xFF);
    case 3:                                         /* IA */
        if (t->siz == 0) { uint32_t i = (v >> 1) * 0x24 + ((v >> 1) >> 1); return rgba(i, i, i, (v & 1) ? 255 : 0); }
        if (t->siz == 1) { uint32_t i = (v >> 4) * 17, a = (v & 15) * 17; return rgba(i, i, i, a); }
        return rgba(v >> 8, v >> 8, v >> 8, v & 0xFF);
    case 4:                                         /* I */
        if (t->siz == 0) v *= 17;
        else if (t->siz == 2) v >>= 8;
        return rgba(v, v, v, v);
    default:                                        /* YUV: not used by the game */
        return rgba(v & 0xFF, v & 0xFF, v & 0xFF, 255);
    }
}

/* Set while a rectangle samples rows its tile reaches only through TMEM's end (rect): those rows
 * wrap to TMEM's start, as the RDP reads them. */
static int tex_wrap;

static int npow2(int v) { int p = 8; while (p < v && p < 512) p <<= 1; return p; }

typedef struct { const void* px; int w, h, psm, wrap_s, wrap_t; float su, sv, ou, ov; int dec_w, dec_h, tbw, scr; float sx, sy; } TexUse;

/* Rows of another screen copied onto the screen (the replay wipe, the VS screen: whole 384-pixel
 * lines, every frame). The GE textures them straight from the picture that shows them, and TMEM
 * gets the texels only if something else needs them (sl_fill): no CPU work per pixel. */
static struct {
    int on, ti, lw, lh, stride;
    uint32_t lo, hi, w0, w1;
    float x, y;                         /* the N64 screen pixel of the first texel */
    const void* px;                     /* the picture (gb_shown; gb_picture_psm's format) */
    int nowait;                         /* px is the picture being drawn, the GE not waited for: the CPU
                                         * waits before reading it */
    Tile tile;
    __typeof__(timg) img;
} sl;
static int sl_replay;
static void sl_fill(void);
/* Images the GE draws (see "images drawn by the GE"): TMEM loads from them, textured straight from VRAM. */
static int gt_texture(const Tile* t, int w, int h, int clamp_s, int clamp_t, int for_rect, TexUse* u);
static void sl_written(uint32_t lo, uint32_t hi) {   /* TMEM [lo, hi) is about to be loaded */
    if (!sl.on) return;
    int over = (lo < sl.hi && hi > sl.lo) || (hi > 4096 && hi - 4096 > sl.lo);
    if (!over) return;
    /* its first texels replaced: the game is done with it (it loads a texture before drawing with
     * it), as for the images the GE draws (gt_written); only a load into its tail keeps it */
    if (lo <= sl.lo && hi > sl.lo) { sl.on = 0; return; }
    sl_fill();
}

/* The GE format a tile's texels are kept in: 16 bits wherever no precision is lost (RGBA16, colour
 * indices into an RGBA16 palette, 4-bit intensities), else 8888. Half the memory and the GE's
 * texture reads for most of the game's textures. */
static int tex_psm(const Tile* t, int white_rgb) {
    uint32_t tlut = (om_h >> 14) & 3;
    switch (t->fmt) {
    case 0: return t->siz == 2 ? GB_PSM_5551 : GB_PSM_8888;
    case 2: return tlut == 3 ? GB_PSM_8888 : GB_PSM_5551;
    case 3: return t->siz <= 1 ? GB_PSM_4444 : GB_PSM_8888;
    case 4: return t->siz == 0 ? GB_PSM_4444 : GB_PSM_8888;
    default: (void)white_rgb; return GB_PSM_8888;
    }
}

static uint32_t tex_hash(const Tile* t, int rows) {
    PHASE(GPH_HASH);
    uint32_t stride = t->line * 8 * (t->siz == 3 ? 2 : 1), n = stride * (uint32_t)rows;
    if (n > 4096 || n == 0) n = 4096;
    uint32_t a = (t->tmem * 8) & 0xFFF, h = 2166136261u;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w; memcpy(&w, &tmem[(a + i) & 0xFFC], 4);
        h = (h ^ w) * 16777619u;
    }
    if (t->fmt == 2) {                               /* the palette */
        uint32_t from = t->siz == 0 ? 0x800 + t->pal * 128 : 0x800, len = t->siz == 0 ? 128 : 2048;
        for (uint32_t i = 0; i < len; i += 8) h = (h ^ (tmem[(from + i) & 0xFFF] << 8 | tmem[(from + i + 1) & 0xFFF])) * 16777619u;
        h ^= (om_h >> 14) & 3;
    }
    PHASE_END();
    return h;
}

/* A CI tile's palette and the palette mode (TMEM made current first). */
static uint32_t pal_hash(const Tile* t) {
    static struct { uint32_t gen, h; } memo[17][4];
    uint32_t k = t->siz == 0 ? t->pal : 16, m = (om_h >> 14) & 3, gen = k < 16 ? pal_gens[k] : pal_gen;
    if (memo[k][m].gen == gen) return memo[k][m].h;
    uint32_t from = t->siz == 0 ? 0x800 + t->pal * 128 : 0x800, len = t->siz == 0 ? 128 : 2048, h = 2166136261u;
    tmem_sync(from, from + len);
    const uint8_t* q = tmem + from;                  /* from + len <= 0x1000: no wrap */
    for (uint32_t i = 0; i < len; i += 8) h = (h ^ (q[i] << 8 | q[i + 1])) * 16777619u;
    h = (h ^ m) * 16777619u;
    memo[k][m].gen = gen; memo[k][m].h = h;
    return h;
}

/* Frees the least recently used texture that the current frame does not use (the GE has finished
 * the earlier frames: each ends with sceGuSync). 0: nothing can go. */
static int tex_evict_one(void) {
    uint32_t now = gb_frame();
    TexEnt** best = NULL; uint32_t best_used = 0xFFFFFFFFu;
    for (int i = 0; i < TEX_HASH; i++)
        for (TexEnt** p = &tex_tab[i]; *p; p = &(*p)->next)
            if ((*p)->used < now && (*p)->used < best_used) { best = p; best_used = (*p)->used; }
    if (!best) return 0;
    TexEnt* e = *best; *best = e->next;
    tex_total -= e->bytes;
    pool_release(e->px, e->bytes);
    free(e);
    tex_evictions++;
    return 1;
}

/* The last texture found for each tile, valid while TMEM, the tile and the cache are unchanged:
 * saves hashing up to 4 KB of TMEM at every state change. */
static struct { uint32_t gen, evictions, tlut, white; Tile tile; TexEnt* e; } tex_memo[8];

/* The per-frame area: reused from the start each frame (the GE finished the last one), or after
 * waiting for the GE when a frame fills it. */
#define RING_BYTES (512u << 10)
#define RING_ENTS 256
static uint8_t* ring;
static uint32_t ring_off, ring_frame, ring_n, tex_epoch;
static TexEnt ring_ent[RING_ENTS];
#define VSEEN 1024
static uint32_t vol_seen[VSEEN];       /* keys of pictures decoded into the per-frame area */
static void flush_batch(void);
static void* ring_alloc(uint32_t bytes) {
    if (!ring && !(ring = plat_alloc_big(RING_BYTES, "textures of one frame"))) return NULL;
    bytes = (bytes + 63) & ~63u;
    if (bytes > RING_BYTES) return NULL;
    if (ring_off + bytes > RING_BYTES || ring_n == RING_ENTS) {
        flush_batch();                                /* the triangles waiting may use a texture here */
        gb_wait_gpu();
        ring_off = 0; ring_n = 0; tex_epoch++;
        st.ring_waits++;
    }
    void* p = ring + ring_off;
    ring_off += bytes;
    st.ring_bytes += bytes;
    return p;
}

/* The tile's texels into px (pw x ph, format psm): dw x dh decoded (mirrors included), the rest
 * repeats or clamps as the GE would sample it. */
static void tex_decode(const Tile* t, void* px, int psm, int pw, int ph, int w, int h, int dw, int dh,
                       int clamp_s, int clamp_t, int mir_s, int mir_t, int white_rgb) {
    for (int y = 0; y < ph; y++) {
        int yy = !clamp_t ? y % dh : y < dh ? y : dh - 1;
        int sy = mir_t && yy >= h ? 2 * h - 1 - yy : yy;
        for (int x = 0; x < pw; x++) {
            int xx = !clamp_s ? x % dw : x < dw ? x : dw - 1;
            int sx = mir_s && xx >= w ? 2 * w - 1 - xx : xx;
            uint32_t c = texel(t, (uint32_t)sx, (uint32_t)sy);
            if (white_rgb) c |= 0x00FFFFFFu;
            if (psm == GB_PSM_8888) ((uint32_t*)px)[y * pw + x] = c;
            else if (psm == GB_PSM_5551)
                ((uint16_t*)px)[y * pw + x] = (uint16_t)((c >> 3 & 31) | (c >> 11 & 31) << 5 | (c >> 19 & 31) << 10 | (c >> 31) << 15);
            else
                ((uint16_t*)px)[y * pw + x] = (uint16_t)((c >> 4 & 15) | (c >> 12 & 15) << 4 | (c >> 20 & 15) << 8 | (c >> 28) << 12);
        }
    }
}

static int get_texture(int ti, int white_rgb, int for_rect, TexUse* u) {
    PHASE(GPH_TEX);
    /* a new frame: the per-frame area starts over (before any memo can hand out last frame's) */
    if (ring_frame != gb_frame()) { ring_frame = gb_frame(); ring_off = 0; ring_n = 0; tex_epoch++; }
    const Tile* t = &tiles[ti & 7];
    int tw = (int)((t->lrs - t->uls) >> 2) + 1, th = (int)((t->lrt - t->ult) >> 2) + 1;
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    int clamp_s = (t->cms & 2) || !t->masks, clamp_t = (t->cmt & 2) || !t->maskt;
    int mir_s = (t->cms & 1) && t->masks, mir_t = (t->cmt & 1) && t->maskt;
    /* Images loaded in strips often keep a huge tile size (1024x256): only what TMEM holds can be
     * sampled, a line of t->line words and as many lines as fit after the tile's start. */
    if (t->line) {
        int line_tx = t->siz == 3 ? (int)t->line * 4 : (int)((t->line * 16) >> t->siz);
        int rows = (int)((4096 - (t->tmem * 8 & 0xFFF)) / (t->line * 8 * (t->siz == 3 ? 2 : 1)));
        if (tex_wrap) rows = (int)(4096 / (t->line * 8)) + 2;     /* the rows sampled fit TMEM; the one before may be loaded over */
        if (rows < 1) rows = 1;
        if (clamp_s && tw > line_tx) tw = line_tx;
        if (clamp_t && th > rows) th = rows;
    }
    int w = clamp_s ? tw : 1 << t->masks, h = clamp_t ? th : 1 << t->maskt;
    if (t->masks && w > (1 << t->masks)) w = 1 << t->masks;
    if (t->maskt && h > (1 << t->maskt)) h = 1 << t->maskt;
    int dw = w << mir_s, dh = h << mir_t;
    if (dw > 512) dw = 512;
    if (dh > 512) dh = 512;
    int pw = npow2(dw), ph = npow2(dh);
    if (sl.on) {
        uint32_t lo = t->tmem * 8, n = t->line * 8 * (uint32_t)h;
        if (lo < sl.hi && lo + n > sl.lo) {
            if (for_rect && !white_rgb && t->fmt == 0 && t->siz == 2 && lo == sl.lo && t->line == sl.tile.line &&
                clamp_s && clamp_t && !mir_s && !mir_t && w <= sl.lw && h <= sl.lh + 4) {
                /* a tile a few rows taller than the strip loaded (the last strip of a screen copy):
                 * those rows are the picture's next lines, as good as TMEM's leftovers */
                u->px = sl.px; u->w = u->h = 512; u->tbw = sl.stride; u->psm = gb_picture_psm(); u->dec_w = u->dec_h = 512;
                u->wrap_s = u->wrap_t = 0; u->scr = 1; u->sx = sl.x; u->sy = sl.y;
                u->su = u->sv = 1.0f / 512; u->ou = u->ov = 0;
                PHASE_END();
                return 1;
            }
            LOG_N(12, LV_INFO, LOG_GFX, "screen lines into TMEM for a texture (rect %d white %d fmt %u/%u lo %u/%u line %u/%u clamp %d %d mirror %d %d size %dx%d of %dx%d, wait %d)",
                  for_rect, white_rgb, (unsigned)t->fmt, (unsigned)t->siz, (unsigned)lo, (unsigned)sl.lo, (unsigned)t->line, (unsigned)sl.tile.line,
                  clamp_s, clamp_t, mir_s, mir_t, w, h, sl.lw, sl.lh, sl.nowait);
            sl_fill();
        }
    }
    if (gt_texture(t, w, h, clamp_s, clamp_t, for_rect, u)) { PHASE_END(); return 1; }
    uint32_t tlut = (om_h >> 14) & 3;
    TexEnt* e = NULL;
    if (tex_memo[ti & 7].gen == tmem_gen && tex_memo[ti & 7].evictions == tex_evictions + tex_epoch && tex_memo[ti & 7].tlut == tlut &&
        tex_memo[ti & 7].white == (uint32_t)white_rgb && !memcmp(&tex_memo[ti & 7].tile, t, sizeof(*t)))
        e = tex_memo[ti & 7].e;
    if (e) { st.tex_hits++; goto found; }
    uint32_t vstride = t->line * 8 * (t->siz == 3 ? 2 : 1);
    int vol = tmem_is_vol(t->tmem * 8, vstride * (uint32_t)h);
    uint32_t key[4] = { 0, t->fmt | t->siz << 3 | white_rgb << 5 | mir_s << 6 | mir_t << 7 | t->pal << 8 | ((om_h >> 14) & 3) << 12,
                        (uint32_t)dw | (uint32_t)dh << 16, t->line | t->tmem << 9 | t->siz << 18 };
    {   /* by what was loaded there (deferred TMEM loads), else by the TMEM bytes */
        uint32_t n = vstride * (uint32_t)h, k0;
        if (n > 4096 || n == 0) n = 4096;
        if (!vol && tl_key((t->tmem * 8) & 0xFFF, n, &k0)) {
            key[0] = t->fmt == 2 ? (k0 ^ pal_hash(t)) * 16777619u : k0;
            key[1] |= 0x80000000u;
            st.tex_srckey++;
        } else {
            uint32_t lo = (t->tmem * 8) & 0xFFF;
            tmem_sync(lo, lo + n);
            if (t->fmt == 2) tmem_sync(0x800, 0x1000);
            key[0] = tex_hash(t, h);
            if (vol) st.tex_key_vol++; else st.tex_key_mixed++;
        }
    }
    uint32_t slot = (key[0] ^ key[1] * 31 ^ key[2] * 131) & (TEX_HASH - 1);
    for (e = tex_tab[slot]; e; e = e->next)
        if (!memcmp(e->key, key, sizeof(key))) break;
    if (!e && vol) {
        /* the same picture a second time (an image the CPU redraws the same every frame): cached */
        uint32_t vh = key[0] ^ key[1] * 31 ^ key[2] * 131 ^ key[3] * 7, k = vh & (VSEEN - 1);
        if (vol_seen[k] == vh) vol = 0;
        else vol_seen[k] = vh;
    }
    if (!e && vol) {
        int psm = tex_psm(t, white_rgb);
        uint32_t bytes = (uint32_t)(pw * ph * (psm == GB_PSM_8888 ? 4 : 2));
        void* px = ring_alloc(bytes);
        if (!px) { LOG_N(5, LV_ERROR, LOG_GFX, "no room for a %dx%d texture of one frame", pw, ph); PHASE_END(); return 0; }
        e = &ring_ent[ring_n++];
        memset(e, 0, sizeof(*e));
        e->px = px; e->w = pw; e->h = ph; e->psm = psm; e->bytes = bytes; e->used = gb_frame();
        g_gfx_phase = GPH_DECODE;
        tex_decode(t, px, psm, pw, ph, w, h, dw, dh, clamp_s, clamp_t, mir_s, mir_t, white_rgb);
        gb_texture_ready(px, (int)bytes);
        st.tex_ring++;
        g_gfx_phase = GPH_TEX;
        goto memo;
    }
    if (e) st.tex_hits++;
    else {
        int psm = tex_psm(t, white_rgb);
        uint32_t bytes = (uint32_t)(pw * ph * (psm == GB_PSM_8888 ? 4 : 2));
        void* px = NULL;
        if (!pool && pool_init() != 0) { PHASE_END(); return 0; }
        while (!(px = pool_alloc(bytes)) && tex_evict_one()) {}
        while (!(e = calloc(1, sizeof(*e))) && tex_evict_one()) {}
        if (!e || !px) {
            if (px) pool_release(px, bytes);
            free(e);
            /* No free block that big: the cache's small textures that this frame draws are spread over
             * all of it (PSP test of 82702ad: a 512x128 picture of a 2P screen, 503 KB of the 2 MB in
             * use, not drawn). This frame's area instead: decoded again each frame it is drawn. */
            px = ring_alloc(bytes);
            if (!px) {
                LOG_N(5, LV_ERROR, LOG_GFX, "no room for a %dx%d texture (cache %u KB in use by this frame)", pw, ph, (unsigned)(tex_total >> 10));
                PHASE_END();
                return 0;
            }
            LOG_N(5, LV_INFO, LOG_GFX, "no free block for a %dx%d texture in the cache (%u KB in use, spread): drawn from this frame's area",
                  pw, ph, (unsigned)(tex_total >> 10));
            e = &ring_ent[ring_n++];
            memset(e, 0, sizeof(*e));
            e->px = px; e->w = pw; e->h = ph; e->psm = psm; e->bytes = bytes; e->used = gb_frame();
            g_gfx_phase = GPH_DECODE;
            tmem_sync_all();
            tex_decode(t, px, psm, pw, ph, w, h, dw, dh, clamp_s, clamp_t, mir_s, mir_t, white_rgb);
            gb_texture_ready(px, (int)bytes);
            st.tex_ring++;
            g_gfx_phase = GPH_TEX;
            goto memo;
        }
        g_gfx_phase = GPH_DECODE;
        tmem_sync_all();
        tex_decode(t, px, psm, pw, ph, w, h, dw, dh, clamp_s, clamp_t, mir_s, mir_t, white_rgb);
        gb_texture_ready(px, (int)bytes);
        memcpy(e->key, key, sizeof(key));
        e->px = px; e->w = pw; e->h = ph; e->psm = psm; e->bytes = bytes;
        e->next = tex_tab[slot]; tex_tab[slot] = e;
        tex_total += bytes;
        e->used = gb_frame() - 1;           /* not counted in this frame yet */
        st.tex_frame_new += bytes;
        if (tex_total > st.tex_bytes_peak) st.tex_bytes_peak = tex_total;
        st.tex_decoded++;
        g_gfx_phase = GPH_TEX;
    }
memo:
    tex_memo[ti & 7].gen = tmem_gen; tex_memo[ti & 7].evictions = tex_evictions + tex_epoch; tex_memo[ti & 7].tlut = tlut;
    tex_memo[ti & 7].white = (uint32_t)white_rgb; tex_memo[ti & 7].tile = *t; tex_memo[ti & 7].e = e;
found:
    if (e->used != gb_frame()) {                 /* its first use in this frame */
        if (tex_frame_no != gb_frame()) { tex_frame_no = gb_frame(); tex_frame_bytes = 0; }
        tex_frame_bytes += e->bytes;
        if (tex_frame_bytes > st.tex_frame_peak) st.tex_frame_peak = tex_frame_bytes;
    }
    e->used = gb_frame();
    u->px = e->px; u->w = e->w; u->h = e->h; u->psm = e->psm; u->dec_w = dw; u->dec_h = dh; u->tbw = 0; u->scr = 0;
    u->wrap_s = !clamp_s; u->wrap_t = !clamp_t;
    /* texel coordinate = (s scaled by the tile's shift) - tile origin; then normalised */
    float fs = t->shifts == 0 ? 1.0f : t->shifts <= 10 ? 1.0f / (float)(1 << t->shifts) : (float)(1 << (16 - t->shifts));
    float ft = t->shiftt == 0 ? 1.0f : t->shiftt <= 10 ? 1.0f / (float)(1 << t->shiftt) : (float)(1 << (16 - t->shiftt));
    int lin = ((om_h >> 12) & 3) == 2 && CYCLE_TYPE() != CYC_COPY;
    float half = lin && !for_rect ? 0.5f : 0.0f;
    u->su = fs / (float)u->w; u->sv = ft / (float)u->h;
    u->ou = (-(float)t->uls * 0.25f + half) / (float)u->w;
    u->ov = (-(float)t->ult * 0.25f + half) / (float)u->h;
    PHASE_END();
    return 1;
}

/* ---------- draw state ---------- */

/* With the current prim and env (any shade), TEXEL1 = 0 gives black: the colour is TEXEL1 times the rest. */
static int mul_t1_now(void) {
    static const float sh[2][4] = { { .2f, .4f, .6f, .3f }, { .9f, .1f, .5f, .7f } };
    int zero = 1;
    t1_val = 0.0f;
    for (int p = 0; p < 2 && zero; p++) {
        CcIn in; Aff r;
        for (int i = 0; i < 4; i++) { in.shade[i] = sh[p][i]; in.prim[i] = prim_rgba[i] * (1.0f / 255); in.env[i] = env_rgba[i] * (1.0f / 255); }
        cc_eval(&r, &in);
        for (int i = 0; i < 3; i++) if (fabsf(r.m[i]) > 1e-4f || fabsf(r.k[i]) > 1e-4f) zero = 0;
    }
    t1_val = 1.0f;
    LOG_N(20, LV_INFO, LOG_GFX, "combiner %06X:%08X with prim %02X%02X%02X env %02X%02X%02X uses both textures: %s",
          (unsigned)cc_hi, (unsigned)cc_lo, prim_rgba[0], prim_rgba[1], prim_rgba[2], env_rgba[0], env_rgba[1], env_rgba[2],
          zero ? "drawn as two passes, the second multiplying by tile + 1" : "only the first is drawn");
    return zero;
}

/* The second pass of a combiner that multiplies by TEXEL1: the same triangles again with tile + 1,
 * the screen multiplied by it where they were drawn (depth: nearer or equal, not written). */
static GbState pass1_s, pass2_s;
static int pass2_on;

static void flush_batch(void) {
    if (batch_n) {
        PHASE(GPH_GE);
        gb_draw(batch, batch_n); st.batches++;
        if (pass2_on) { gb_state(&pass2_s); gb_draw(batch, batch_n); gb_state(&pass1_s); st.pass2_tris += (uint32_t)batch_n / 3; }
        batch_n = 0;
        PHASE_END();
    }
}

static TexUse cur_tex;
static int cur_tex_on, rect_tile, rect_depth;
static int for_rect_tile(void) { return rect_tile; }

static void blender(int* blend, int* alpha_test, int* alpha_ref) {
    int cyc = CYCLE_TYPE(), p, a, m, b;
    uint32_t l = om_l;
    if (cyc == CYC_2) { p = (l >> 28) & 3; a = (l >> 24) & 3; m = (l >> 20) & 3; b = (l >> 16) & 3; }
    else { p = (l >> 30) & 3; a = (l >> 26) & 3; m = (l >> 22) & 3; b = (l >> 18) & 3; }
    *blend = (l & 0x4000) && p == 0 && m == 1 && b == 0 && a == 0;
    *alpha_test = 0; *alpha_ref = 0;
    /* Coverage taken from alpha alone (ALPHA_CVG_SEL without CVG_X_ALPHA or FORCE_BL): the RDP
     * blends only where the coverage does not overflow, the edges of a partly covered pixel; over
     * a drawn screen the surface is written as it is, opaque (the intro's trophy and its table,
     * Ring Shot's rings: solid in recordings of the console). Alpha below 1/8 is no coverage:
     * nothing is written. */
    if (!(l & 0x4000) && (l & 0x2000) && !(l & 0x1000) && p == 0 && a == 0 && m == 1 && b <= 1) {
        *blend = 0; *alpha_test = 1; *alpha_ref = 0x1F;
        return;
    }
    /* Coverage times alpha (CVG_X_ALPHA without ALPHA_CVG_SEL or FORCE_BL: the pause menu's
     * selected icon, its colour written on coverage overflow): the same, the texels under 1/8
     * alpha are no coverage and leave the screen as it was (they were a white square). */
    if (!(l & 0x4000) && !(l & 0x2000) && (l & 0x1000) && p == 0 && a == 0 && m == 1 && b <= 1) {
        *blend = 0; *alpha_test = 1; *alpha_ref = 0x1F;
        return;
    }
    if ((l & 3) == 1) { *alpha_test = 1; *alpha_ref = blend_rgba[3] ? blend_rgba[3] - 1 : 0; }
    else if (!*blend && (l & 0x1000) && (l & 0x2000)) { *alpha_test = 1; *alpha_ref = 0x3F; }   /* texture edge */
    else if (*blend) { *alpha_test = 1; *alpha_ref = 0; }
    (void)p;
}

static int prim_depth_value(void) {
    float z = (float)(prim_z & 0x7FFF) / 32.0f;
    float ndc = vp_sz != 0 ? (z - vp_tz) / vp_sz : 0;
    float d = (1.0f - ndc) * 32767.5f;
    return d < 0 ? 0 : d > 65535 ? 65535 : (int)d;
}

/* GE state for triangles (rect = 0) or rectangles. */
static void make_state(GbState* s, int rect) {
    if (soft_dirty) soft_settle();
    memset(s, 0, sizeof(*s));
    rect_depth = 0;
    int cyc = CYCLE_TYPE();
    int blend, at, ar;
    blender(&blend, &at, &ar);
    s->blend = cyc < CYC_COPY && blend;
    s->alpha_test = at; s->alpha_ref = ar;
    if (cyc == CYC_FILL) { s->alpha_test = 0; s->blend = 0; cur_tex_on = 0; return; }
    if (cyc == CYC_COPY) {
        int ti = for_rect_tile();
        cur_tex_on = get_texture(ti, 0, 1, &cur_tex);
        s->tfx = GB_TFX_REPLACE; s->tex_alpha = 1;
        s->alpha_test = (om_l & 3) != 0; s->alpha_ref = 0;
    } else {
        reduce();
        int need_tex = (red.tex_rgb || red.tex_a) && (rect || texs.on);
        int ti = (rect ? for_rect_tile() : texs.tile) + red.uses_t1_only;
        cur_tex_on = need_tex && get_texture(ti, !red.tex_rgb && !red.inv_ta, rect, &cur_tex);
        s->tfx = red.tfx; s->tex_alpha = red.tex_a;
        if (red.blend_env) s->env = blend_env_color();
        if (red.inv_ta && cur_tex_on) {
            /* screen * ((1 - a) * (1 - texel) + texel): the vertex colour is 1 - a, the texture's
             * colour the silhouette (the 8-bit image's value), the screen multiplied by the result */
            s->tfx = GB_TFX_BLEND; s->tex_alpha = 0; s->env = 0xFFFFFFFFu;
            s->blend = GB_BLEND_MUL; s->alpha_test = 0;
        }
    }
    if (cur_tex_on) {
        s->tex = cur_tex.px; s->tw = cur_tex.w; s->th = cur_tex.h; s->psm = cur_tex.psm; s->tbw = cur_tex.tbw; s->pic = cur_tex.scr;
        s->wrap_s = cur_tex.wrap_s; s->wrap_t = cur_tex.wrap_t;
        s->linear = ((om_h >> 12) & 3) == 2 && cyc != CYC_COPY;
        s->su = cur_tex.su; s->sv = cur_tex.sv; s->ou = cur_tex.ou; s->ov = cur_tex.ov;
    }
    int zcmp = (om_l & 0x10) != 0, zupd = (om_l & 0x20) != 0, zprim = (om_l & 4) != 0;
    if (rect) {
        s->depth_test = zcmp && zprim; s->depth_write = zupd && zprim;
    } else {
        s->depth_test = zcmp && (geom & G_ZBUFFER); s->depth_write = zupd && (geom & G_ZBUFFER);
    }
    if (rect && zprim && (s->depth_test || s->depth_write)) rect_depth = prim_depth_value();
    if (((om_l >> 10) & 3) == 3) s->depth_bias = 8;
    if (bound_gi) gi_state(s);
}

static struct { uint32_t cc_hi, cc_lo, geom, om_l, om_h, prim, env, lod; uint32_t blend, prim_z, tx0, tx1, tx2; } soft_last;
static void soft_settle(void) {
    soft_dirty = 0;
    __typeof__(soft_last) k;
    memset(&k, 0, sizeof(k));
    k.cc_hi = cc_hi; k.cc_lo = cc_lo; k.geom = geom; k.om_l = om_l; k.om_h = om_h;
    memcpy(&k.prim, prim_rgba, 4); memcpy(&k.env, env_rgba, 4); k.lod = prim_lod;
    memcpy(&k.blend, blend_rgba, 4); k.prim_z = prim_z;
    k.tx0 = (uint32_t)texs.on | (uint32_t)texs.tile << 8 | (uint32_t)texs.level << 16; k.tx1 = texs.sc; k.tx2 = texs.tc;
    if (!memcmp(&k, &soft_last, sizeof(k))) { st.soft_same++; return; }
    /* the vertex colours depend on the combiner, the other modes, the geometry mode, prim and env */
    if (memcmp(&k, &soft_last, offsetof(__typeof__(soft_last), blend))) color_ver++;
    state_dirty = 1;
    soft_last = k;
}
/* The state the waiting triangles (batch) are drawn with: worked out before they are drawn now, and
 * when it is the same (half the changes in a match: the same texture loaded again, a tile set to
 * what it was), they stay one draw. Whatever sends the GE anything else or waits for it draws them
 * first (flush_batch), so while batch_n > 0 the GE still has this state. */
static GbState tri_sent;
static void prepare_tris_state(void);
static inline void prepare_tris(void) {         /* the common case (nothing changed) without a call */
    if (soft_dirty) soft_settle();
    if (state_dirty) prepare_tris_state();
}
static void prepare_tris_state(void) {
    PHASE(GPH_STATE);
    GbState s; make_state(&s, 0);
    state_dirty = 0;
    int p2 = 0;
    GbState s2;
    if (red.mul_t1 && cur_tex_on && CYCLE_TYPE() < CYC_COPY) {
        TexUse u;
        /* Opaque surfaces only: under blending or an alpha cut-out the screen would be multiplied
         * where the first pass left it alone. */
        if (!s.blend && !s.alpha_test && mul_t1_now() && get_texture(texs.tile + 1, 0, 0, &u)) {
            s2 = s;
            s2.tex = u.px; s2.tw = u.w; s2.th = u.h; s2.psm = u.psm; s2.tbw = u.tbw; s2.pic = u.scr;
            s2.wrap_s = u.wrap_s; s2.wrap_t = u.wrap_t;
            s2.su = u.su; s2.sv = u.sv; s2.ou = u.ou; s2.ov = u.ov;
            s2.tfx = GB_TFX_REPLACE; s2.tex_alpha = 0;
            s2.blend = GB_BLEND_MUL; s2.alpha_test = 0; s2.depth_write = 0;
            p2 = 1;
        } else st.pass2_skipped++;
    }
    if (batch_n && p2 == pass2_on && !memcmp(&s, &tri_sent, sizeof(s)) && (!p2 || !memcmp(&s2, &pass2_s, sizeof(s2)))) {
        st.state_kept++;
        PHASE_END();
        return;
    }
    flush_batch();
    g_gfx_phase = GPH_GE;
    gb_state(&s);
    tri_sent = s;
    pass2_on = p2;
    if (p2) { pass1_s = s; pass2_s = s2; }
    PHASE_END();
}

/* ---------- triangles ---------- */

#define WMIN 0.01f
#define GUARD 4.0f

static void vtx_codes(V* v) {
    uint8_t c = 0;
    if (v->cx < -v->cw) c |= 1;
    if (v->cx > v->cw) c |= 2;
    if (v->cy < -v->cw) c |= 4;
    if (v->cy > v->cw) c |= 8;
    if (v->cz < -v->cw) c |= 16;
    if (v->cz > v->cw) c |= 32;
    if (v->cw < WMIN) c |= 64;
    v->rej = c;
    v->clip = (c & (16 | 32 | 64)) || fabsf(v->cx) > GUARD * v->cw || fabsf(v->cy) > GUARD * v->cw;
}

static int emit(const GbVertex* g) {
    if (arena_used >= arena_cap) { st.arena_full++; return -1; }
    arena[arena_used] = *g;
    return arena_used++;
}

static int ge_index(V* v) {
    if (v->ver != color_ver) {
        GbVertex g = { v->s, v->t, ge_color(v->c), v->vx, v->vy, v->vz };
        int i = emit(&g);
        if (i < 0) return -1;
        v->ge = (uint16_t)i; v->ver = color_ver;
    }
    return v->ge;
}

static void push3(int a, int b, int c) {
    if (a < 0 || b < 0 || c < 0) return;
    if (batch_n + 3 > (int)(sizeof(batch) / sizeof(batch[0]))) flush_batch();
    batch[batch_n++] = (uint16_t)a; batch[batch_n++] = (uint16_t)b; batch[batch_n++] = (uint16_t)c;
}

/* Clipping in homogeneous space against near (and w > 0), far and a guard band. */
typedef struct { float v[14]; } CV;   /* vx vy vz cx cy cz cw s t r g b a (0..1) */
static float plane_dist(const CV* p, int k) {
    float x = p->v[3], y = p->v[4], z = p->v[5], w = p->v[6];
    switch (k) {
    case 0: return w - WMIN;
    case 1: return z + w;
    case 2: return w - z;
    case 3: return x + GUARD * w;
    case 4: return GUARD * w - x;
    case 5: return y + GUARD * w;
    default: return GUARD * w - y;
    }
}
static void clip_tri(V* a, V* b, V* c) {
    CV buf[2][16]; int n = 3, cur = 0;
    V* src[3] = { a, b, c };
    for (int i = 0; i < 3; i++) {
        CV* p = &buf[0][i]; V* s = src[i];
        uint32_t col = ge_color(s->c);
        float f[13] = { s->vx, s->vy, s->vz, s->cx, s->cy, s->cz, s->cw, s->s, s->t,
                        (col & 0xFF) / 255.0f, ((col >> 8) & 0xFF) / 255.0f, ((col >> 16) & 0xFF) / 255.0f, (col >> 24) / 255.0f };
        memcpy(p->v, f, sizeof(f));
    }
    for (int k = 0; k < 7 && n >= 3; k++) {
        CV* in = buf[cur]; CV* out = buf[cur ^ 1]; int m = 0;
        for (int i = 0; i < n; i++) {
            CV* p = &in[i]; CV* q = &in[(i + 1) % n];
            float dp = plane_dist(p, k), dq = plane_dist(q, k);
            if (dp >= 0 && m < 15) out[m++] = *p;
            if ((dp >= 0) != (dq >= 0) && m < 15) {
                float t = dp / (dp - dq);
                for (int j = 0; j < 13; j++) out[m].v[j] = p->v[j] + (q->v[j] - p->v[j]) * t;
                m++;
            }
        }
        n = m; cur ^= 1;
    }
    if (n < 3) return;
    st.clipped++;
    int idx[16];
    for (int i = 0; i < n; i++) {
        const float* f = buf[cur][i].v;
        GbVertex g = { f[7], f[8], (uint32_t)f2b(f[9]) | (uint32_t)f2b(f[10]) << 8 | (uint32_t)f2b(f[11]) << 16 | (uint32_t)f2b(f[12]) << 24,
                       f[0], f[1], f[2] };
        idx[i] = emit(&g);
    }
    for (int i = 1; i + 1 < n; i++) push3(idx[0], idx[i], idx[i + 1]);
}

#ifdef MT_HOST
static int trace_on;
#endif
static void off_tri(void);
static void tri_body(int i0, int i1, int i2);
static inline void tri(int i0, int i1, int i2) {     /* its checks count as triangles too */
    uint8_t ph = g_gfx_phase;
    g_gfx_phase = GPH_TRI;
    tri_body(i0, i1, i2);
    g_gfx_phase = ph;
}
static void tri_body(int i0, int i1, int i2) {
    if ((unsigned)i0 >= NV || (unsigned)i1 >= NV || (unsigned)i2 >= NV) { st.bad_cmd++; return; }
    V *a = &vb[i0], *b = &vb[i1], *c = &vb[i2];
    if (!on_screen) {
        if (!gi_cur || !gi_begin(gi_cur, scis_y1)) { off_tri(); st.off_tris++; return; }
        st.gi_tris++;
    }
    if ((a->rej | b->rej | c->rej) & 0x80) { st.stale_tris++; return; }
    if (a->rej & b->rej & c->rej) { st.rejected++; return; }
    if (vlazy[i0] | vlazy[i1] | vlazy[i2]) {         /* not dropped by the bits known: transformed now */
        if (vlazy[i0]) vtx_late(i0);
        if (vlazy[i1]) vtx_late(i1);
        if (vlazy[i2]) vtx_late(i2);
        if (a->rej & b->rej & c->rej) { st.rejected++; return; }
    }
    PHASE(GPH_TRI);
    if ((geom & (G_CULL_FRONT | G_CULL_BACK)) && !((a->rej | b->rej | c->rej) & 64)) {
        /* the projected area times aw * bw * cw (all w > 0 here): its sign without six divisions */
        float area = a->cx * (b->cy * c->cw - b->cw * c->cy) - a->cy * (b->cx * c->cw - b->cw * c->cx) + a->cw * (b->cx * c->cy - b->cy * c->cx);
        if (((geom & G_CULL_BACK) && area <= 0) || ((geom & G_CULL_FRONT) && area >= 0)) { st.culled++; PHASE_END(); return; }
    }
    prepare_tris();
    st.tris++;
    frame_tris++;
    if (a->clip | b->clip | c->clip) clip_tri(a, b, c);
    else push3(ge_index(a), ge_index(b), ge_index(c));
    PHASE_END();
}

/* ---------- vertices ---------- */

#ifdef __psp__
/* The VFPU: both transforms of a vertex (model-view, model-view-projection) in two vtfm4.q, the
 * matrices kept in its registers for the whole G_VTX (as the MK64 port does). Checked against the
 * C code the first time, in both orientations of the matrix registers: the C code stays if
 * neither gives the same numbers. */
static int vfpu_mode = -1;                    /* -1 not checked, 0 C code, 1 transposed (e), 2 plain (m) */
static int vfpu_fast;                         /* vfpu_mode when vtx_fast gives the same bits faster (vfpu_fast_check), else 0 */
#define VFPU_FAST vfpu_fast
static float vf_in[4] __attribute__((aligned(16))) = { 0, 0, 0, 1 };
static float vf_eye[4] __attribute__((aligned(16))), vf_clip[4] __attribute__((aligned(16)));
static void vfpu_load(const Mat* m_view, const Mat* m_proj) {
    union { float f; uint32_t u; } wmin = { WMIN };
    __asm__ volatile(
        "lv.q c700,  0(%0)\n" "lv.q c710, 16(%0)\n" "lv.q c720, 32(%0)\n" "lv.q c730, 48(%0)\n"
        "lv.q c400,  0(%1)\n" "lv.q c410, 16(%1)\n" "lv.q c420, 32(%1)\n" "lv.q c430, 48(%1)\n"
        /* for vtx_fast: the position's w, the ones, WMIN beside x y z, the guard band's factor */
        "vone.s s203\n" "vone.q c310\n" "mtv %2, s013\n" "vfim.s s331, 4.0\n"
        :: "r"(m_proj), "r"(m_view), "r"(wmin.u) : "memory");
}
/* A vertex's position wholly in the VFPU's registers (vfpu_fast; checked and timed at boot against
 * the path through memory, vfpu_xform_*, and used only when every bit is the same and it is faster):
 * the RAM's integers in, both positions stored straight into the vertex, and the clip bits from
 * the VFPU's compares: (x y z WMIN) > w, (-x -y -z) > w, and (x y -x -y) > 4w for the guard band
 * (GUARD). On the PSP the compare's bits are read after a vsync: read at once they are the
 * previous compare's (the MK64 port's lesson). */
#define VTX_FAST_ASM(VIEW, PROJ) \
    __asm__ volatile( \
        "mtv     %3, s200\n" "mtv %4, s201\n" "mtv %5, s202\n" \
        "vi2f.t  c200, c200, 0\n" \
        "vtfm4.q c000, " PROJ ", c200\n" \
        "vtfm4.q c100, " VIEW ", c200\n" \
        "sv.q    c000, 0(%6)\n" \
        "sv.q    c100, 16(%6)\n" \
        "vscl.q  c020, c310, s003\n" \
        "vmov.t  c010, c000\n" \
        "vcmp.q  GT, c010, c020\n" \
        "vneg.t  c030, c000\n" \
        "vsync\n" \
        "mfvc    %0, $131\n" \
        "vcmp.t  GT, c030, c020\n" \
        "vmov.p  c110, c000\n" \
        "vneg.p  c112, c000\n" \
        "vscl.q  c120, c020, s331\n" \
        "vsync\n" \
        "mfvc    %1, $131\n" \
        "vcmp.q  GT, c110, c120\n" \
        "vsync\n" \
        "mfvc    %2, $131\n" \
        : "=&r"(c1), "=&r"(c2), "=&r"(c3) : "r"(ix), "r"(iy), "r"(iz), "r"(v) : "memory")
static const uint8_t vcc_hi[16] = { 0, 2, 8, 10, 32, 34, 40, 42, 64, 66, 72, 74, 96, 98, 104, 106 };   /* x>w 2, y>w 8, z>w 32, WMIN>w 64 */
static const uint8_t vcc_lo[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };                                    /* -x>w 1, -y>w 4, -z>w 16 */
static inline __attribute__((always_inline)) void vtx_fast(V* v, int ix, int iy, int iz, int mode, uint8_t* k, uint8_t* clip) {
    uint32_t c1, c2, c3;
    if (mode == 1) VTX_FAST_ASM("e400", "e700"); else VTX_FAST_ASM("m400", "m700");
    uint8_t b = vcc_hi[c1 & 15] | vcc_lo[c2 & 7];
    *k = b;
    *clip = (b & (16 | 32 | 64)) || (c3 & 15);
}
static void vfpu_matmul(Mat* r, const Mat* a, const Mat* b, int form) {
#define VMM(OP) __asm__ volatile( \
        "lv.q c100, 0(%1)\n" "lv.q c110, 16(%1)\n" "lv.q c120, 32(%1)\n" "lv.q c130, 48(%1)\n" \
        "lv.q c200, 0(%2)\n" "lv.q c210, 16(%2)\n" "lv.q c220, 32(%2)\n" "lv.q c230, 48(%2)\n" \
        OP "\n" \
        "sv.q c000, 0(%0)\n" "sv.q c010, 16(%0)\n" "sv.q c020, 32(%0)\n" "sv.q c030, 48(%0)\n" \
        :: "r"(r), "r"(a), "r"(b) : "memory")
    switch (form) {
    case 1: VMM("vmmul.q m000, m100, m200"); break;
    case 2: VMM("vmmul.q m000, e100, m200"); break;
    case 3: VMM("vmmul.q m000, m100, e200"); break;
    default: VMM("vmmul.q m000, e100, e200"); break;
    }
#undef VMM
}
static inline void vfpu_xform_e(void) {
    __asm__ volatile(
        "lv.q c200, 0(%2)\n"
        "vtfm4.q c000, e700, c200\n" "vtfm4.q c100, e400, c200\n"
        "sv.q c000, 0(%0)\n" "sv.q c100, 0(%1)\n"
        :: "r"(vf_clip), "r"(vf_eye), "r"(vf_in) : "memory");
}
static inline void vfpu_xform_m(void) {
    __asm__ volatile(
        "lv.q c200, 0(%2)\n"
        "vtfm4.q c000, m700, c200\n" "vtfm4.q c100, m400, c200\n"
        "sv.q c000, 0(%0)\n" "sv.q c100, 0(%1)\n"
        :: "r"(vf_clip), "r"(vf_eye), "r"(vf_in) : "memory");
}
static void vfpu_check(void) {
    static Mat a __attribute__((aligned(16))), b __attribute__((aligned(16)));
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) { a.m[i][j] = (float)(i * 4 + j + 1) * 0.5f - 3.0f; b.m[i][j] = (float)((i * 7 + j * 3) % 11) - 4.5f; }
    static const float pts[3][3] = { { 1, 2, 3 }, { -40, 17, 250 }, { 1000, -3, -77 } };
    int ok[3] = { 0, 1, 1 };
    for (int mode = 1; mode <= 2; mode++) {
        vfpu_load(&a, &b);
        for (int p = 0; p < 3; p++) {
            float x = pts[p][0], y = pts[p][1], z = pts[p][2];
            vf_in[0] = x; vf_in[1] = y; vf_in[2] = z; vf_in[3] = 1.0f;
            if (mode == 1) vfpu_xform_e(); else vfpu_xform_m();
            for (int j = 0; j < 4; j++) {
                float e = x * a.m[0][j] + y * a.m[1][j] + z * a.m[2][j] + a.m[3][j];
                float c = x * b.m[0][j] + y * b.m[1][j] + z * b.m[2][j] + b.m[3][j];
                if (fabsf(vf_eye[j] - e) > 1e-3f * (1.0f + fabsf(e)) || fabsf(vf_clip[j] - c) > 1e-3f * (1.0f + fabsf(c))) ok[mode] = 0;
            }
        }
    }
    vfpu_mode = ok[1] ? 1 : ok[2] ? 2 : 0;
    if (vfpu_mode) LOGI(LOG_GFX, "vertices transformed on the VFPU (%s matrix registers; checked against the C code)", vfpu_mode == 1 ? "transposed" : "plain");
    else LOGW(LOG_GFX, "the VFPU's vertex transform differs from the C code: the C code is used");
}
#else
#define VFPU_FAST 0
#endif

/* What a load's transform reads besides the matrices is passed by value (load_vertices keeps it in
 * locals, as before 2026-12-14): the colours' byte stores may alias any global, and the VFPU's asm
 * clobbers memory, so anything read through a pointer is read again for every vertex. d8321ce kept
 * it in a struct passed by its address: its vertex phase took 12-19% longer on the PSP a vertex
 * transformed (log 8b779098), more than the vertices it left untransformed saved in doubles. */

/* One vertex from its four RAM words: the same operations whether done at its load or later
 * (vtx_late). The VFPU holds M and P (vfpu_load) when vfpu_mode is set. */
static inline __attribute__((always_inline)) void vtx_one(V* v, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3,
        const Mat* M, const Mat* P, int lit, int tgen, int tlin, int fog, int nl, float tsc, float ttc, float fmul, float foff,
        const float lk[][3], const float lc[][3], const float amb[3], const float la[][3], int fast) {
    float cx = 0, cy = 0, cz = 0, cw = 0;
    uint8_t k = 0, clipf;
#ifdef __psp__
    if (fast) vtx_fast(v, (int16_t)(w0 >> 16), (int16_t)w0, (int16_t)(w1 >> 16), fast, &k, &clipf);
    else
#endif
    {
    (void)fast;
    float x = (float)(int16_t)(w0 >> 16), y = (float)(int16_t)w0, z = (float)(int16_t)(w1 >> 16);
#ifdef __psp__
    if (vfpu_mode) {
        vf_in[0] = x; vf_in[1] = y; vf_in[2] = z; vf_in[3] = 1.0f;
        if (vfpu_mode == 1) vfpu_xform_e(); else vfpu_xform_m();
        v->vx = vf_eye[0]; v->vy = vf_eye[1]; v->vz = vf_eye[2];
        cx = vf_clip[0]; cy = vf_clip[1]; cz = vf_clip[2]; cw = vf_clip[3];
    } else
#endif
    {
        v->vx = x * M->m[0][0] + y * M->m[1][0] + z * M->m[2][0] + M->m[3][0];
        v->vy = x * M->m[0][1] + y * M->m[1][1] + z * M->m[2][1] + M->m[3][1];
        v->vz = x * M->m[0][2] + y * M->m[1][2] + z * M->m[2][2] + M->m[3][2];
        cx = x * P->m[0][0] + y * P->m[1][0] + z * P->m[2][0] + P->m[3][0];
        cy = x * P->m[0][1] + y * P->m[1][1] + z * P->m[2][1] + P->m[3][1];
        cz = x * P->m[0][2] + y * P->m[1][2] + z * P->m[2][2] + P->m[3][2];
        cw = x * P->m[0][3] + y * P->m[1][3] + z * P->m[2][3] + P->m[3][3];
    }
    v->cx = cx; v->cy = cy; v->cz = cz; v->cw = cw;
    /* vtx_codes, from the registers */
    if (cx < -cw) k |= 1;
    if (cx > cw) k |= 2;
    if (cy < -cw) k |= 4;
    if (cy > cw) k |= 8;
    if (cz < -cw) k |= 16;
    if (cz > cw) k |= 32;
    if (cw < WMIN) k |= 64;
    clipf = (k & (16 | 32 | 64)) || fabsf(cx) > GUARD * cw || fabsf(cy) > GUARD * cw;
    }
    uint8_t r = w3 >> 24, g = (w3 >> 16) & 0xFF, b = (w3 >> 8) & 0xFF, al = w3 & 0xFF;
    float s = (float)(int16_t)(w2 >> 16), t = (float)(int16_t)w2;
    uint8_t c0, c1, c2, c3 = al;
    if (lit) {
        float nx = (int8_t)r, ny = (int8_t)g, nz = (int8_t)b;
        float cr = amb[0], cg = amb[1], cb = amb[2];
        for (int l = 0; l < nl; l++) {
            float d = (nx * lk[l][0] + ny * lk[l][1] + nz * lk[l][2]) * (1.0f / 127.0f);
            if (d > 0) { cr += d * lc[l][0]; cg += d * lc[l][1]; cb += d * lc[l][2]; }
        }
        /* never below 0 (the ambient and the lights are bytes, d > 0): through int, as in f2b */
        c0 = cr > 255 ? 255 : (uint8_t)(int)cr; c1 = cg > 255 ? 255 : (uint8_t)(int)cg; c2 = cb > 255 ? 255 : (uint8_t)(int)cb;
        if (tgen) {
            float dx = (nx * la[0][0] + ny * la[0][1] + nz * la[0][2]) * (1.0f / 127.0f);
            float dy = (nx * la[1][0] + ny * la[1][1] + nz * la[1][2]) * (1.0f / 127.0f);
            if (tlin) { dx = acosf(-dx) * (0.5f / 3.14159265f); dy = acosf(-dy) * (0.5f / 3.14159265f); }
            else { dx = (dx + 1.0f) * 0.25f; dy = (dy + 1.0f) * 0.25f; }
            s = dx * 65536.0f; t = dy * 65536.0f;    /* the RSP: S10.5 coordinate = d * scale */
        }
    } else {
        c0 = r; c1 = g; c2 = b;
    }
    v->s = s * tsc; v->t = t * ttc;
    if (fog) {
#ifdef __psp__
        if (fast) { cz = v->cz; cw = v->cw; }       /* stored by the VFPU */
#endif
        float w = cw > 0.001f ? cw : 0.001f;
        float f = cz / w * fmul + foff;
        c3 = f < 0 ? 0 : f > 255 ? 255 : (uint8_t)(int)f;
    }
    v->c[0] = c0; v->c[1] = c1; v->c[2] = c2; v->c[3] = c3;
    v->rej = k;
    v->clip = clipf;
    v->ver = 0;
}

#ifdef __psp__
/* At the first vertices (once, ~50 ms): the PSP's own costs, which the Mac cannot give (psp-sim
 * prices no vertex), and the choice between ways of doing the same work. vtx_fast is used only if
 * every bit of every vertex is the same as the path through memory's (positions and clip bits, on
 * points chosen to fall exactly on the planes, on w = WMIN, on the guard band, and on a match-like
 * view) and it is faster; vmmul only if it gives the C product (to 1e-5 of its terms) and is faster. */
static __attribute__((noinline)) void vb_run(V* out, int mask, const uint32_t (*raw)[4], int n, const Mat* M, const Mat* P, int fast, int lit) {
    static const float lk[7][3] = { { 0.6f, 0.5f, 0.62f }, { -0.3f, 0.9f, 0.3f } }, lc[7][3] = { { 200, 180, 160 }, { 60, 60, 80 } };
    static const float amb[3] = { 40, 40, 50 }, la[2][3] = { { 0 } };
    if (vfpu_mode) vfpu_load(M, P);
    for (int i = 0; i < n; i++)
        vtx_one(&out[i & mask], raw[i][0], raw[i][1], raw[i][2], raw[i][3], M, P, lit, 0, 0, 0, lit ? 2 : 0, 1.0f, 1.0f, 0, 0, lk, lc, amb, la, fast);
}
static uint32_t vb_seed = 0x9E3779B9u;
static int vb_rand(int lo, int hi) { vb_seed ^= vb_seed << 13; vb_seed ^= vb_seed >> 17; vb_seed ^= vb_seed << 5; return lo + (int)(vb_seed % (uint32_t)(hi - lo + 1)); }
static void vb_raw(uint32_t* w, int x, int y, int z) {
    w[0] = (uint32_t)(uint16_t)x << 16 | (uint16_t)y; w[1] = (uint32_t)(uint16_t)z << 16;
    w[2] = (uint32_t)vb_rand(0, 0xFFFF) << 16 | (uint32_t)vb_rand(0, 0xFFFF); w[3] = (uint32_t)vb_rand(0, 0x7FFFFFFF) * 2u + 1u;
}
static Mat vb_view(int k) {                   /* a match-like camera: turned, moved back, then the perspective */
    Mat m; mat_ident(&m);
    float a = 0.3f + 0.7f * (float)k, c = cosf(a), sn = sinf(a);
    m.m[0][0] = c; m.m[0][2] = -sn; m.m[2][0] = sn; m.m[2][2] = c;
    m.m[3][0] = 120.0f * (float)k - 60; m.m[3][1] = -300; m.m[3][2] = -2500;
    return m;
}
static Mat vb_persp(void) {
    float f = 1.0f / tanf(0.39f), n = 30, fr = 8000;
    Mat p; memset(&p, 0, sizeof(p));
    p.m[0][0] = f * 0.75f; p.m[1][1] = f; p.m[2][2] = (fr + n) / (n - fr); p.m[2][3] = -1; p.m[3][2] = 2 * fr * n / (n - fr);
    return p;
}
static uint32_t vb_us(void) { return (uint32_t)plat_time_us(); }
static void vfpu_fast_check(void) {
    enum { BN = 1024 };
    uint32_t (*raw)[4] = memalign(16, BN * 16);
    V* oa = memalign(16, 64 * sizeof(V));
    V* ob = memalign(16, 64 * sizeof(V));
    Mat* mm = memalign(16, 4 * sizeof(Mat));
    if (!raw || !oa || !ob || !mm) { free(raw); free(oa); free(ob); free(mm); LOGW(LOG_GFX, "PSP timing at boot: no memory for it"); return; }
    Mat *M = &mm[0], *P = &mm[1], *R = &mm[2], *Q = &mm[3];
    /* 1. the same bits: tests of 64 vertices */
    int same = vfpu_mode != 0, tested = 0, bad = -1;
    for (int set = 0; set < 16 && same; set++) {
        mat_ident(M); mat_ident(P);
        if (set >= 4 && set < 8) {                /* w = z * WMIN (on it at z = 1), w = WMIN, w just under it */
            P->m[3][3] = set == 4 ? 0 : set == 5 ? WMIN : set == 6 ? 0.0099f : 0.0101f;
            P->m[2][3] = set == 4 ? WMIN : 0;
        } else if (set >= 8) { *M = vb_view(set - 8); *P = vb_persp(); mat_mul(P, M, P); }
        for (int i = 0; i < 64; i++) {
            if (set < 8) vb_raw(raw[i], vb_rand(-5, 5), vb_rand(-5, 5), vb_rand(-5, 5));     /* x = +-w, |x| = 4w, ... */
            else vb_raw(raw[i], vb_rand(-3000, 3000), vb_rand(-600, 900), vb_rand(-3000, 3000));
        }
        if (set == 1) for (int i = 0; i < 64; i++) vb_raw(raw[i], (i % 9) - 4, ((i / 9) % 9) - 4, (i % 3) - 1);   /* every edge value */
        memset(oa, 0, 64 * sizeof(V)); memset(ob, 0, 64 * sizeof(V));
        vb_run(oa, 63, (const uint32_t (*)[4])raw, 64, M, P, 0, set & 1);
        vb_run(ob, 63, (const uint32_t (*)[4])raw, 64, M, P, vfpu_mode, set & 1);
        for (int i = 0; i < 64 && same; i++) {
            ob[i].s = oa[i].s;                    /* both set s later from the same numbers; compare the rest */
            if (memcmp(&oa[i], &ob[i], sizeof(V))) { same = 0; bad = set * 64 + i; }
        }
        tested += 64;
    }
    /* 2. times on the match-like view (best of 5) */
    for (int i = 0; i < BN; i++) vb_raw(raw[i], vb_rand(-3000, 3000), vb_rand(-600, 900), vb_rand(-3000, 3000));
    *M = vb_view(1); *P = vb_persp(); mat_mul(P, M, P);
    uint32_t t_mem = ~0u, t_reg = ~0u, t_lit = ~0u, t_c = ~0u;
    for (int rep = 0; rep < 5; rep++) {
        uint32_t t0 = vb_us(); vb_run(oa, 63, (const uint32_t (*)[4])raw, BN, M, P, 0, 0);
        uint32_t t1 = vb_us(); if (vfpu_mode) vb_run(ob, 63, (const uint32_t (*)[4])raw, BN, M, P, vfpu_mode, 0);
        uint32_t t2 = vb_us(); vb_run(ob, 63, (const uint32_t (*)[4])raw, BN, M, P, 0, 1);
        uint32_t t3 = vb_us();
        int keep = vfpu_mode; vfpu_mode = 0; vb_run(ob, 63, (const uint32_t (*)[4])raw, BN, M, P, 0, 0); vfpu_mode = keep;
        uint32_t t4 = vb_us();
        if (t1 - t0 < t_mem) t_mem = t1 - t0;
        if (t2 - t1 < t_reg) t_reg = t2 - t1;
        if (t3 - t2 < t_lit) t_lit = t3 - t2;
        if (t4 - t3 < t_c) t_c = t4 - t3;
    }
    if (vfpu_mode) vfpu_fast = same && t_reg < t_mem ? vfpu_mode : 0;
    /* 3. matrices: vmmul's operand form, then times (200 each, best of 3) */
    int form = 0;
    for (int f = 1; f <= 4 && !form; f++) {
        int ok = 1;
        for (int t = 0; t < 6 && ok; t++) {
            for (int i = 0; i < 16; i++) { M->m[i >> 2][i & 3] = (float)vb_rand(-4000, 4000) / 997.0f; P->m[i >> 2][i & 3] = (float)vb_rand(-4000, 4000) / 1009.0f; }
            if (t == 5) *P = vb_persp();
            Mat c; Mat t1;
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++) c.m[i][j] = M->m[i][0] * P->m[0][j] + M->m[i][1] * P->m[1][j] + M->m[i][2] * P->m[2][j] + M->m[i][3] * P->m[3][j];
            vfpu_matmul(R, M, P, f); t1 = *R;
            for (int i = 0; i < 4 && ok; i++)
                for (int j = 0; j < 4 && ok; j++) {
                    float mag = fabsf(M->m[i][0] * P->m[0][j]) + fabsf(M->m[i][1] * P->m[1][j]) + fabsf(M->m[i][2] * P->m[2][j]) + fabsf(M->m[i][3] * P->m[3][j]);
                    if (fabsf(t1.m[i][j] - c.m[i][j]) > 1e-5f * mag + 1e-30f) ok = 0;
                }
        }
        if (ok) form = f;
    }
    uint32_t t_mc = ~0u, t_mv = ~0u, t_rd = ~0u, t_dir = ~0u;
    for (int rep = 0; rep < 3; rep++) {
        uint32_t t0 = vb_us(); vmm_mode = 0; for (int i = 0; i < 200; i++) mat_mul(R, M, (i & 1) ? Q : P);
        uint32_t t1 = vb_us(); if (form) { vmm_mode = form; for (int i = 0; i < 200; i++) mat_mul(R, M, (i & 1) ? Q : P); vmm_mode = 0; }
        uint32_t t2 = vb_us(); for (int i = 0; i < 200; i++) mat_read((i & 1) ? Q : R, 0x1000u + 64u * (uint32_t)(i & 31));
        uint32_t t3 = vb_us(); { static const int8_t d[3] = { 40, -70, 90 }; float o[3]; for (int i = 0; i < 200; i++) { dir_coef(d, o); R->m[0][i & 3] = o[0]; } }
        uint32_t t4 = vb_us();
        if (t1 - t0 < t_mc) t_mc = t1 - t0;
        if (t2 - t1 < t_mv) t_mv = t2 - t1;
        if (t3 - t2 < t_rd) t_rd = t3 - t2;
        if (t4 - t3 < t_dir) t_dir = t4 - t3;
    }
    vmm_mode = form && t_mv < t_mc ? form : 0;
    char why[64];
    if (!vfpu_mode) snprintf(why, sizeof(why), "no VFPU transform");
    else if (!same) snprintf(why, sizeof(why), "differs at test vertex %d: not used", bad);
    else snprintf(why, sizeof(why), "same bits on %d vertices: %s", tested, vfpu_fast ? "used" : "slower, not used");
    LOGI(LOG_GFX, "PSP timing at boot (ns each; best of several runs, data in the cache): vertex %u in C, %u through memory, %u in the VFPU's registers (%s); "
         "lighting by 2 lights +%u; matrix multiply %u in C, %u on the VFPU (%s); matrix read %u; light direction %u",
         (unsigned)(t_c * 1000u / BN), (unsigned)(t_mem * 1000u / BN), vfpu_mode ? (unsigned)(t_reg * 1000u / BN) : 0u, why,
         t_lit > t_mem ? (unsigned)((t_lit - t_mem) * 1000u / BN) : 0u, (unsigned)(t_mc * 5u), form ? (unsigned)(t_mv * 5u) : 0u, !form ? "no operand form gives the C product: not used" : vmm_mode ? "used" : "slower, not used", (unsigned)(t_rd * 5u), (unsigned)(t_dir * 5u));
    free(raw); free(oa); free(ob); free(mm);
}
#endif

/* A load wholly outside one side of the view (on the normal courts, about 30% of a match's vertices:
 * the crowd, the judges and the stands behind the camera, the off-screen side of the court) is not
 * transformed: its vertices keep that side's bit (every one of them has it, so a triangle of them is
 * dropped as before; their other bits are not known) and their RAM words, and a triangle that is not
 * dropped by the bits known transforms them then (vtx_late), with the matrices and lights of their
 * load (kept in a record), so every number is what the load would have given. The test: the
 * positions' box, its centre through the model-view-projection and each clip coordinate's reach
 * (|row| . half size: an upper bound); a margin of 1e-4 of the magnitudes keeps it on the safe side
 * of the per-vertex test's rounding (whose error is ~1e-7 of them). */
#define VREC_N 16
typedef struct {
    Mat M, P;                                      /* first: 16-byte aligned for the VFPU (lv.q) */
    float lk[7][3], lc[7][3], amb[3], la[2][3], tsc, ttc, fmul, foff;
    int lit, tgen, tlin, fog, nl;
    uint32_t refs;
} __attribute__((aligned(16))) VxRec;
_Static_assert(sizeof(VxRec) % 16 == 0 && offsetof(VxRec, P) % 16 == 0, "every record's matrices 16-byte aligned");
static VxRec vrec[VREC_N];
static uint32_t vraw[NV][4];
static int vrec_next;
static inline void vlazy_drop(int i) { if (vlazy[i]) { vrec[vlazy[i] - 1].refs--; vlazy[i] = 0; } }
static void vlazy_reset(void) { memset(vlazy, 0, sizeof(vlazy)); for (int k = 0; k < VREC_N; k++) vrec[k].refs = 0; }
static uint8_t box_outside(const float lo[3], const float hi[3], const Mat* P) {
    float c[3], h[3], cc[4], e[4], mag = 0;
    for (int k = 0; k < 3; k++) { c[k] = (lo[k] + hi[k]) * 0.5f; h[k] = (hi[k] - lo[k]) * 0.5f; }
    for (int j = 0; j < 4; j++) {
        float a0 = c[0] * P->m[0][j], a1 = c[1] * P->m[1][j], a2 = c[2] * P->m[2][j];
        cc[j] = a0 + a1 + a2 + P->m[3][j];
        e[j] = fabsf(P->m[0][j]) * h[0] + fabsf(P->m[1][j]) * h[1] + fabsf(P->m[2][j]) * h[2];
        mag += fabsf(a0) + fabsf(a1) + fabsf(a2) + fabsf(P->m[3][j]) + e[j];
    }
    float m = 1e-4f * mag + 1e-3f;
    uint8_t k = 0;
    if (cc[0] + cc[3] + e[0] + e[3] < -m) k |= 1;      /* x + w < 0 at every point of the box */
    if (cc[0] - cc[3] - e[0] - e[3] > m) k |= 2;       /* x - w > 0 */
    if (cc[1] + cc[3] + e[1] + e[3] < -m) k |= 4;
    if (cc[1] - cc[3] - e[1] - e[3] > m) k |= 8;
    if (cc[2] + cc[3] + e[2] + e[3] < -m) k |= 16;
    if (cc[2] - cc[3] - e[2] - e[3] > m) k |= 32;
    if (cc[3] + e[3] < WMIN - m) k |= 64;
    return k;
}
/* The transform of a vertex whose load was left untransformed (a triangle or a command needs it). */
static void vtx_late(int i) {
    VxRec* r = &vrec[vlazy[i] - 1];
#ifdef __psp__
    if (vfpu_mode) vfpu_load(&r->M, &r->P);       /* load_vertices loads its own matrices again each time */
#endif
    vtx_one(&vb[i], vraw[i][0], vraw[i][1], vraw[i][2], vraw[i][3], &r->M, &r->P, r->lit, r->tgen, r->tlin, r->fog, r->nl,
            r->tsc, r->ttc, r->fmul, r->foff, r->lk, r->lc, r->amb, r->la, VFPU_FAST);
    vlazy_drop(i);
    st.vtx_late++;
}

static void load_vertices(uint32_t addr, int n, int dest) {
    if (dest < 0 || n < 0 || dest + n > NV) { st.bad_cmd++; return; }
    for (int i = 0; i < n; i++) vlazy_drop(dest + i);
    /* 3D drawn into an image is not drawn here (off_tri): its vertices (the players' shadows, a
     * quarter of a match's) are not transformed. Marked (0x80, no plane bit: G_CULLDL keeps the
     * list); a triangle on the screen that used one would be dropped and counted. */
    if (!on_screen && (!gi_cur || gi_cur_idle())) {
        for (int i = 0; i < n; i++) { V* v = &vb[dest + i]; v->rej = 0x80; v->clip = 0; v->ver = 0; }
        st.vtx += (uint32_t)n; st.vtx_hidden += (uint32_t)n;
        return;
    }
    PHASE(GPH_VTX);
    if (mp_dirty) update_mp();
    if (lights_dirty && (geom & G_LIGHTING)) update_lights();
    if (lookat_dirty && (geom & G_LIGHTING) && (geom & G_TEXTURE_GEN)) update_lookat();
    const Mat* M = &mv[mv_top];
    const float tsc = (float)texs.sc * (1.0f / 65536.0f / 32.0f), ttc = (float)texs.tc * (1.0f / 65536.0f / 32.0f);
    const uint32_t gm = geom;
    const int lit = (gm & G_LIGHTING) != 0, tgen = lit && (gm & G_TEXTURE_GEN), tlin = (gm & G_TEXTURE_GEN_LINEAR) != 0, fog = (gm & G_FOG) != 0;
    int nl = 0;
    float lk[7][3], lc[7][3], amb[3] = { 0, 0, 0 }, la[2][3];
    if (lit) {
        nl = nlights < 7 ? nlights : 7;
        for (int l = 0; l < nl; l++)
            for (int j = 0; j < 3; j++) { lk[l][j] = light_coef[l][j]; lc[l][j] = light_col[l][j]; }
        for (int j = 0; j < 3; j++) amb[j] = light_col[nlights][j];
        if (tgen) memcpy(la, lookat_coef, sizeof(la));
    }
    const float fmul = (float)fog_mul, foff = (float)fog_off;
    /* the RAM read directly when the whole load is inside it (P32 checks every word) */
    const uint32_t* src = (addr & 3) == 0 && addr < RDRAM_SIZE && (uint32_t)n * 16 <= RDRAM_SIZE - addr ? (const uint32_t*)(const void*)(g_rdram + addr) : NULL;
#ifdef __psp__
    if (vfpu_mode < 0) { vfpu_check(); vfpu_fast_check(); }   /* before any vertex is transformed, now or later */
#endif
    if (n >= 4) {                                    /* wholly outside one side: left for later */
        /* the box in integers (the PSP's min/max instructions; no float compare and branch a vertex) */
        int lx = 32767, ly = 32767, lz = 32767, hx = -32768, hy = -32768, hz = -32768;
        for (int i = 0; i < n; i++) {
            uint32_t w0, w1;
            if (src) { w0 = src[4 * i]; w1 = src[4 * i + 1]; }
            else { w0 = P32(addr + 16u * (uint32_t)i); w1 = P32(addr + 16u * (uint32_t)i + 4); }
            int x = (int16_t)(w0 >> 16), y = (int16_t)w0, z = (int16_t)(w1 >> 16);
            lx = x < lx ? x : lx; hx = x > hx ? x : hx;
            ly = y < ly ? y : ly; hy = y > hy ? y : hy;
            lz = z < lz ? z : lz; hz = z > hz ? z : hz;
        }
        const float lo[3] = { (float)lx, (float)ly, (float)lz }, hi[3] = { (float)hx, (float)hy, (float)hz };
        uint8_t out = box_outside(lo, hi, &mp);
        int k = -1;
        if (out)
            for (int t = 0; t < VREC_N; t++) { int q = (vrec_next + t) % VREC_N; if (!vrec[q].refs) { k = q; break; } }
        if (k >= 0) {
            VxRec* r = &vrec[k];
            vrec_next = (k + 1) % VREC_N;
            r->M = *M; r->P = mp;
            r->lit = lit; r->tgen = tgen; r->tlin = tlin; r->fog = fog; r->nl = nl;
            r->tsc = tsc; r->ttc = ttc; r->fmul = fmul; r->foff = foff;
            if (lit) {                               /* the lights only when lit */
                memcpy(r->lk, lk, sizeof(lk[0]) * (size_t)nl); memcpy(r->lc, lc, sizeof(lc[0]) * (size_t)nl);
                memcpy(r->amb, amb, sizeof(amb));
                if (tgen) memcpy(r->la, la, sizeof(la));
            }
            r->refs = (uint32_t)n;
            for (int i = 0; i < n; i++) {
                uint32_t* w = vraw[dest + i];
                if (src) memcpy(w, src + 4 * i, 16);
                else for (int j = 0; j < 4; j++) w[j] = P32(addr + 16u * (uint32_t)i + 4u * (uint32_t)j);
                V* v = &vb[dest + i];
                v->rej = out; v->clip = 0; v->ver = 0;
                vlazy[dest + i] = (uint8_t)(k + 1);
            }
            st.vtx += (uint32_t)n; st.vtx_wait += (uint32_t)n;
            PHASE_END();
            return;
        }
    }
#ifdef __psp__
    if (vfpu_mode) vfpu_load(M, &mp);
#endif
    const int fast = VFPU_FAST;                      /* read once: the asm's memory clobber would read it every vertex */
    V* v = &vb[dest];
    for (int i = 0; i < n; i++, addr += 16, v++) {
        uint32_t w0, w1, w2, w3;
        if (src) { w0 = src[0]; w1 = src[1]; w2 = src[2]; w3 = src[3]; src += 4; }
        else { w0 = P32(addr); w1 = P32(addr + 4); w2 = P32(addr + 8); w3 = P32(addr + 12); }
        vtx_one(v, w0, w1, w2, w3, M, &mp, lit, tgen, tlin, fog, nl, tsc, ttc, fmul, foff, lk, lc, amb, la, fast);
    }
    st.vtx += (uint32_t)n;
    PHASE_END();
}

/* ---------- images the game draws into and then uses as textures ---------- */

/* The N64 draws them into its RAM (the score digits and labels of the Bowser Stage, for example).
 * Here the CPU draws their rectangles into shadow copies, never into the game's RAM (drawing must not
 * change the game's state: ad hoc lockstep), and TMEM loads from the rows drawn read the shadow.
 * Not emulated (the image is left to the game's RAM, as before): 3D drawing into an image, and copies
 * of the screen (the picture is on the GE, not in the game's RAM). A shadow is dropped when the game's
 * RAM under it changes after it was drawn (the memory was given to something else). */
typedef struct {
    uint32_t addr, width, bpp, rows, mem;   /* bpp: bytes per pixel, 2 or 4 (1: a read-back 8-bit image); mem: bytes taken from the arena */
    uint32_t last;                     /* task it was last drawn or read in */
    uint8_t* px;                       /* the image's bytes, laid out as in g_rdram (addr is 8-aligned) */
    uint8_t* drawn;                    /* per row: drawn here */
    uint32_t lo, hi;                   /* game addresses of the drawn rows, [lo, hi); empty when lo >= hi */
    uint32_t sig, checked;             /* hash of the game's RAM under [lo, hi), task it was checked in */
    uint8_t sig_ok, skip, used;        /* skip: drawn in ways not emulated here */
    uint8_t idle;                      /* drawn for IDLE_TASKS tasks and never read: not drawn until read */
    uint16_t unread;                   /* tasks it was drawn in since it was last read */
    uint32_t drawn_task;
    uint32_t mseq;                     /* order of its last draw among these images (the newest wins where they overlap) */
} Off;
#define IDLE_TASKS 30
#define OFF_N 64
/* Their own memory (the texture cache is always full and fragmented: taking it from there failed
 * on the PSP, and an image left to the game's RAM shows whatever was there, static or stripes). */
#define OFF_ARENA (768u << 10)
static uint8_t* off_arena;
static Off offs[OFF_N];
static int n_off;
static uint32_t off_mem_used, off_task;
static Off* off_img;                   /* the colour image when it is one of these, else NULL */
static uint32_t off_lo = 0xFFFFFFFFu, off_hi;   /* covers every drawn range: quick test for TMEM loads */
/* Images shown on the TV (16-bit pixels), while the game keeps drawing into them: one it stopped
 * using for a while may hold textures now. */
#define SCR_N 4
#define SCR_STALE 32                   /* tasks */
static uint32_t scr_lo[SCR_N], scr_hi[SCR_N], scr_w[SCR_N], scr_task[SCR_N];
static int n_scr, tmem_from_screen;    /* the last TMEM load read one of them */
static uint32_t cur_scr = 0xFFFFFFFFu; /* the one this frame is drawn into */

static int scr_slot(uint32_t a) {
    for (int i = 0; i < n_scr; i++)
        if (a >= scr_lo[i] && a < scr_hi[i] && off_task - scr_task[i] < SCR_STALE) return i;
    return -1;
}
/* A load from a screen reads the picture only when it reads it as that screen (the texture image
 * as wide as the screen). Memory the game stopped using as a screen holds its textures for a while
 * before SCR_STALE runs out (the doubles VS logo, a CI image loaded by blocks of width 1, 12 VIs
 * after the third screen was let go): those come from the RAM. */
static int screen_load(uint32_t a) { int i = scr_slot(a); return i >= 0 && timg.width == scr_w[i]; }
static void off_note_screen(uint32_t addr, uint32_t width, uint32_t bytes) {
    cur_scr = addr;
    int k = 0;
    for (int i = 0; i < n_scr; i++) {
        if (scr_lo[i] == addr) { scr_w[i] = width; scr_hi[i] = addr + bytes; scr_task[i] = off_task; return; }
        if (scr_task[i] < scr_task[k]) k = i;
    }
    if (n_scr < SCR_N) k = n_scr++;
    scr_lo[k] = addr; scr_w[k] = width; scr_hi[k] = addr + bytes; scr_task[k] = off_task;
}

/* The screen buffers in RAM are never written (the picture is the GE's). Images the game builds
 * from the screen (the small copies behind Ring Shot's rings and the Bowser Stage's item boxes)
 * read the backend's picture instead, at the PSP pixel that shows each N64 pixel: the frame being
 * drawn when they copy that one (it is built late in the frame, before the scoreboard), else the
 * last frame shown. Loads of the screen for a draw onto that same screen are left alone: "the
 * screen under a rectangle" turns those into GE blending. */
static void flush_batch(void);
static uint32_t pic_scr;                /* the N64 screen the last finished picture (gb_shown) holds */
static void scr_other_note(uint32_t src) {
    int j = scr_slot(src & PMASK);
    if (j >= 0 && scr_lo[j] != pic_scr) st.scr_other++;
}
/* Nothing drawn now is drawn: off the screen, into no image, an image nothing reads, or one left
 * out. A load from the screen then needs no picture read back, and none of its bytes at once: the
 * strips the game copies every frame into its 32x32 sample of the screen (128 a frame in every
 * match) are only recorded, each covered by the next (the screen's RAM is never written, and what
 * is still recorded is done by the end of the task, as for any load). */
static int fs_mute, fs_partial;         /* a task drawn for its new images alone: the rest left undrawn (fs_safe) */
static int fs_isnew(uint32_t key);
static int fs_issrc(uint32_t key);
static int draws_dropped(void) {
    return fs_mute || (!on_screen && (!gi_cur || gi_cur_idle()) && (!off_img || off_img->skip || off_img->idle));
}
static const void* rb_px;               /* the picture read (gb_picture_psm's format); NULL: no readback for this load */
static int rb_stride;
static int rb_begin(uint32_t src) {
    if (sl_replay) { rb_px = sl.px; rb_stride = sl.stride; return 1; }
    rb_px = NULL;
    if (!screen_load(src & PMASK) || timg.siz != 2) return 0;
    /* only for a draw that will happen: into an image drawn here, or a copy onto the screen */
    if (fs_mute || (on_screen ? timg.addr == cimg.addr : draws_dropped())) return 0;
    int i = scr_slot(cur_scr);
    if (i >= 0 && (src & PMASK) >= scr_lo[i] && (src & PMASK) < scr_hi[i]) {
        flush_batch();
        uint8_t ph = g_gfx_phase;
        g_gfx_phase = GPH_END;              /* a wait for the GE, like the one at the end of a frame */
        rb_px = gb_drawn(&rb_stride);
        g_gfx_phase = ph;
    }
    else { rb_px = gb_shown(&rb_stride); scr_other_note(src); }
    return rb_px != NULL;
}
/* A run of n pixels from pa (within one line of a screen): RGBA5551 into out. */
static int rb_run(uint32_t pa, uint32_t n, uint16_t* out) {
    pa &= PMASK & ~1u;
    for (int i = 0; i < n_scr; i++) {
        if (pa < scr_lo[i] || pa >= scr_hi[i] || !scr_w[i]) continue;
        uint32_t k = (pa - scr_lo[i]) >> 1, x = k % scr_w[i], y = k / scr_w[i];
        if (x + n > scr_w[i]) return 0;
        int py = (int)map_y((float)y + 0.5f);
        py = py < 0 ? 0 : py >= GB_H ? GB_H - 1 : py;
        float fx = map_x((float)x + 0.5f);
        int px0 = (int)fx, px1 = (int)(fx + kx * (float)(n - 1));   /* the PSP pixels this run reads */
        px0 = px0 < 0 ? 0 : px0 >= GB_W ? GB_W - 1 : px0;
        px1 = px1 < px0 ? px0 : px1 >= GB_W ? GB_W - 1 : px1;
        int cnt = px1 - px0 + 2 > GB_W - px0 ? GB_W - px0 : px1 - px0 + 2;
        if (gb_picture_psm() == GB_PSM_5650) {
            const uint16_t* row = (const uint16_t*)gb_row((const uint16_t*)rb_px + py * rb_stride + px0, cnt) - px0;
            for (uint32_t j = 0; j < n; j++, fx += kx) {
                int px = (int)fx;
                px = px < 0 ? 0 : px >= GB_W ? GB_W - 1 : px;
                uint32_t c = row[px];
                out[j] = (uint16_t)((c & 31) << 11 | ((c >> 6) & 31) << 6 | ((c >> 11) & 31) << 1 | 1);
            }
        } else {
            const uint32_t* row = (const uint32_t*)gb_row((const uint32_t*)rb_px + py * rb_stride + px0, cnt) - px0;
            for (uint32_t j = 0; j < n; j++, fx += kx) {
                int px = (int)fx;
                px = px < 0 ? 0 : px >= GB_W ? GB_W - 1 : px;
                uint32_t c = row[px];
                out[j] = (uint16_t)(((c >> 3) & 31) << 11 | ((c >> 11) & 31) << 6 | ((c >> 19) & 31) << 1 | 1);
            }
        }
        st.rb_px += n;
        return 1;
    }
    return 0;
}
static uint32_t rb_pixel(uint32_t pa) {          /* RGBA5551 of the 16-bit pixel at pa */
    pa &= PMASK & ~1u;
    for (int i = 0; i < n_scr; i++) {
        if (pa < scr_lo[i] || pa >= scr_hi[i] || !scr_w[i]) continue;
        uint32_t n = (pa - scr_lo[i]) >> 1, x = n % scr_w[i], y = n / scr_w[i];
        int px = (int)map_x((float)x + 0.5f), py = (int)map_y((float)y + 0.5f);
        px = px < 0 ? 0 : px >= GB_W ? GB_W - 1 : px;
        py = py < 0 ? 0 : py >= GB_H ? GB_H - 1 : py;
        st.rb_px++;
        if (gb_picture_psm() == GB_PSM_5650) {
            uint32_t c = ((const uint16_t*)rb_px)[py * rb_stride + px];
            return (c & 31) << 11 | ((c >> 6) & 31) << 6 | ((c >> 11) & 31) << 1 | 1;
        }
        uint32_t c = ((const uint32_t*)rb_px)[py * rb_stride + px];
        return ((c >> 3) & 31) << 11 | ((c >> 11) & 31) << 6 | ((c >> 19) & 31) << 1 | 1;
    }
    return P16(pa);
}

static void off_drop(Off* o) {
    if (o->px) {
        memset(o->drawn, 0, o->rows);
        memcpy(o->px, g_rdram + o->addr, o->rows * o->width * o->bpp);
    }
    o->lo = o->hi = 0; o->sig_ok = 0;
}
static void off_skip(Off* o, const char* why) {
    if (o->skip) return;
    o->skip = 1;
    o->lo = o->hi = 0;
    if (o->px) { off_mem_used -= o->mem; o->px = o->drawn = NULL; o->rows = 0; }
    LOGI(LOG_GFX, "image 0x%06X (%u wide): %s, left to the game's RAM", (unsigned)o->addr, (unsigned)o->width, why);
}

/* First fit between the images' blocks. */
static uint8_t* off_alloc_mem(uint32_t bytes) {
    uint32_t bs[OFF_N], be[OFF_N];
    int n = 0;
    bytes = (bytes + 15) & ~15u;
    for (int i = 0; i < n_off; i++)
        if (offs[i].px) { bs[n] = (uint32_t)(offs[i].px - off_arena); be[n] = bs[n] + ((offs[i].mem + 15) & ~15u); n++; }
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && bs[j - 1] > bs[j]; j--) {
            uint32_t t = bs[j]; bs[j] = bs[j - 1]; bs[j - 1] = t; t = be[j]; be[j] = be[j - 1]; be[j - 1] = t;
        }
    uint32_t at = 0;
    for (int i = 0; i <= n; i++) {
        uint32_t end = i < n ? bs[i] : OFF_ARENA;
        if (end >= at + bytes) return off_arena + at;
        if (i < n && be[i] > at) at = be[i];
    }
    return NULL;
}

/* Gives the memory of the image used longest ago (not in this task) back; 0 when there is none. */
static int off_evict(const Off* keep) {
    Off* best = NULL;
    for (int i = 0; i < n_off; i++) {
        Off* o = &offs[i];
        if (o == keep || !o->px || o->last == off_task) continue;
        if (!best || o->last < best->last) best = o;
    }
    if (!best) return 0;
    LOGI(LOG_GFX, "image 0x%06X: its memory is given to another image (unused for %u tasks)", (unsigned)best->addr, (unsigned)(off_task - best->last));
    off_mem_used -= best->mem;
    best->px = best->drawn = NULL; best->rows = 0; best->lo = best->hi = 0; best->sig_ok = 0;
    return 1;
}

/* The image the game draws into: found or noted (memory is taken at the first draw). */
static Off* off_get(uint32_t addr, uint32_t width, uint32_t siz) {
    if (siz < 1 || (addr & 7) || width == 0 || width > 1024) return NULL;
    uint32_t bpp = siz == 3 ? 4u : siz == 2 ? 2u : 1u;
    for (int i = 0; i < n_off; i++)
        if (offs[i].addr == addr && offs[i].width == width && offs[i].bpp == bpp) return &offs[i];
    if (n_off == OFF_N) { LOG_N(3, LV_WARN, LOG_GFX, "more than %d images drawn into: 0x%06X skipped", OFF_N, (unsigned)addr); return NULL; }
    Off* o = &offs[n_off++];
    memset(o, 0, sizeof(*o));
    o->addr = addr; o->width = width; o->bpp = bpp;
    return o;
}

/* Memory (from the texture block) for rows 0 .. need - 1 of the image: as tall as the scissor when
 * the game set one for it (the Bowser Stage's images), else as far down as it draws. */
static int off_rows(Off* o, int need) {
    if (o->skip) return 0;
    o->last = off_task;
    if (o->px && (uint32_t)need <= o->rows) return 1;
    uint32_t line = o->width * o->bpp, rows;
    if (o->addr == zimg) rows = ((uint32_t)need + 31) & ~31u;      /* the scratch grows by 32 rows */
    else rows = scis_x1 <= (int)o->width && scis_y1 > 0 ? (uint32_t)scis_y1 : (uint32_t)need;
    if (rows < (uint32_t)need) rows = (uint32_t)need;
    if (rows > 256) rows = 256;
    if (o->addr + rows * line > RDRAM_SIZE) rows = (RDRAM_SIZE - o->addr) / line;
    if (rows <= o->rows) return o->px != NULL;
    uint32_t mem = rows * line + rows;
    if (!off_arena && !(off_arena = plat_alloc_big(OFF_ARENA, "images drawn by the CPU"))) { off_skip(o, "no memory"); return 0; }
    uint8_t* p;
    while (!(p = off_alloc_mem(mem)) && off_evict(o)) {}
    if (!p) {
        LOG_N(10, LV_WARN, LOG_GFX, "image 0x%06X: no memory for %u rows (%u KB in use), this draw is skipped", (unsigned)o->addr, (unsigned)rows, (unsigned)(off_mem_used >> 10));
        return 0;
    }
    uint32_t old = o->px ? o->rows : 0;
    if (o->px) {
        memmove(p, o->px, old * line);          /* a new block never overlaps the old one (both are in use) */
        memmove(p + rows * line, o->drawn, old);
        off_mem_used -= o->mem;
    }
    memcpy(p + old * line, g_rdram + o->addr + old * line, (rows - old) * line);
    memset(p + rows * line + old, 0, rows - old);
    o->px = p; o->drawn = p + rows * line; o->rows = rows; o->mem = mem;
    off_mem_used += mem;
    if (!old) LOGI(LOG_GFX, "image 0x%06X: %ux%u drawn by the CPU (%u KB for these images)", (unsigned)o->addr, (unsigned)o->width,
                   (unsigned)rows, (unsigned)(off_mem_used >> 10));
    return 1;
}

static uint32_t off_mseq;
static void off_mark(Off* o, int y0, int y1) {
    uint32_t line = o->width * o->bpp;
    o->mseq = ++off_mseq;
    for (int y = y0; y < y1; y++) o->drawn[y] = 1;
    uint32_t lo = o->addr + (uint32_t)y0 * line, hi = o->addr + (uint32_t)y1 * line;
    if (o->lo >= o->hi) { o->lo = lo; o->hi = hi; }
    else { if (lo < o->lo) o->lo = lo; if (hi > o->hi) o->hi = hi; }
    if (o->lo < off_lo) off_lo = o->lo;
    if (o->hi > off_hi) off_hi = o->hi;
    o->sig_ok = 0;
}

static uint32_t ram_sig(uint32_t lo, uint32_t hi) {
    const uint32_t* w = (const uint32_t*)(g_rdram + (lo & ~3u));
    uint32_t h = 2166136261u, n = ((hi + 3) & ~3u) - (lo & ~3u);
    for (uint32_t i = 0; i < n / 4; i++) h = (h ^ w[i]) * 16777619u;
    return h;
}

/* The shadow holding the game address a (a drawn row of a valid image), or NULL. Once per task each
 * image is checked against the game's RAM under it. */
static Off* off_at(uint32_t a) {
    for (;;) {
        /* Images over the same memory (the menu's 304-wide background and the pause's snapshot
         * after it): the one drawn last is what the RAM would hold. */
        Off* o = NULL;
        for (int i = 0; i < n_off; i++) {
            Off* q = &offs[i];
            if (a < q->lo || a >= q->hi || q->skip) continue;
            if (!q->drawn[(a - q->addr) / (q->width * q->bpp)]) continue;
            if (!o || q->mseq > o->mseq) o = q;
        }
        if (!o) return NULL;
        if (o->checked != off_task) {
            o->checked = off_task;
            uint32_t h = ram_sig(o->lo, o->hi);
            if (!o->sig_ok) { o->sig = h; o->sig_ok = 1; }
            else if (h != o->sig) {
                /* An image last drawn long ago whose memory the game has since used for something
                 * else (a menu label read again as the match's data): the RAM is the truth. */
                if (off_task - o->drawn_task > 300)
                    LOGI(LOG_GFX, "image 0x%06X: not drawn for %u frames, the game reused its memory: the CPU's copy is dropped", (unsigned)o->addr, (unsigned)(off_task - o->drawn_task));
                else
                    LOGI(LOG_GFX, "image 0x%06X: the game wrote its RAM there, the CPU's drawing is dropped", (unsigned)o->addr);
                off_drop(o);
                continue;
            }
        }
        if (!o->used) { o->used = 1; LOGI(LOG_GFX, "image 0x%06X drawn by the CPU is used as a texture", (unsigned)o->addr); }
        o->last = off_task;
        return o;
    }
}
/* A load touches the drawn rows of an image (checked once per load: the rest go the fast way). */
static int off_overlaps(uint32_t a, uint32_t n) {
    a &= PMASK;
    if (a >= off_hi || a + n <= off_lo) return 0;
    int hit = 0;
    for (int i = 0; i < n_off; i++) {
        Off* o = &offs[i];
        if (o->px && o->lo < o->hi && a < o->hi && a + n > o->lo) {
            hit = 1;
            if (o == off_img) continue;                /* read while drawing into it: not a use */
            o->unread = 0;
            if (o->idle) { o->idle = 0; LOGI(LOG_GFX, "image 0x%06X: read again: drawn again", (unsigned)o->addr); }
        }
    }
    return hit;
}
/* TMEM loads where off_overlaps(): the game's RAM or the shadow, word by word */
/* Past the end of the 4 MB of RAM (the game loads screen lines below its 224-line picture, and the
 * third screen buffer ends at the 4 MB mark): nothing there on a console without the Expansion Pak,
 * read as zeros. */
#define PAST_END(pa, nb) ((pa) >= RDRAM_SIZE ? (st.past_end += (nb), 1) : 0)
static uint32_t T32(uint32_t pa) {
    if (PAST_END(pa, 4)) return 0;
    if (rb_px) return rb_pixel(pa) << 16 | rb_pixel(pa + 2);
    Off* o = off_at(pa & PMASK);
    if (o) pa &= PMASK;
    if (!o) return P32(pa);
    st.off_reads++;
    return *(const uint32_t*)(o->px + ((pa - o->addr) & ~3u));
}
static uint32_t T16(uint32_t pa) {
    if (PAST_END(pa, 2)) return 0;
    if (rb_px) return rb_pixel(pa);
    Off* o = off_at(pa & PMASK);
    if (o) pa &= PMASK;
    return o ? *(const uint16_t*)(o->px + (((pa - o->addr) ^ 2) & ~1u)) : P16(pa);
}
static uint32_t T8(uint32_t pa) {
    if (PAST_END(pa, 1)) return 0;
    if (rb_px) { uint32_t c = rb_pixel(pa); return pa & 1 ? c & 0xFF : c >> 8; }
    Off* o = off_at(pa & PMASK);
    if (o) pa &= PMASK;
    return o ? o->px[(pa - o->addr) ^ 3] : P8(pa);
}
/* Where the bytes from pa on come from, for as many as one source holds (at most *n, cut to that):
 * byte pa + i is base[(pa + i) ^ 3], the word at a multiple of 4 is *(uint32_t*)(base + pa + i).
 * A drawn row of an image the CPU draws (its shadow), else the game's RAM up to the next such
 * row; NULL past the end of RAM (zeros). One lookup per run instead of one per byte. */
static const uint8_t* src_run(uint32_t pa, uint32_t* n) {
    if (pa >= RDRAM_SIZE) { st.past_end += *n; return NULL; }
    uint32_t end = RDRAM_SIZE;
    if (pa < off_hi && pa + *n > off_lo) {
        Off* o = off_at(pa);
        if (o) {
            uint32_t rowb = o->width * o->bpp, e = o->addr + ((pa - o->addr) / rowb + 1) * rowb;
            if (e > o->hi) e = o->hi;
            if (*n > e - pa) *n = e - pa;
            st.off_reads += (*n + 3) / 4;
            return (const uint8_t*)((uintptr_t)o->px - o->addr);
        }
        for (int i = 0; i < n_off; i++) {           /* RAM: up to the next row that has a shadow */
            const Off* q = &offs[i];
            if (!q->px || q->skip || q->lo >= q->hi) continue;
            if (q->lo > pa) { if (q->lo < end) end = q->lo; }
            else if (pa < q->hi) {
                uint32_t rowb = q->width * q->bpp, e = q->addr + ((pa - q->addr) / rowb + 1) * rowb;
                if (e < end) end = e;
            }
        }
    }
    if (*n > end - pa) *n = end - pa;
    return g_rdram;
}
/* n bytes from base (laid out as g_rdram, see src_run) at a into TMEM at d, the odd-line swap sw. */
static void tmem_copy(const uint8_t* base, uint32_t a, uint32_t d, uint32_t sw, uint32_t n) {
    uint32_t i = 0;
    if (!((a ^ d) & 3)) {                            /* same alignment: whole words in between */
        for (; i < n && ((a + i) & 3); i++) tmem[((d + i) ^ sw) & 0xFFF] = base[(a + i) ^ 3];
        for (; i + 4 <= n; i += 4)
            *(uint32_t*)(void*)&tmem[((d + i) ^ sw) & 0xFFF] = __builtin_bswap32(*(const uint32_t*)(const void*)(base + a + i));
    }
    for (; i < n; i++) tmem[((d + i) ^ sw) & 0xFFF] = base[(a + i) ^ 3];
}

/* ---------- deferred TMEM loads ----------
 *
 * A plain load from RAM (most of a match's 280 loads a frame) is only recorded. Textures are found
 * in the cache by what was loaded there (where from, how it was laid out, and a hash of those RAM
 * bytes taken once per frame), and TMEM gets the bytes only when the CPU reads it: a texture not in
 * the cache, CPU drawing, a palette. Daedalus on the PSP keeps no TMEM either. Loads from anything
 * else (the screen, images, past the end of RAM, wrapping TMEM) are done at once, after the loads
 * still pending under them. Host: MT_TMEM_DEFER=0 turns this off for comparisons. */
#define TL_N 64
typedef struct {
    uint32_t lo, hi;              /* TMEM [lo, hi) still exactly as this load left it (lo == hi: none) */
    uint32_t dlo, dhi;            /* the TMEM it writes */
    uint32_t a, b, c, d;          /* block: RAM src, 1 << 28, 0, bytes; tile: image, x0 | y0 << 12 | siz << 24, width | rows << 16, row bytes */
    uint32_t tstride, dxt, key;   /* key: layout and RAM bytes, once known (0: not yet) */
    uint8_t block, pending;
} TLoad;
static TLoad tl[TL_N];
static int tl_n, tl_on = -1;

static int tl_over(uint32_t a, uint32_t b, uint32_t lo, uint32_t hi) {
    return (a < hi && lo < b) || (hi > 4096 && a < hi - 4096);
}
static void tl_apply(TLoad* r) {
    r->pending = 0;
    st.tl_applied++;
    if (r->block) {
        const uint32_t* sp = (const uint32_t*)(const void*)(g_rdram + r->a);
        uint32_t words = r->d / 8, acc = 0;
        for (uint32_t i = 0; i < words; i++, acc += r->dxt, sp += 2) {
            uint32_t* tw = (uint32_t*)(void*)&tmem[(r->dlo + i * 8) & 0xFFF];
            uint32_t hi = sp[0], lo = sp[1];
            if ((acc >> 11) & 1) { tw[0] = __builtin_bswap32(lo); tw[1] = __builtin_bswap32(hi); }
            else { tw[0] = __builtin_bswap32(hi); tw[1] = __builtin_bswap32(lo); }
        }
        return;
    }
    uint32_t x0 = r->b & 0xFFF, y0 = (r->b >> 12) & 0xFFF, siz = (r->b >> 24) & 3, width = r->c & 0xFFFF, rows = r->c >> 16;
    for (uint32_t k = 0; k < rows; k++)
        tmem_copy(g_rdram, r->a + ((((y0 + k) * width + x0) << siz) >> 1), r->dlo + k * r->tstride, (k & 1) ? 4 : 0, r->d);
}
/* TMEM [lo, hi) about to be read or written by the CPU: the loads pending there done, in order,
 * after the older pending ones they write over (or those would land on top later). */
static void tmem_sync(uint32_t lo, uint32_t hi) {
    uint8_t need[TL_N];
    int any = 0;
    for (int i = tl_n - 1; i >= 0; i--) {
        need[i] = 0;
        if (!tl[i].pending) continue;
        if (tl_over(tl[i].dlo, tl[i].dhi, lo, hi)) { need[i] = 1; any = 1; continue; }
        if (!any) continue;
        for (int j = i + 1; j < tl_n; j++)
            if (need[j] && tl[i].dlo < tl[j].dhi && tl[j].dlo < tl[i].dhi) { need[i] = 1; break; }
    }
    if (!any) return;
    for (int i = 0; i < tl_n; i++) if (need[i]) tl_apply(&tl[i]);
}
static void tmem_sync_all(void) { tmem_sync(0, 8192); }
/* TMEM [lo, hi) is loaded again: what was there before is no longer what earlier loads left.
 * solid: every byte of it written (a pending load wholly under it never needs doing). */
/* Every load calls this (twice for most): it also drops, in the same pass and in order, the
 * records with nothing left to do or to tell, so the list stays as short as what TMEM holds (it
 * grew to 32 records before tl_new cleaned it: each load read them all, two passes of ~28 cache
 * lines on the PSP). */
static void tl_trim(uint32_t lo, uint32_t hi, int solid) {
    int j = 0;
    for (int i = 0; i < tl_n; i++) {
        TLoad* r = &tl[i];
        if (solid && r->pending && hi <= 4096 && lo <= r->dlo && r->dhi <= hi) { r->pending = 0; r->lo = r->hi; st.tl_dropped++; continue; }
        if (r->lo < r->hi && tl_over(r->lo, r->hi, lo, hi)) {
            if (hi > 4096 || lo <= r->lo) { if (hi > 4096 || hi >= r->hi) r->lo = r->hi; else r->lo = hi; }
            else r->hi = lo;
        }
        if (!r->pending && r->lo >= r->hi) continue;
        if (j != i) tl[j] = *r;
        j++;
    }
    tl_n = j;
}
/* The second call for a load, same TMEM: tl_trim's first pass left nothing overlapping it, so only
 * the pending loads it covers whole go (solid: no gaps between its rows). */
static void tl_drop_covered(uint32_t lo, uint32_t hi) {
    if (hi > 4096) return;
    int j = 0;
    for (int i = 0; i < tl_n; i++) {
        TLoad* r = &tl[i];
        if (r->pending && lo <= r->dlo && r->dhi <= hi) { r->pending = 0; r->lo = r->hi; st.tl_dropped++; }
        if (!r->pending && r->lo >= r->hi) continue;
        if (j != i) tl[j] = *r;
        j++;
    }
    tl_n = j;
}
static TLoad* tl_new(void) {
    if (tl_n >= TL_N / 2) {                          /* records with nothing left to do or to tell go */
        int j = 0;
        for (int i = 0; i < tl_n; i++) if (tl[i].pending || tl[i].lo < tl[i].hi) tl[j++] = tl[i];
        tl_n = j;
    }
    if (tl_n == TL_N) {
        int j = 0;
        for (int i = 0; i < tl_n; i++) if (tl[i].pending || tl[i].lo < tl[i].hi) tl[j++] = tl[i];
        tl_n = j;
        if (tl_n == TL_N) {                          /* all still needed: the oldest done and dropped */
            if (tl[0].pending) tl_apply(&tl[0]);
            memmove(tl, tl + 1, (TL_N - 1) * sizeof(TLoad));
            tl_n--;
        }
    }
    TLoad* r = &tl[tl_n++];
    memset(r, 0, sizeof(*r));
    return r;
}
static int tl_enabled(void) {
    if (tl_on < 0) {
#ifdef MT_HOST
        const char* e = getenv("MT_TMEM_DEFER"); tl_on = !(e && e[0] == '0');
#else
        tl_on = 1;
#endif
    }
    return tl_on;
}
static inline uint32_t fnv_words(uint32_t h, uint32_t from, uint32_t to) {
    for (uint32_t a = from; a < to; a += 4) h = (h ^ *(const uint32_t*)(const void*)(g_rdram + a)) * 16777619u;
    return h;
}
/* The RAM bytes a load reads. Hashing all of them every frame (a match loads ~150 a frame, some
 * KB each) cost the PSP milliseconds a frame, so, as Daedalus does, each source keeps its hash
 * across frames: hashed in full when first seen, when a cartridge DMA lands on it and every
 * SC_FULL frames; in the frames between, 16 words spread over it are compared (sources up to 256
 * bytes are always hashed in full). Host: MT_TL_VERIFY=1 hashes everything in full as well and
 * counts the frames the sampled check would have shown a stale texture. */
#define SC_N 1024
#define SC_FULL 4
static struct { uint32_t a, b, c, d, lo, hi, h, sh, full, seen; } sc[SC_N];
static int tl_verify = -1;
/* 64 KB regions of the RAM holding a source above (set when one is recorded): a DMA elsewhere (the
 * sound's, dozens a frame) skips the 1024 records. */
#define SC_REG_N (RDRAM_SIZE >> 16)
static uint8_t sc_reg[SC_REG_N];
static inline uint32_t sc_r(uint32_t a) { return (a >> 16) < SC_REG_N ? a >> 16 : SC_REG_N - 1; }
static uint8_t cpu_pages[RDRAM_SIZE >> 12];    /* 4 KB pages where the CPU was seen changing a texture: always hashed in full */
static int cpu_page_hit(uint32_t lo, uint32_t hi) {
    for (uint32_t p = lo >> 12; p <= ((hi - 1) >> 12) && p < (RDRAM_SIZE >> 12); p++) if (cpu_pages[p]) return 1;
    return 0;
}
static void tl_span(const TLoad* r, uint32_t* lo, uint32_t* hi) {
    if (r->block) { *lo = r->a; *hi = r->a + r->d; return; }
    uint32_t x0 = r->b & 0xFFF, y0 = (r->b >> 12) & 0xFFF, siz = (r->b >> 24) & 3, width = r->c & 0xFFFF, rows = r->c >> 16;
    *lo = r->a + (((y0 * width + x0) << siz) >> 1);
    *hi = r->a + ((((y0 + (rows ? rows - 1 : 0)) * width + x0) << siz) >> 1) + r->d;
}
static uint32_t tl_full(const TLoad* r) {
    uint32_t h = 2166136261u;
    if (r->block) return fnv_words(h, r->a, r->a + r->d);
    uint32_t x0 = r->b & 0xFFF, y0 = (r->b >> 12) & 0xFFF, siz = (r->b >> 24) & 3, width = r->c & 0xFFFF, rows = r->c >> 16;
    for (uint32_t k = 0; k < rows; k++) {
        uint32_t a = r->a + ((((y0 + k) * width + x0) << siz) >> 1);
        h = fnv_words(h, a & ~3u, (a + r->d + 3) & ~3u);
    }
    return h;
}
static uint32_t tl_sample(const TLoad* r) {
    uint32_t h = 2166136261u;
    for (uint32_t k = 0; k < 16; k++) {
        uint32_t a;
        if (r->block) a = r->a + (uint32_t)(((uint64_t)r->d * (2 * k + 1)) / 32);
        else {
            uint32_t x0 = r->b & 0xFFF, y0 = (r->b >> 12) & 0xFFF, siz = (r->b >> 24) & 3, width = r->c & 0xFFFF, rows = r->c >> 16;
            uint32_t row = rows ? (rows * (2 * k + 1)) / 32 : 0;
            a = r->a + ((((y0 + row) * width + x0) << siz) >> 1) + (r->d * ((k * 5) % 16 * 2 + 1)) / 32;
        }
        h = (h ^ *(const uint32_t*)(const void*)(g_rdram + (a & ~3u))) * 16777619u;
    }
    return h;
}
/* A cartridge DMA over RAM [lo, hi): sources there are hashed in full when next loaded. */
static void sc_dma(uint32_t lo, uint32_t hi) {
    uint32_t r = sc_r(lo), r1 = hi > lo ? sc_r(hi - 1) : r;
    while (r <= r1 && !sc_reg[r]) r++;
    if (r > r1) return;
    for (int i = 0; i < SC_N; i++) if (sc[i].d && sc[i].lo < hi && lo < sc[i].hi) sc[i].full = 0, sc[i].d = 0;
}
static uint32_t tl_content(const TLoad* r) {
    uint32_t s = (r->a * 2654435761u ^ r->b * 40503u ^ r->c * 9973u ^ r->d) >> 22;
    int hit = sc[s].d && sc[s].a == r->a && sc[s].b == r->b && sc[s].c == r->c && sc[s].d == r->d;
    if (hit && sc[s].seen == off_task + 1) return sc[s].h;
    PHASE(GPH_HASH);
#ifdef MT_HOST
    if (tl_verify < 0) tl_verify = getenv("MT_TL_VERIFY") && getenv("MT_TL_VERIFY")[0] == '1';
#endif
    uint32_t lo, hi; tl_span(r, &lo, &hi);
    uint32_t h;
    if (hit && hi - lo > 256 && off_task + 1 - sc[s].full < SC_FULL && !cpu_page_hit(lo, hi)) {
        uint32_t sh = tl_sample(r);
        if (sh == sc[s].sh) {
            h = sc[s].h; st.tl_sampled++;
            if (tl_verify > 0 && tl_full(r) != h) {
                st.tl_stale++;
                LOG_N(20, LV_INFO, LOG_GFX, "texture source 0x%06X (%u bytes): the CPU changed it, the sampled check missed it", (unsigned)lo, (unsigned)(hi - lo));
            }
            sc[s].seen = off_task + 1;
            PHASE_END();
            return h;
        }
    }
    h = tl_full(r); st.tl_hashed++;
    if (hit && h != sc[s].h) {                       /* changed with no DMA over it: the CPU writes it */
        int fresh = 0;
        for (uint32_t p = lo >> 12; p <= ((hi - 1) >> 12) && p < (RDRAM_SIZE >> 12); p++) if (!cpu_pages[p]) { cpu_pages[p] = 1; fresh = 1; }
        if (fresh) LOG_N(40, LV_INFO, LOG_GFX, "texture source 0x%06X (%u bytes) changed by the CPU: hashed in full every frame from now on", (unsigned)lo, (unsigned)(hi - lo));
    }
    sc[s].a = r->a; sc[s].b = r->b; sc[s].c = r->c; sc[s].d = r->d; sc[s].lo = lo; sc[s].hi = hi;
    for (uint32_t g = sc_r(lo), g1 = hi > lo ? sc_r(hi - 1) : g; g <= g1; g++) sc_reg[g] = 1;
    sc[s].h = h; sc[s].sh = hi - lo > 256 ? tl_sample(r) : 0; sc[s].full = sc[s].seen = off_task + 1;
    PHASE_END();
    return h;
}
/* A texture over TMEM [lo, lo + n) all from one load still there: its key, from that load. */
static int tl_key(uint32_t lo, uint32_t n, uint32_t* k) {
    if (lo + n > 4096) return 0;
    for (int i = tl_n - 1; i >= 0; i--) {
        TLoad* r = &tl[i];
        if (r->lo >= r->hi || r->lo > lo || lo + n > r->hi) continue;
        if (!r->key) {
            uint32_t h = 2166136261u;
            const uint32_t v[7] = { r->a, r->b, r->c, r->d, r->tstride, r->dxt, r->dlo };
            for (int j = 0; j < 7; j++) h = (h ^ v[j]) * 16777619u;
            r->key = ((h ^ tl_content(r)) * 16777619u) | 1u;
        }
        *k = (r->key ^ (lo - r->dlo)) * 16777619u;
        return 1;
    }
    return 0;
}

static void off_tri(void) { if (off_img && off_img->addr != zimg) off_skip(off_img, "the game draws 3D into it"); }

/* ---------- images drawn by the GE (render to texture) ----------
 *
 * The images the game draws into and then textures from (the players' shadows: 3D silhouettes in
 * an 8-bit image; the fire and glow trails of power shots: a sprite scaled into the depth buffer's
 * memory, then drawn many times; blur passes) are drawn by the GE into VRAM and textured straight
 * from there: no CPU work per pixel, no texture decoded every frame, and 3D into images is drawn.
 * Each starts as a copy of the game's RAM under it. A TMEM load from one only records where the
 * texels are (gt); a draw that samples that TMEM gets the VRAM image as its texture. When the CPU
 * needs the texels (a format the GE cannot read the image as, a palette), the image is read back
 * into a CPU copy (an Off) and the load is done again from there. Images too big for the VRAM left
 * (the full-screen snapshot of transitions) keep the CPU path (Off). Host: MT_GE_IMAGES=0 turns
 * this off for comparisons. */
struct Gi {
    uint32_t addr, width, bpp;         /* the N64 image: first byte, pixels per row, bytes per pixel (1 or 2) */
    GbTarget t;                        /* VRAM: its first t.h rows, the first w pixels of each */
    int w, live, nomem;
    uint32_t sigb[16], bchk[16];       /* the game's RAM under it, by bands of 16 rows, when last checked; the task each band was */
    uint32_t sigs[16], bfull[16];      /* 16 words of each band, and the task it was last hashed in full */
    uint32_t bfok, bram, based;        /* bands hashed in full since the draw; bands the CPU wrote since (RAM's again); task of the baselines */
    uint32_t last, checked, drawn_task, seq;   /* task of the last draw or read; RAM checked; last draw */
    uint32_t unread;
    int rows_hint;                     /* rows it had when it went idle */
    int dhi, sig_rows;                 /* rows 0 .. dhi - 1 drawn (what loads find here); rows the RAM checks cover (t.h when drawn) */
    uint8_t idle, used, logged, scis_logged;
    uint32_t fill_seq, fill_lo, fill_hi; uint8_t fill_byte;   /* the last whole-row fill whose bytes repeat */
    Off* spill;                        /* CPU copy (read back) */
    uint32_t spill_seq;
};
#define GI_N 64
static void send_viewport(void);
static void set_scissor(void);
static Gi gis[GI_N];
/* What a TMEM load may find each image by, packed (16 bytes an image instead of its 360-byte
 * record: every load looked through all the records, ~44 cache misses a load on the PSP): the
 * bytes of its drawn rows (live) or of the rows it had (idle), and, for one only filled so far,
 * the bytes of that fill. Rebuilt when any of those change (gr_dirty). */
static struct { uint32_t lo, hi, flo, fhi; } gr[GI_N];
static int gr_dirty = 1;
/* 64 KB regions of the RAM that one of those ranges (lo, hi or flo, fhi) reaches: a load from
 * anywhere else (most of them) skips the images one by one. */
#define GR_REG_N (RDRAM_SIZE >> 16)
static uint8_t gr_reg[GR_REG_N];
static inline uint32_t gr_r(uint32_t a) { return (a >> 16) < GR_REG_N ? a >> 16 : GR_REG_N - 1; }
static int n_gi, gi_disabled = -1, gt_replay;
static uint32_t gt_seq;
static int gt_live;                    /* records on: most loads find none and skip the 32 */
static uint32_t gi_seq;                /* draws into images so far (orders fills and draws) */
#define ZSCRATCH_W 384                 /* the depth buffer as a scratch image (the VS screen decodes a picture there) */
static uint32_t zfill_v = 0xFFFC;      /* the last value the depth buffer was filled with */
#define ZSCRATCH_H 240

static int gi_rowbytes(const Gi* g) { return (int)(g->width * g->bpp); }
static int gi_cur_idle(void) { return gi_cur->idle || gi_cur->nomem; }
static void gi_fill_px(Gi* g, int x0, int y0, int x1, int y1, uint32_t v);

/* The game's RAM rows [y0, y1) into the image's pixels (PSP formats: RGBA5551, or 8888 with the
 * 8-bit value in every channel and the alpha). */
static void gi_upload(Gi* g, int y0, int y1) {
    static uint32_t row[512];
    for (int y = y0; y < y1; y++) {
        uint32_t a = g->addr + (uint32_t)y * (uint32_t)gi_rowbytes(g);
        memset(row, 0, sizeof(row));
        for (int x = 0; x < g->w && a + (uint32_t)(x + 1) * g->bpp <= RDRAM_SIZE; x++) {
            if (g->bpp == 2) {
                uint32_t c = P16(a + (uint32_t)x * 2);
                ((uint16_t*)row)[x] = (uint16_t)(((c >> 11) & 31) | ((c >> 6) & 31) << 5 | ((c >> 1) & 31) << 10 | (c & 1) << 15);
            } else {
                uint32_t n = P8(a + (uint32_t)x) >> 4;
                ((uint16_t*)row)[x] = (uint16_t)(n * 0x1111u);
            }
        }
        gb_target_put(&g->t, y, y + 1, row);
    }
}

static uint32_t gi_band_sig(const Gi* g, int b) {
    uint32_t rb = (uint32_t)gi_rowbytes(g), y1 = (uint32_t)(b + 1) * 16;
    if (y1 > (uint32_t)g->sig_rows) y1 = (uint32_t)g->sig_rows;
    uint32_t lo = g->addr + (uint32_t)b * 16 * rb, hi = g->addr + y1 * rb;
    if (hi > RDRAM_SIZE) hi = RDRAM_SIZE;
    return lo < hi ? ram_sig(lo, hi) : 0;
}

/* 16 words spread over band b (checked every frame; the full hash every SC_FULL frames). */
static uint32_t gi_band_sample(const Gi* g, int b) {
    uint32_t rb = (uint32_t)gi_rowbytes(g), y1 = (uint32_t)(b + 1) * 16;
    if (y1 > (uint32_t)g->sig_rows) y1 = (uint32_t)g->sig_rows;
    uint32_t lo = g->addr + (uint32_t)b * 16 * rb, hi = g->addr + y1 * rb, h = 2166136261u;
    if (hi > RDRAM_SIZE) hi = RDRAM_SIZE;
    if (lo >= hi) return 0;
    for (uint32_t k = 0; k < 16; k++) {
        uint32_t a = lo + (uint32_t)(((uint64_t)(hi - lo) * (2 * k + 1)) / 32);
        h = (h ^ *(const uint32_t*)(const void*)(g_rdram + (a & ~3u))) * 16777619u;
    }
    return h;
}

static void off_clear(Off* o) {
    if (o->px && o->drawn) memset(o->drawn, 0, o->rows);
    o->lo = o->hi = 0; o->sig_ok = 0;
}
static void gi_release(Gi* g) {
    if (g->live) gb_target_free(&g->t);
    g->live = 0; gr_dirty = 1;
    if (g->spill) { off_clear(g->spill); g->spill_seq = 0; }
}

/* The game's RAM under the image as it is drawn: what later reads compare with (rows the CPU writes
 * after the draw are its own again, as on the console where the last writer wins). 16 words a band
 * now; the full hash at the first read in a later frame. Before, the baseline was taken at that
 * first read: what the CPU wrote between the draw and the read (the menu's pictures unpacked over
 * the pause's snapshot) was taken for the drawing, and those pictures came out as the snapshot. */
static void gi_rebase(Gi* g) {
    g->based = off_task;
    g->sig_rows = g->t.h;
    g->bfok = g->bram = 0;
    for (int b = 0; b < 16 && b * 16 < g->sig_rows; b++) { g->sigs[b] = gi_band_sample(g, b); g->bchk[b] = off_task; }
}

/* Bands [b0, b1) against the game's RAM (each once a frame): the ones the CPU wrote since the draw are
 * loaded from the RAM into VRAM and are the RAM's from then on (bram); the rest keep what was drawn. */
static void gi_band_check(Gi* g, int b0, int b1) {
    uint32_t rb = (uint32_t)gi_rowbytes(g);
    int y0 = -1, y1 = 0;
    for (int b = b0 < 0 ? 0 : b0; b < b1 && b < 16 && b * 16 < g->sig_rows; b++) {
        if (g->bchk[b] == off_task) continue;
        g->bchk[b] = off_task;
        uint32_t bit = 1u << b, ss = gi_band_sample(g, b), sg;
        if (ss == g->sigs[b]) {
            if (!(g->bfok & bit)) { g->sigb[b] = gi_band_sig(g, b); g->bfok |= bit; g->bfull[b] = off_task; continue; }
            if (off_task - g->bfull[b] < SC_FULL && !cpu_page_hit(g->addr + (uint32_t)b * 16 * rb, g->addr + (uint32_t)(b + 1) * 16 * rb)) continue;
            sg = gi_band_sig(g, b);
            g->bfull[b] = off_task;
            if (sg == g->sigb[b]) continue;
        } else sg = gi_band_sig(g, b);
        g->sigs[b] = ss; g->sigb[b] = sg; g->bfok |= bit; g->bfull[b] = off_task;
        g->bram |= bit;
        int r0 = b * 16, r1 = r0 + 16 > g->sig_rows ? g->sig_rows : r0 + 16;
        if (r1 > g->t.h) r1 = g->t.h;
        if (y0 < 0) { flush_batch(); gb_wait_gpu(); y0 = r0; }
        if (r0 < r1) gi_upload(g, r0, r1);
        if (g->spill && g->spill->px)                /* its CPU copy: those rows from the RAM too */
            for (int y = r0; y < r1 && y < (int)g->spill->rows; y++) g->spill->drawn[y] = 0;
        y1 = r1;
        st.gi_ram_rows += (uint32_t)(r1 - r0);
    }
    if (y0 >= 0)
        LOG_N(30, LV_INFO, LOG_GFX, "image 0x%06X: rows %d-%d (some) written by the game %u frames after the last draw: those rows from its RAM",
              (unsigned)g->addr, y0, y1, (unsigned)(off_task - g->drawn_task));
}

/* VRAM for rows 0 .. rows - 1 (powers of two); a bigger image gets the old rows copied over. */
static int gi_ensure(Gi* g, int rows) {
    int scratch = g->addr == zimg, cap = scratch ? ZSCRATCH_H : 256;
    if (scis_x1 <= (int)g->width && scis_y1 > rows) rows = scis_y1;   /* as tall as its scissor */
    if (scratch) rows = ZSCRATCH_H;                 /* all of it at once: loads read rows never drawn (its clear) */
    if (rows > cap) rows = cap;
    if (rows < 1) rows = 1;
    /* the depth buffer's memory: only its top left corner, as wide as the scissor asks (fire trails: 64) */
    int need_w = scratch ? ZSCRATCH_W : (int)g->width;
    if (need_w > 512) need_w = 512;
    if (g->live && rows <= g->t.h && need_w <= g->t.stride) return 1;
    if (g->nomem) return 0;
    if (g->live && rows < g->t.h) rows = g->t.h;
    int h = 8;
    while (h < rows) h <<= 1;
    int stride = (need_w + 63) & ~63;                /* the GE draws into rows of a multiple of 64 pixels */
    if (g->live && stride < g->t.stride) stride = g->t.stride;
    int psm = g->bpp == 2 ? GB_PSM_5551 : GB_PSM_4444;    /* 8-bit images (shadows): 4 bits are plenty */
    GbTarget nt;
    int ok = gb_target_new(&nt, stride, h, psm) == 0;
    while (!ok) {                                   /* the image used longest ago gives its VRAM back */
        Gi* old = NULL;
        for (int i = 0; i < n_gi; i++)
            if (&gis[i] != g && gis[i].live && off_task - gis[i].last > 60 && (!old || gis[i].last < old->last)) old = &gis[i];
        if (!old) break;
        LOGI(LOG_GFX, "image 0x%06X: unused for %u frames, its VRAM is given to 0x%06X", (unsigned)old->addr, (unsigned)(off_task - old->last), (unsigned)g->addr);
        if (old == bound_gi) { flush_batch(); gb_target_bind(NULL); bound_gi = NULL; }
        gi_release(old);
        flush_batch(); gb_wait_gpu();               /* its VRAM is given back once the GE is done with it */
        ok = gb_target_new(&nt, stride, h, psm) == 0;
    }
    if (!ok) {
        g->nomem = 1;
        LOG_N(10, LV_INFO, LOG_GFX, "image 0x%06X (%ux%d): no VRAM left (%u KB free), drawn by the CPU", (unsigned)g->addr, (unsigned)g->width, h,
              (unsigned)(gb_target_free_bytes() >> 10));
        return 0;
    }
    int keep = 0, keep_w = 0;
    if (g->live) {                                  /* rows drawn so far go along */
        static uint16_t row[512];
        flush_batch();
        gb_wait_gpu();
        keep = g->t.h; keep_w = g->w;
        for (int y = 0; y < keep; y++) {
            memset(row, 0, sizeof(row));
            memcpy(row, gb_target_row(&g->t, y), (size_t)g->t.stride * 2);
            gb_target_put(&nt, y, y + 1, row);
        }
        if (bound_gi == g) { gb_target_bind(NULL); bound_gi = NULL; }
        gb_target_free(&g->t);
    }
    g->t = nt; g->live = 1; gr_dirty = 1;
    g->w = (int)g->width < stride ? (int)g->width : stride;
    if (scratch) {                                  /* the depth buffer's memory: its last clear */
        if (keep_w < g->w) gi_fill_px(g, keep_w, 0, g->w, keep, zfill_v);
        gi_fill_px(g, 0, keep, g->w, h, zfill_v);
    } else gi_upload(g, keep, h);
    g->checked = off_task;
    if (!g->logged) {
        g->logged = 1;
        LOGI(LOG_GFX, "image 0x%06X (%ux%d, %u-bit): drawn by the GE in VRAM (%u KB left there)", (unsigned)g->addr, (unsigned)g->width, h,
             (unsigned)g->bpp * 8, (unsigned)(gb_target_free_bytes() >> 10));
    }
    return 1;
}

static Gi* gi_get(uint32_t addr, uint32_t width, uint32_t siz) {
#ifdef MT_HOST
    if (gi_disabled < 0) gi_disabled = getenv("MT_GE_IMAGES") && !strcmp(getenv("MT_GE_IMAGES"), "0");
#else
    gi_disabled = 0;
#endif
    if (gi_disabled) return NULL;
    uint32_t bpp = siz == 1 ? 1 : siz == 2 ? 2 : 0;
    /* up to 512 wide: since the screens are 16-bit, the transitions' snapshot of the screen (384 x
     * 224, 172 KB) fits in VRAM with the rest; when it does not, the CPU draws it (gi_ensure) */
    if (!bpp || (addr & 7) || !width || width > 512) return NULL;
    for (int i = 0; i < n_gi; i++)
        if (gis[i].addr == addr && gis[i].width == width && gis[i].bpp == bpp) return gis[i].nomem ? NULL : &gis[i];
    Gi* g = NULL;
    if (n_gi < GI_N) g = &gis[n_gi++];
    else for (int i = 0; i < GI_N; i++) if (!gis[i].live && (!g || gis[i].last < g->last)) g = &gis[i];
    if (!g) return NULL;
    memset(g, 0, sizeof(*g));
    g->addr = addr; g->width = width; g->bpp = bpp; g->last = off_task;
    gr_dirty = 1;
    return g;
}

/* The GE draws into g from here (NULL: the frame's picture). */
static void bind_to(Gi* g) {
    if (bound_gi == g) return;
    flush_batch();
    gb_target_bind(g ? &g->t : NULL);
    bound_gi = g;
    update_proj(); mp_dirty = 1;
    send_viewport(); set_scissor();
    state_dirty = 1;
}

/* Pixels [x0, x1) x [y0, y1) of g set to v (its own format: 16-bit N64 colour, or the 8-bit value). */
static void gi_fill_px(Gi* g, int x0, int y0, int x1, int y1, uint32_t v) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g->w) x1 = g->w;
    if (y1 > g->t.h) y1 = g->t.h;
    if (x0 >= x1 || y0 >= y1) return;
    if (y1 > g->dhi) { g->dhi = y1; gr_dirty = 1; }
    Gi* keep = bound_gi;
#ifdef MT_HOST
    if (trace_on) printf("      fill %06X/%d rows %d-%d cols %d-%d with %X\n", (unsigned)g->addr, g->bpp, y0, y1, x0, x1, (unsigned)v);
#endif
    bind_to(g);
    GbState s; memset(&s, 0, sizeof(s));
    s.alpha_write = 1;
    s.alpha_val = g->bpp == 2 ? ((v & 1) ? 0xFF : 0) : (int)(v & 0xFF);
    gb_state(&s);
    GbVertex q[2]; memset(q, 0, sizeof(q));
    q[0].x = (float)x0; q[0].y = (float)y0; q[1].x = (float)x1; q[1].y = (float)y1;
    q[0].color = q[1].color = (g->bpp == 2 ? c5551(v & 0xFFFF) : (v & 0xFF) * 0x010101u) | 0xFF000000u;
    flush_batch();
    gb_scissor(0, 0, g->w, g->t.h);
    gb_rect(q, 0);
    set_scissor();
    state_dirty = 1;
    bind_to(keep);
}

/* Another view of the same memory (the shadow's 8-bit image is cleared through a 16-bit view) was
 * filled with one repeated byte after g was last drawn: the same bytes here. */
static void gi_aliases(Gi* g) {
    uint32_t rb = (uint32_t)gi_rowbytes(g), lo = g->addr, hi = g->addr + (uint32_t)g->t.h * rb;
    for (int i = 0; i < n_gi; i++) {
        Gi* o = &gis[i];
        if (o == g || !o->fill_seq || o->fill_seq <= g->seq || o->fill_hi <= lo || o->fill_lo >= hi) continue;
        uint32_t a = o->fill_lo > lo ? o->fill_lo : lo, b = o->fill_hi < hi ? o->fill_hi : hi;
        int y0 = (int)((a - lo) / rb), y1 = (int)((b - lo + rb - 1) / rb);
        gi_fill_px(g, 0, y0, g->w, y1, g->bpp == 2 ? (uint32_t)o->fill_byte * 0x101u : o->fill_byte);
        st.gi_alias_fills++;
    }
}

/* A FILL-mode rectangle into g (before it is drawn: noted even when g itself is not drawn). */
static void gi_note_fill(Gi* g, int x0, int y0, int x1, int y1, uint32_t v) {
    uint32_t b0 = g->bpp == 2 ? (v >> 8) & 0xFF : v & 0xFF, b1 = v & 0xFF;
    if (x0 <= 0 && x1 >= (int)g->width && b0 == b1 && y1 > y0) {
        g->fill_seq = ++gi_seq; g->fill_byte = (uint8_t)b0; gr_dirty = 1;
        g->fill_lo = g->addr + (uint32_t)(y0 < 0 ? 0 : y0) * (uint32_t)gi_rowbytes(g);
        g->fill_hi = g->addr + (uint32_t)y1 * (uint32_t)gi_rowbytes(g);
    }
}

/* Before a draw into the colour image g: VRAM down to row `rows`, and the GE pointed at it. 0: the
 * draw is left out (no VRAM; drawn by the CPU from the next time). */
static struct { Gi* g; int rows, sx1, sy1, h, stride; uint32_t task; } gib;
static int gi_begin(Gi* g, int rows) {
    /* Triangle after triangle into the same image (a doubles match: ~1800 a frame into the shadows):
     * the image, its VRAM, the scissor and the task as at the last call, no other image drawn or
     * filled since (gi_seq). Only the order moves on, as below. */
    if (g == gib.g && rows == gib.rows && off_task == gib.task && scis_x1 == gib.sx1 && scis_y1 == gib.sy1 && bound_gi == g && g->seq == gi_seq &&
        g->live && !g->idle && !g->nomem && g->drawn_task == off_task && g->based == off_task && g->t.h == gib.h && g->t.stride == gib.stride &&
        g->sig_rows == g->t.h && g->dhi >= (rows < g->t.h ? rows : g->t.h)) {
        g->seq = ++gi_seq;
        return 1;
    }
    int rows_in = rows, sx1_in = scis_x1, sy1_in = scis_y1;
    if (g->nomem) return 0;
    if (g->drawn_task != off_task) {
        g->drawn_task = off_task;
        if (g->unread < 0xFFFF) g->unread++;
        if (!g->idle && g->unread >= IDLE_TASKS && g->addr != zimg) {
            g->idle = 1; gr_dirty = 1;
            LOGI(LOG_GFX, "image 0x%06X: drawn for %d frames and never read: not drawn until it is", (unsigned)g->addr, IDLE_TASKS);
            if (bound_gi == g) bind_to(NULL);
            g->rows_hint = g->t.h;
            gi_release(g);
        }
        if (g->spill) off_clear(g->spill);
    }
    if (g->idle) { st.off_idle_rects++; return 0; }
    if (!gi_ensure(g, rows)) return 0;
    if (g->based != off_task || g->sig_rows != g->t.h) gi_rebase(g);
    if (rows > g->t.h) rows = g->t.h;
    if (rows > g->dhi) { g->dhi = rows; gr_dirty = 1; }
    bind_to(g);
    if (g->seq != gi_seq) gi_aliases(g);
    g->seq = ++gi_seq;
    g->last = off_task;
    gib.g = g; gib.rows = rows_in; gib.sx1 = sx1_in; gib.sy1 = sy1_in; gib.task = off_task; gib.h = g->t.h; gib.stride = g->t.stride;
    return 1;
}

/* GE state for draws into the bound image: no depth; the alpha written as the N64 would store it
 * (16-bit: the coverage bit, set where drawn; 8-bit: the value, the colour's red). */
static void gi_state(GbState* s) {
    s->depth_test = s->depth_write = 0; s->depth_bias = 0;
    s->alpha_write = 1;
    if (bound_gi->bpp == 2) { s->alpha_val = 0xFF; return; }
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    s->alpha_val = (int)(ge_color(white) & 0xFF);
}


/* ---- TMEM loads from these images ---- */

#define GT_N 32                        /* TMEM regions loaded from them (a record goes when its TMEM is loaded again) */
static struct {
    int on, block;
    Gi* g;
    uint32_t lo, hi;                   /* TMEM bytes */
    int x0, y0;                        /* image pixel of the first texel */
    uint32_t a, n;                     /* the game bytes loaded */
    uint32_t line;                     /* TMEM words per texel row */
    uint32_t w0, w1, ti;               /* the load, to do it again on the CPU */
    uint32_t seq;
    Tile tile;
    __typeof__(timg) img;
} gt[GT_N];

/* The live image holding the game bytes [lo, hi) (checked against the game's RAM once per task:
 * memory the game has used for something else since is its RAM again). */
/* Cartridge DMAs into RAM (the game thread notes them; the renderer reads them). An image the GE
 * drew is no longer what the RAM holds once a DMA lands on it, even with the same bytes as before
 * (the transitions' snapshot is drawn over data the game then loads again): the image goes. */
#define DMA_N 64
static uint32_t dma_head, dma_tail, dma_lo[DMA_N], dma_hi[DMA_N];
void gfx_note_dma(uint32_t addr, uint32_t bytes) {
    uint32_t k = __atomic_load_n(&dma_head, __ATOMIC_RELAXED);
    dma_lo[k & (DMA_N - 1)] = addr & PMASK; dma_hi[k & (DMA_N - 1)] = (addr & PMASK) + bytes;
    __atomic_store_n(&dma_head, k + 1, __ATOMIC_RELEASE);
}
static void gi_dma_check(void) {
    uint32_t h = __atomic_load_n(&dma_head, __ATOMIC_ACQUIRE);
    if (h == dma_tail) return;
    if (h - dma_tail > DMA_N) {                      /* older ones lost: the RAM check still sees changed bytes */
        dma_tail = h - DMA_N;
        for (int i = 0; i < SC_N; i++) sc[i].d = 0;  /* every texture source hashed in full again */
        memset(sc_reg, 0, sizeof(sc_reg));
    }
    for (; dma_tail != h; dma_tail++) {
        uint32_t lo = dma_lo[dma_tail & (DMA_N - 1)], hi = dma_hi[dma_tail & (DMA_N - 1)];
        sc_dma(lo, hi);
        for (int i = 0; i < n_gi; i++) {
            Gi* g = &gis[i];
            if (!g->live || !g->dhi || g->addr == zimg || hi <= g->addr || lo >= g->addr + (uint32_t)g->dhi * (uint32_t)gi_rowbytes(g)) continue;
            /* the rows under it are the cartridge's data again (the rest keep what was drawn) */
            uint32_t rb = (uint32_t)gi_rowbytes(g);
            int r0 = lo > g->addr ? (int)((lo - g->addr) / rb) : 0, r1 = (int)((hi - g->addr + rb - 1) / rb);
            if (r1 > g->dhi) r1 = g->dhi;
            if (r1 > g->t.h) r1 = g->t.h;
            LOG_N(20, LV_INFO, LOG_GFX, "image 0x%06X: the game DMA'd data over rows %d-%d: those rows from its RAM", (unsigned)g->addr, r0, r1);
            flush_batch(); gb_wait_gpu();
            if (r0 < r1) gi_upload(g, r0, r1);
            for (int b = r0 / 16; b < 16 && b * 16 < r1; b++) {
                g->sigb[b] = gi_band_sig(g, b); g->sigs[b] = gi_band_sample(g, b); g->bfull[b] = off_task;
                g->bfok |= 1u << b; g->bram |= 1u << b;
                if (g->spill && g->spill->px)
                    for (int y = b * 16; y < (b + 1) * 16 && y < (int)g->spill->rows; y++) g->spill->drawn[y] = 0;
            }
            st.gi_dma_drops++;
        }
    }
}

static void gr_build(void) {
    for (int i = 0; i < n_gi; i++) {
        const Gi* g = &gis[i];
        uint32_t rb = (uint32_t)gi_rowbytes(g);
        gr[i].lo = gr[i].hi = gr[i].flo = gr[i].fhi = 0;
        if (g->live) { gr[i].lo = g->addr; gr[i].hi = g->addr + (uint32_t)g->dhi * rb; }
        else if (g->idle) { gr[i].lo = g->addr; gr[i].hi = g->addr + (uint32_t)g->rows_hint * rb; }
        if (!g->live && !g->used && g->fill_seq) { gr[i].flo = g->fill_lo; gr[i].fhi = g->fill_hi; }
    }
    memset(gr_reg, 0, sizeof(gr_reg));
    /* Both ranges (gi_src reads the fill range when no image is found). An empty one (an image not
     * drawn yet: lo == hi) still meets a load that runs over its first byte, so its region counts. */
    for (int i = 0; i < n_gi; i++) {
        if (gr[i].lo || gr[i].hi)
            for (uint32_t r = gr_r(gr[i].lo), r1 = gr_r(gr[i].hi > gr[i].lo ? gr[i].hi - 1 : gr[i].lo); r <= r1; r++) gr_reg[r] = 1;
        if (gr[i].flo || gr[i].fhi)
            for (uint32_t r = gr_r(gr[i].flo), r1 = gr_r(gr[i].fhi > gr[i].flo ? gr[i].fhi - 1 : gr[i].flo); r <= r1; r++) gr_reg[r] = 1;
    }
    gr_dirty = 0;
}
static Gi* gi_src(uint32_t lo, uint32_t hi) {
    lo &= PMASK; hi = lo + (hi - lo);
    gi_dma_check();
    if (gr_dirty) gr_build();
    if (lo < hi) {
        uint32_t r = gr_r(lo), r1 = gr_r(hi - 1);
        while (r <= r1 && !gr_reg[r]) r++;
        if (r > r1) return NULL;                     /* no image's range reaches it */
    }
    Gi* best = NULL;
    for (int i = 0; i < n_gi; i++) {
        if (hi <= gr[i].lo || lo >= gr[i].hi) continue;
        Gi* g = &gis[i];
        uint32_t rb = (uint32_t)gi_rowbytes(g);
        if (!g->live) {
            if (g->idle && hi > g->addr && lo < g->addr + (uint32_t)g->rows_hint * rb && !(!on_screen && gi_cur == g)) {
                g->idle = 0; g->unread = 0; gr_dirty = 1;
                LOGI(LOG_GFX, "image 0x%06X: read again: drawn again", (unsigned)g->addr);
            }
            continue;
        }
        if (hi <= g->addr || lo >= g->addr + (uint32_t)g->dhi * rb) continue;
        /* the depth buffer's memory read as another picture (the game keeps data there when it draws
         * no 3D): its RAM */
        if (g->addr == zimg && timg.width != g->width) continue;
        if (g->drawn_task != off_task) {
            /* Rows the game's CPU wrote since (it reuses the snapshot's memory for its data, or
             * writes part of it): those rows are its RAM again; the rows it left keep what was
             * drawn. Only the bands this load reads, each once a frame. */
            uint32_t end = g->addr + (uint32_t)g->dhi * rb;
            int b0 = (int)((lo > g->addr ? lo - g->addr : 0) / rb) / 16, b1 = (int)(((hi < end ? hi : end) - g->addr + rb - 1) / rb + 15) / 16;
            /* Only rows the CPU has written since the draw: the game's data, read from its RAM the
             * usual way (no checks against the image, no VRAM). */
            uint32_t want = (b1 >= 32 ? ~0u : (1u << b1) - 1) & ~((1u << b0) - 1);
            if (b0 < b1 && (g->bram & want) == want) { st.gi_ram_reads++; continue; }
            gi_band_check(g, b0, b1);
            /* Every band drawn written over by the CPU (the pause's snapshot after the match, under
             * the menu's pictures): the image goes, its memory is read the fast way again. Not while
             * a TMEM load still textures from its VRAM. */
            int nb = (g->dhi + 15) / 16;
            uint32_t all = nb >= 32 ? ~0u : (1u << nb) - 1;
            if (nb && (g->bram & all) == all && g->addr != zimg) {
                int busy = 0;
                for (int k = 0; k < GT_N && !busy && gt_live; k++) busy = gt[k].on && gt[k].g == g;
                if (!busy) {
                    LOGI(LOG_GFX, "image 0x%06X: the game wrote over all of it %u frames after the last draw: its RAM again, the VRAM freed",
                         (unsigned)g->addr, (unsigned)(off_task - g->drawn_task));
                    if (bound_gi == g) bind_to(NULL);
                    g->rows_hint = g->t.h;
                    gi_release(g);
                    st.gi_ram_again++;
                    continue;
                }
            }
        }
        if (!best || g->seq > best->seq) best = g;      /* views of the same memory: the one drawn last */
    }
    if (!best) {
        for (int i = 0; i < n_gi; i++)              /* a view only filled so far, read: drawn from now on */
            if (hi > gr[i].flo && lo < gr[i].fhi && !gis[i].live && !gis[i].used && gis[i].fill_seq) { gis[i].used = 1; gr_dirty = 1; }
        return NULL;
    }
    best->last = off_task;
    /* Read only by a draw into itself (the menus' 32x32 thumbnail of the screen is drawn over
     * itself, and only the game's CPU looks at the result): not a reader that keeps it drawn. */
    if (on_screen || gi_cur != best) best->unread = 0;
    if (!best->used) { best->used = 1; gr_dirty = 1; LOGI(LOG_GFX, "image 0x%06X drawn by the GE is used as a texture", (unsigned)best->addr); }
    return best;
}

/* The rows of the image a load reads [a, a + n), from VRAM into its CPU copy (an Off image), for a
 * load the CPU has to do. Only the rows drawn (past them the RAM is the image) whose bands the CPU
 * has not written since the draw (checked first: those are the RAM's). Before, every row of the
 * image was copied, the CPU's writes since the draw with them, and the copy stayed over memory the
 * game then used for other pictures: the menu after a match came out as the pause's snapshot, and
 * every later load there went the slow way. */
static void gi_spill(Gi* g, uint32_t a, uint32_t n) {
    if (!g->live) return;
    uint32_t rb = (uint32_t)gi_rowbytes(g);
    a &= PMASK;
    int y0 = a > g->addr ? (int)((a - g->addr) / rb) : 0, y1 = (int)((a + n - g->addr + rb - 1) / rb);
    if (y1 > g->dhi) y1 = g->dhi;
    if (y1 > g->t.h) y1 = g->t.h;
    if (y0 >= y1) return;
    gi_band_check(g, y0 / 16, (y1 + 15) / 16);
    int need = 0;
    Off* o = g->spill;
    if (o && g->spill_seq != g->seq) { off_clear(o); g->spill_seq = g->seq; }   /* drawn again since: that copy is old */
    for (int y = y0; y < y1 && !need; y++) need = !((g->bram >> (y / 16)) & 1) && !(o && o->px && y < (int)o->rows && o->drawn[y]);
    if (!need) return;
    if (!o && !(o = off_get(g->addr, g->width, g->bpp == 1 ? 1 : 2))) return;
    if (g->spill != o) { g->spill = o; off_clear(o); }
    g->spill_seq = g->seq;
    o->skip = 0;
    int sy0 = scis_y0, sy1 = scis_y1, sx1 = scis_x1;
    scis_x1 = (int)g->width + 1; scis_y1 = y1;          /* off_rows sizes the copy from the scissor */
    int ok = off_rows(o, y1);
    scis_y0 = sy0; scis_y1 = sy1; scis_x1 = sx1;
    if (!ok) return;
    flush_batch();
    gb_wait_gpu();
    int r0 = -1, r1 = 0, rows = 0;
    for (int y = y0; y < y1 && y < (int)o->rows; y++) {
        if (((g->bram >> (y / 16)) & 1) || o->drawn[y]) continue;
        const uint8_t* src = gb_target_row(&g->t, y);
        uint8_t* row = o->px + (uint32_t)y * rb;
        for (int x = 0; x < g->w; x++) {
            if (g->bpp == 2) {
                uint32_t c = ((const uint16_t*)src)[x];
                *(uint16_t*)(row + (((uint32_t)x * 2) ^ 2)) = (uint16_t)((c & 31) << 11 | ((c >> 5) & 31) << 6 | ((c >> 10) & 31) << 1 | (c >> 15));
            } else {
                row[(uint32_t)x ^ 3] = (uint8_t)((((const uint16_t*)src)[x] & 15) * 17);
            }
        }
        o->drawn[y] = 1;
        if (r0 < 0) r0 = y;
        r1 = y + 1;
        rows++;
    }
    if (r0 < 0) return;
    uint32_t lo = o->addr + (uint32_t)r0 * rb, hi = o->addr + (uint32_t)r1 * rb;
    if (o->lo >= o->hi) { o->lo = lo; o->hi = hi; }
    else { if (lo < o->lo) o->lo = lo; if (hi > o->hi) o->hi = hi; }
    if (o->lo < off_lo) off_lo = o->lo;
    if (o->hi > off_hi) off_hi = o->hi;
    o->mseq = ++off_mseq;
    o->sig = ram_sig(o->lo, o->hi); o->sig_ok = 1; o->checked = off_task;   /* the RAM as of now: later writes drop the copy */
    st.gi_spills++;
    st.gi_spill_rows += (uint32_t)rows;
}

static void load_block(uint32_t w0, uint32_t w1);
static void load_tile(uint32_t w0, uint32_t w1);
/* The CPU needs record k's texels in TMEM: the image is read back and the load done again. */
static void gt_fill(int k) {
    if (!gt[k].on) return;
    gt[k].on = 0; gt_live--;
    LOG_N(10, LV_INFO, LOG_GFX, "image 0x%06X drawn by the GE: read back for the CPU (drawing into 0x%06X %u wide, on screen %d, %s)", (unsigned)gt[k].g->addr,
          (unsigned)cimg.addr, (unsigned)cimg.width, on_screen, off_img ? "an image the CPU draws" : "no CPU image");
    gi_spill(gt[k].g, gt[k].a, gt[k].n);
    Tile keep = tiles[gt[k].ti];
    __typeof__(timg) keep_img = timg;
    tiles[gt[k].ti] = gt[k].tile; timg = gt[k].img;
    gt_replay = 1;
    if (gt[k].block) load_block(gt[k].w0, gt[k].w1); else load_tile(gt[k].w0, gt[k].w1);
    gt_replay = 0;
    tiles[gt[k].ti] = keep; timg = keep_img;
}
/* The CPU is about to read TMEM [lo, hi): records there become texels. */
static void gt_fill_range(uint32_t lo, uint32_t hi) {
    if (!gt_live) return;
    for (int k = 0; k < GT_N; k++) if (gt[k].on && lo < gt[k].hi && hi > gt[k].lo) gt_fill(k);
}
/* TMEM [lo, hi) is about to be loaded: a record whose first texels go is over (the game loads a
 * texture before it draws with it); one loaded over at its end keeps its start. No read-back. */
static void gt_written(uint32_t lo, uint32_t hi) {
    if (gt_replay || !gt_live) return;
    for (int k = 0; k < GT_N; k++) {
        if (!gt[k].on || hi <= gt[k].lo || lo >= gt[k].hi) continue;
        if (lo <= gt[k].lo) { gt[k].on = 0; gt_live--; }
        else gt[k].hi = lo;
    }
}
/* A load from an image the GE draws: noted, not copied. 0: not one (or done on the CPU from its
 * read-back copy). cols: texels per row (tile loads); block loads must start a row and fill TMEM
 * lines as the image's rows (dxt). */
static int gt_load(int block, uint32_t w0, uint32_t w1, uint32_t src, uint32_t bytes, uint32_t lo, uint32_t hi, uint32_t cols, uint32_t line) {
    if (gt_replay || sl_replay) return 0;
    Gi* g = gi_src(src, src + bytes);
    if (!g) return 0;
    uint32_t rb = (uint32_t)gi_rowbytes(g), a = src & PMASK, end = g->addr + (uint32_t)g->t.h * rb;
    if (a < g->addr) return 0;                       /* starts before it (a null texture at 0 reaching the depth buffer): RAM */
    uint32_t off = a - g->addr, x0 = (off % rb) / g->bpp, y0 = off / rb;
    int fits = a >= g->addr && a + bytes <= end && hi - lo <= 4096 && !(off % g->bpp);
    if (block) {
        uint32_t lw = rb / 8, dxt = w1 & 0xFFF;
        fits = fits && !(rb & 7) && x0 == 0 && lw && dxt == (2048 + lw - 1) / lw;
        line = lw;
    } else {
        fits = fits && timg.width == g->width && timg.siz == (g->bpp == 2 ? 2u : 1u) && x0 + cols <= (uint32_t)g->w;
    }
    /* Read as another picture (CI8 96 wide out of the 384-wide 16-bit snapshot: the game's data, written
     * again by the CPU over the memory the RDP drew in): the RAM is what the game means. */
    if (!fits && !block && (timg.width != g->width || timg.siz != (g->bpp == 2 ? 2u : 1u))) { st.gi_ram_reads++; return 0; }
    if (!fits) {
        LOG_N(20, LV_INFO, LOG_GFX, "image 0x%06X drawn by the GE: read back by the CPU (load %s of 0x%06X, %u bytes, as %u wide size %u, at x %u y %u, %u texels a row)",
              (unsigned)g->addr, block ? "block" : "tile", (unsigned)a, (unsigned)bytes, (unsigned)timg.width, (unsigned)timg.siz, (unsigned)x0, (unsigned)y0, (unsigned)cols);
        gi_spill(g, a, bytes);
        return 0;
    }
    int k = -1;
    for (int i = 0; i < GT_N && k < 0; i++) if (!gt[i].on) k = i;
    if (k < 0) {                                     /* all in use: the oldest is done on the CPU */
        k = 0;
        for (int i = 1; i < GT_N; i++) if (gt[i].seq < gt[k].seq) k = i;
        LOG_N(5, LV_INFO, LOG_GFX, "more than %d TMEM loads from images the GE draws at once: one read back", GT_N);
        gt_fill(k);
    }
    gt[k].seq = ++gt_seq;
    gt[k].on = 1; gt_live++; gt[k].block = block; gt[k].g = g; gt[k].lo = lo; gt[k].hi = hi;
    gt[k].x0 = (int)x0; gt[k].y0 = (int)y0; gt[k].line = line; gt[k].a = a; gt[k].n = bytes;
    gt[k].w0 = w0; gt[k].w1 = w1; gt[k].ti = (w1 >> 24) & 7; gt[k].tile = tiles[gt[k].ti]; gt[k].img = timg;
    tmem_mark(lo, hi, 1);
    tmem_gen++;
    st.gi_loads++;
    return 1;
}

/* A tile over TMEM loaded from an image the GE draws: its texture is the VRAM image (1), when the
 * GE can read the image as the tile's format; else the texels go to TMEM for the CPU (0). */
static int gt_texture(const Tile* t, int w, int h, int clamp_s, int clamp_t, int for_rect, TexUse* u) {
    if (!gt_live) return 0;
    uint32_t lo = t->tmem * 8, n = t->line * 8 * (uint32_t)h;
    if (!n) n = 8;
    for (int k = 0; k < GT_N; k++) {
        if (!gt[k].on || lo >= gt[k].hi || lo + n <= gt[k].lo) continue;
        const Gi* g = gt[k].g;
        int fmt_ok = g->bpp == 2 ? (t->fmt == 0 && t->siz == 2) : (t->fmt == 4 && t->siz == 1);
        if (!g->live || lo != gt[k].lo || t->line != gt[k].line || !fmt_ok) {
            LOG_N(20, LV_INFO, LOG_GFX, "image 0x%06X drawn by the GE: read back by the CPU (tile format %u/%u, line %u, TMEM %u; loaded at %u, line %u)",
                  (unsigned)g->addr, (unsigned)t->fmt, (unsigned)t->siz, (unsigned)t->line, (unsigned)lo, (unsigned)gt[k].lo, (unsigned)gt[k].line);
            gt_fill(k);
            continue;
        }
        int W = npow2(g->t.stride), H = g->t.h, x0 = gt[k].x0, y0 = gt[k].y0, bpp = g->t.psm == GB_PSM_8888 ? 4 : 2;
        /* The N64 repeats inside the tile: so does the GE when the tile starts at the image's corner.
         * Mirrors are clamped (the shadows stay inside theirs). */
        int ws = !clamp_s && !(t->cms & 1) && x0 == 0 && t->masks && (1 << t->masks) <= W;
        int wt = !clamp_t && !(t->cmt & 1) && y0 == 0 && t->maskt && (1 << t->maskt) <= H;
        /* the GE wants 16-byte aligned textures: from the 8th pixel at or left of the first, moved by the rest */
        int ax = x0 & ~7, dx = x0 - ax;
        u->px = (const uint8_t*)g->t.px + (size_t)((y0 * g->t.stride + ax) * bpp);
        u->tbw = g->t.stride; u->psm = g->t.psm; u->scr = 0;
        u->w = ws ? 1 << t->masks : W; u->h = wt ? 1 << t->maskt : H;
        u->dec_w = w; u->dec_h = h;
        u->wrap_s = ws; u->wrap_t = wt;
        float fs = t->shifts == 0 ? 1.0f : t->shifts <= 10 ? 1.0f / (float)(1 << t->shifts) : (float)(1 << (16 - t->shifts));
        float ft = t->shiftt == 0 ? 1.0f : t->shiftt <= 10 ? 1.0f / (float)(1 << t->shiftt) : (float)(1 << (16 - t->shiftt));
        int lin = ((om_h >> 12) & 3) == 2 && CYCLE_TYPE() != CYC_COPY;
        float half = lin && !for_rect ? 0.5f : 0.0f;
        u->su = fs / (float)u->w; u->sv = ft / (float)u->h;
        u->ou = (-(float)t->uls * 0.25f + half + (float)dx) / (float)u->w;
        u->ov = (-(float)t->ult * 0.25f + half) / (float)u->h;
        /* Mirrored, with the tile's origin an odd number of periods away (the players' shadows:
         * the silhouette flipped onto the floor): coordinates 0 .. the period read it backwards,
         * texel = period - 1 - c. The GE has no mirror: its coordinate runs backwards instead. */
        int ps = 1 << t->masks, pt = 1 << t->maskt, os = (int)(t->uls >> 2), ot = (int)(t->ult >> 2);
        if ((t->cms & 1) && t->masks && x0 == 0 && ps <= W && !(os & (ps - 1)) && ((os / ps) & 1)) {
            u->su = -fs / (float)u->w; u->ou = ((float)ps - half) / (float)u->w; st.gi_mirror++;
        }
        if ((t->cmt & 1) && t->maskt && y0 == 0 && pt <= H && !(ot & (pt - 1)) && ((ot / pt) & 1)) {
            u->sv = -ft / (float)u->h; u->ov = ((float)pt - half) / (float)u->h; st.gi_mirror++;
        }
        st.gi_tex++;
        return 1;
    }
    return 0;
}

/* A texel coordinate inside the tile: clamp, then mirror and mask, as the RDP does. */
static uint32_t tile_coord(const Tile* t, int c, int s_axis) {
    uint32_t cm = s_axis ? t->cms : t->cmt, mask = s_axis ? t->masks : t->maskt;
    int size = s_axis ? (int)((t->lrs - t->uls) >> 2) + 1 : (int)((t->lrt - t->ult) >> 2) + 1;
    if ((cm & 2) || !mask) { if (c > size - 1) c = size - 1; if (c < 0) c = 0; }
    if (mask) { if ((cm & 1) && ((c >> mask) & 1)) c = ~c; c &= (1 << mask) - 1; }
    return (uint32_t)c;
}

/* The colour combiner for one pixel (0..255 values), both cycles, as the RDP computes it. */
/* t0b, t1b: what TEXEL0 and TEXEL1 read in the second cycle */
static void cc_pixel_x(uint32_t t0, uint32_t t1, uint32_t t0b, uint32_t t1b, const uint8_t sh[4], int two, uint8_t out[4]) {
    int T0[4] = { (int)(t0 & 255), (int)(t0 >> 8 & 255), (int)(t0 >> 16 & 255), (int)(t0 >> 24) };
    int T1[4] = { (int)(t1 & 255), (int)(t1 >> 8 & 255), (int)(t1 >> 16 & 255), (int)(t1 >> 24) };
    int C[4] = { 0, 0, 0, 0 };
    for (int cyc = 0; cyc < (two ? 2 : 1); cyc++) {
        if (cyc == 1) {
            for (int i = 0; i < 4; i++) { T0[i] = (int)(t0b >> (8 * i) & 255); T1[i] = (int)(t1b >> (8 * i) & 255); }
        }
        uint32_t a, b, c, d, aa, ab, ac, ad;
        if (cyc == 0) {
            a = (cc_hi >> 20) & 0xF; c = (cc_hi >> 15) & 0x1F; b = (cc_lo >> 28) & 0xF; d = (cc_lo >> 15) & 7;
            aa = (cc_hi >> 12) & 7; ac = (cc_hi >> 9) & 7; ab = (cc_lo >> 12) & 7; ad = (cc_lo >> 9) & 7;
        } else {
            a = (cc_hi >> 5) & 0xF; c = cc_hi & 0x1F; b = (cc_lo >> 24) & 0xF; d = (cc_lo >> 6) & 7;
            aa = (cc_lo >> 21) & 7; ac = (cc_lo >> 18) & 7; ab = (cc_lo >> 3) & 7; ad = cc_lo & 7;
        }
        int R[4];
        for (int i = 0; i < 4; i++) {
            int al = i == 3;
            uint32_t sa = al ? aa : a, sb = al ? ab : b, sc = al ? ac : c, sd = al ? ad : d;
            int va, vb, vc, vd;
            /* A, B and D: combined, texel 0, texel 1, prim, shade, env, then one / zero */
            #define SRC(code, one) ((code) == 0 ? C[i] : (code) == 1 ? T0[i] : (code) == 2 ? T1[i] : (code) == 3 ? prim_rgba[i] : \
                                    (code) == 4 ? sh[i] : (code) == 5 ? env_rgba[i] : (code) == 6 ? (one) : 0)
            va = al ? SRC(sa, 255) : sa == 7 ? 128 : SRC(sa, 255);      /* colour A 7: noise */
            vb = al ? SRC(sb, 255) : SRC(sb, 0);                        /* colour B 6, 7: key centre, K4 */
            vd = SRC(sd, 255);
            if (!al && sc >= 7) {
                switch (sc) {
                case 7: vc = C[3]; break;
                case 8: vc = T0[3]; break;
                case 9: vc = T1[3]; break;
                case 10: vc = prim_rgba[3]; break;
                case 11: vc = sh[3]; break;
                case 12: vc = env_rgba[3]; break;
                case 14: vc = prim_lod; break;
                default: vc = 0; break;
                }
            } else if (al) {
                vc = sc == 0 ? 0 : sc == 6 ? prim_lod : sc == 7 ? 0 : SRC(sc, 0);
            } else {
                vc = SRC(sc, 0);                                        /* colour C 6: key scale */
            }
            #undef SRC
            int p = (va - vb) * vc;                                     /* C is a fraction of 255 */
            int v = (p >= 0 ? (p + 127) / 255 : -((127 - p) / 255)) + vd;
            R[i] = v < 0 ? 0 : v > 255 ? 255 : v;
        }
        memcpy(C, R, sizeof(C));
    }
    for (int i = 0; i < 4; i++) out[i] = (uint8_t)C[i];
}
static void cc_pixel(uint32_t t0, uint32_t t1, const uint8_t sh[4], int two, uint8_t out[4]) {
    cc_pixel_x(t0, t1, t0, t1, sh, two, out);
}

/* The texels the combiner reads (bit 0: TEXEL0, bit 1: TEXEL1), in its first or both cycles. */
static int cc_texels(int two) {
    int m = 0;
    for (int cyc = 0; cyc < (two ? 2 : 1); cyc++) {
        uint32_t a, b, c, d, aa, ab, ac, ad;
        if (cyc == 0) {
            a = (cc_hi >> 20) & 0xF; c = (cc_hi >> 15) & 0x1F; b = (cc_lo >> 28) & 0xF; d = (cc_lo >> 15) & 7;
            aa = (cc_hi >> 12) & 7; ac = (cc_hi >> 9) & 7; ab = (cc_lo >> 12) & 7; ad = (cc_lo >> 9) & 7;
        } else {
            a = (cc_hi >> 5) & 0xF; c = cc_hi & 0x1F; b = (cc_lo >> 24) & 0xF; d = (cc_lo >> 6) & 7;
            aa = (cc_lo >> 21) & 7; ac = (cc_lo >> 18) & 7; ab = (cc_lo >> 3) & 7; ad = cc_lo & 7;
        }
        uint32_t v[7] = { a, b, d, aa, ab, ac, ad };
        for (int i = 0; i < 7; i++) m |= v[i] == 1 ? 1 : v[i] == 2 ? 2 : 0;
        m |= c == 1 || c == 8 ? 1 : c == 2 || c == 9 ? 2 : 0;
    }
    return m;
}
/* The combiner's results within one rectangle (its inputs other than the texels are fixed there),
 * by texel pair: glows and labels reuse a few colours over many pixels. */
#define CM_N 256
static uint32_t cm_t0[CM_N], cm_t1[CM_N], cm_out[CM_N], cm_gen[CM_N], cm_cur;

static inline uint32_t to5551(uint32_t c, uint32_t abit) {
    return ((c & 0xF8) << 8) | ((c >> 5) & 0x7C0) | ((c >> 18) & 0x3E) | abit;
}

/* A rectangle into the image (fill, copy, or one or two cycles with the combiner and blender). */
static void gt_fill_range(uint32_t lo, uint32_t hi);
static void off_rect(Off* o, float x0, float y0, float x1, float y1, int tile, float s0, float t0, float dsdx, float dtdy, int flip, int textured) {
    if (o->skip || o->bpp == 1) { st.offscreen++; return; }
    if (textured) gt_fill_range(tiles[tile & 7].tmem * 8, 4096);   /* the CPU reads TMEM from the tile on */
    /* An image drawn every frame that nothing reads (a 32x32 sample of the screen during matches:
     * 129 rectangles and a wait for the GE per frame) stops being drawn until something reads it. */
    if (o->drawn_task != off_task) {
        o->drawn_task = off_task;
        if (o->unread < 0xFFFF) o->unread++;
        if (!o->idle && o->unread >= IDLE_TASKS) {
            o->idle = 1;
            LOGI(LOG_GFX, "image 0x%06X: drawn for %d frames and never read: not drawn until it is", (unsigned)o->addr, IDLE_TASKS);
        }
    }
    if (o->idle) { st.off_idle_rects++; return; }
    if (textured) tmem_sync_all();      /* (not for one left out: its loads stay only recorded) */
    /* The depth buffer's memory doubles as a scratch image for small pictures (the Bowser Stage's
     * glows): those are drawn, its clears are not (the GE keeps the real depth). */
    int scratch = o->addr == zimg;
    if (scratch && (x1 - x0) * (y1 - y0) > 128.0f * 128.0f) return;
    if (textured && tmem_from_screen) {
        if (!scratch) off_skip(o, "the game copies the screen into it");
        st.offscreen++;
        return;
    }
    int xs = (int)ceilf(x0), xe = (int)ceilf(x1), ys = (int)ceilf(y0), ye = (int)ceilf(y1);
    if (xs < scis_x0) xs = scis_x0;
    if (ys < scis_y0) ys = scis_y0;
    if (xe > scis_x1) xe = scis_x1;
    if (ye > scis_y1) ye = scis_y1;
    if (xs < 0) xs = 0;
    if (ys < 0) ys = 0;
    if (xe > (int)o->width) xe = (int)o->width;
    if (xs >= xe || ys >= ye) return;
    if (!off_rows(o, ye)) { st.offscreen++; return; }
    if (ye > (int)o->rows) ye = (int)o->rows;
    if (ys >= ye) return;
    PHASE(GPH_OFF);
    int cyc = CYCLE_TYPE();
    const Tile* t = &tiles[tile & 7];
    const Tile* t1 = &tiles[(tile + 1) & 7];
    int blend = 0, atest = 0, aref = 0;
    if (cyc < CYC_COPY) blender(&blend, &atest, &aref);
    else if (cyc == CYC_COPY) { atest = (om_l & 3) != 0; aref = 0; }
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    float us = (float)t->uls * 0.25f, vs = (float)t->ult * 0.25f;
    if (cyc == CYC_FILL) {
        for (int y = ys; y < ye; y++) {
            uint8_t* row = o->px + (uint32_t)y * o->width * o->bpp;
            for (int x = xs; x < xe; x++) {
                if (o->bpp == 2) *(uint16_t*)(row + (((uint32_t)x * 2) ^ 2)) = (uint16_t)((x & 1) ? fill_color : fill_color >> 16);
                else *(uint32_t*)(row + (uint32_t)x * 4) = fill_color;
            }
        }
        goto done;
    }
    /* texels only where the combiner reads them; the results by texel pair (see cm_out) */
    int uses = !textured ? 0 : cyc == CYC_COPY ? 1 : cc_texels(cyc == CYC_2);
    cm_cur++;
    for (int y = ys; y < ye; y++) {
        uint8_t* row = o->px + (uint32_t)y * o->width * o->bpp;
        uint32_t ty0 = 0, ty1 = 0;
        if (uses && !flip) {                         /* the row's texel line, once */
            int iv = (int)floorf(t0 + ((float)y - y0) * dtdy - vs);
            ty0 = tile_coord(t, iv, 0); ty1 = tile_coord(t1, iv, 0);
        }
        for (int x = xs; x < xe; x++) {
            uint32_t off = (uint32_t)x * o->bpp, c, abit = 1;
            uint32_t tx0 = 0, tx1 = 0;
            if (uses) {
                float fx = (float)x - x0, fy = (float)y - y0;
                int iu = (int)floorf(s0 + (flip ? fy : fx) * dsdx - us);
                if (flip) {
                    int iv = (int)floorf(t0 + fx * dtdy - vs);
                    ty0 = tile_coord(t, iv, 0); ty1 = tile_coord(t1, iv, 0);
                }
                if (uses & 1) tx0 = texel(t, tile_coord(t, iu, 1), ty0);
                if (uses & 2) tx1 = texel(t1, tile_coord(t1, iu, 1), ty1);
            }
            if (cyc == CYC_COPY) {
                c = tx0;
                if (atest && !(c >> 24)) continue;
                abit = (c >> 24) ? 1 : 0;
            } else {
                uint8_t px[4];
                uint32_t h = ((tx0 * 0x9E3779B1u) ^ (tx1 * 0x85EBCA77u)) >> 24;
                if (cm_gen[h] == cm_cur && cm_t0[h] == tx0 && cm_t1[h] == tx1) memcpy(px, &cm_out[h], 4);
                else {
                    cc_pixel(tx0, tx1, white, cyc == CYC_2, px);
                    cm_gen[h] = cm_cur; cm_t0[h] = tx0; cm_t1[h] = tx1; memcpy(&cm_out[h], px, 4);
                }
                if (atest && px[3] <= aref) continue;
                if (blend) {
                    uint32_t d = o->bpp == 2 ? c5551(*(uint16_t*)(row + (off ^ 2))) : 0;
                    if (o->bpp == 4) { uint32_t w = *(uint32_t*)(row + off); d = rgba(w >> 24, (w >> 16) & 255, (w >> 8) & 255, w & 255); }
                    uint32_t a = px[3];
                    for (int i = 0; i < 3; i++) px[i] = (uint8_t)((px[i] * a + ((d >> (8 * i)) & 255) * (255 - a) + 127) / 255);
                }
                c = rgba(px[0], px[1], px[2], 255);
            }
            if (o->bpp == 2) *(uint16_t*)(row + (off ^ 2)) = (uint16_t)to5551(c, abit);
            else *(uint32_t*)(row + off) = (c & 255) << 24 | ((c >> 8) & 255) << 16 | ((c >> 16) & 255) << 8 | (c >> 24);
        }
    }
done:
    off_mark(o, ys, ye);
    st.off_rects++;
    st.off_px += (uint32_t)((xe - xs) * (ye - ys));
    PHASE_END();
}

/* ---------- the screen under a rectangle ---------- */

/* Glows and sparkles copy the screen they are about to cover into TMEM (the RDP cannot read the
 * screen while it combines) and mix it in the second cycle, where TEXEL0 reads tile + 1. Our
 * screen is not in RAM: such a rectangle is drawn with the GE's blending, which reads the screen
 * itself, and the combiner's first cycle as the source. */
static struct { int valid, x0, y0; uint32_t lo, hi, line; } under;

static void under_load(uint32_t lo, uint32_t hi, const Tile* t, uint32_t x0, uint32_t y0) {
    if (under.valid && lo < under.hi && hi > under.lo) under.valid = 0;
    if (t && (on_screen || gi_cur) && timg.addr == cimg.addr && timg.width == cimg.width && timg.siz == cimg.siz) {
        under.valid = 1; under.lo = lo; under.hi = hi; under.line = t->line; under.x0 = (int)x0; under.y0 = (int)y0;
    }
}
/* A block load of whole rows of the image being drawn (the GE draws it): the same, rows of line words. */
static void under_block(uint32_t lo, uint32_t hi, uint32_t src, uint32_t dxt) {
    uint32_t rb = cimg.width * (cimg.siz == 1 ? 1u : cimg.siz == 2 ? 2u : 4u), off = (src & PMASK) - cimg.addr;
    if (on_screen || !gi_cur || timg.addr != cimg.addr || (rb & 7) || off % rb || dxt != (2048 + rb / 8 - 1) / (rb / 8)) return;
    under.valid = 1; under.lo = lo; under.hi = hi; under.line = rb / 8; under.x0 = 0; under.y0 = (int)(off / rb);
}

/* Tile + 1 holds the screen right under the rectangle, texel for pixel. */
static int under_aligned(int tile, float x0, float y0, float s0, float t0, float dsdx, float dtdy, int flip) {
    const Tile* t = &tiles[tile & 7], *u = &tiles[(tile + 1) & 7];
    if (!under.valid || flip || fabsf(dsdx - 1) > 0.01f || fabsf(dtdy - 1) > 0.01f) return 0;
    if (u->tmem * 8 != under.lo || u->line != under.line) return 0;
    if (t->tmem * 8 >= under.lo && t->tmem * 8 < under.hi) return 0;
    float sx = (float)under.x0 + s0 - (float)u->uls * 0.25f, sy = (float)under.y0 + t0 - (float)u->ult * 0.25f;
    return fabsf(sx - x0) < 1.01f && fabsf(sy - y0) < 1.01f;
}

/* Which GE blending gives the combiner's result from its first cycle (the source) and the screen,
 * tried on a few colours; 0 when none does. */
static int under_mode(void) {
    static const uint32_t probe[5] = { 0xFFC87828u, 0x800A3CE6u, 0xFF000000u, 0x00FFFFFFu, 0xC0408040u };
    static const uint32_t dst[3] = { 0, 0xFF808080u, 0xFFFFFFFFu };
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    int ok_alpha = 1, ok_screen = 1, ok_add = 1, ok_mul = 1;
    for (int p = 0; p < 5; p++) {
        uint8_t src[4], chk[4];
        cc_pixel_x(probe[p], 0, 0, 0, white, 0, src);
        cc_pixel_x(probe[p], 0xFFFFFFFFu, 0, 0, white, 0, chk);
        if (memcmp(src, chk, 4) != 0) return 0;            /* the first cycle reads the screen too */
        for (int k = 0; k < 3; k++) {
            uint8_t o[4];
            cc_pixel_x(probe[p], dst[k], dst[k], probe[p], white, 1, o);
            int D = (int)(dst[k] & 255), A = src[3];
            for (int i = 0; i < 3; i++) {
                int S = src[i], O = o[i];
                int ps = S + D * (255 - S) / 255, pa = S + D > 255 ? 255 : S + D, pl = (S * A + D * (255 - A)) / 255, pm = S * D / 255;
                if (abs(O - ps) > 3) ok_screen = 0;
                if (abs(O - pa) > 3) ok_add = 0;
                if (abs(O - pl) > 3) ok_alpha = 0;
                if (abs(O - pm) > 3) ok_mul = 0;
            }
        }
    }
    return ok_screen ? GB_BLEND_SCREEN : ok_add ? GB_BLEND_ADD : ok_alpha ? GB_BLEND_ALPHA : ok_mul ? GB_BLEND_MUL : 0;
}

/* The picture under the rectangle (TEXEL1 in the first cycle, TEXEL0 in the second) enters the
 * result linearly: out = S + under * K, K a constant colour (the boot logo's sheen: prim, env and
 * an alpha). Drawn as S (the combiner with the picture read as zero) and the GE's fixed-factor
 * blending, checked on probes. */
static int under_mode_fix(uint32_t* nhi, uint32_t* nlo, uint32_t* fix) {
    uint32_t hi = cc_hi, lo = cc_lo;
    int two = CYCLE_TYPE() == CYC_2;
    #define UF(v, sh, m, code, zero) do { if ((((v) >> (sh)) & (m)) == (code)) (v) = ((v) & ~((uint32_t)(m) << (sh))) | (uint32_t)(zero) << (sh); } while (0)
    #define UC(v, sh, m, code) (((v) >> (sh) & (m)) == (code))
    if (UC(hi, 15, 31, 2) || UC(hi, 15, 31, 9) || UC(hi, 9, 7, 2)) return 0;           /* multiplies by it */
    UF(hi, 20, 15, 2, 15); UF(lo, 28, 15, 2, 15); UF(lo, 15, 7, 2, 7);
    UF(hi, 12, 7, 2, 7); UF(lo, 12, 7, 2, 7); UF(lo, 9, 7, 2, 7);
    if (two) {
        if (UC(hi, 0, 31, 1) || UC(hi, 0, 31, 8) || UC(lo, 18, 7, 1)) return 0;
        UF(hi, 5, 15, 1, 15); UF(lo, 24, 15, 1, 15); UF(lo, 6, 7, 1, 7);
        UF(lo, 21, 7, 1, 7); UF(lo, 3, 7, 1, 7); UF(lo, 0, 7, 1, 7);
    }
    #undef UF
    #undef UC
    static const uint32_t probe[4] = { 0xFFC87828u, 0x800A3CE6u, 0x40FFFFFFu, 0xC0408040u };
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    uint32_t keep_hi = cc_hi, keep_lo = cc_lo;
    int ok = 1, K[3] = { -1, -1, -1 };
    for (int p = 0; p < 4 && ok; p++) {
        uint8_t o0[4], o1[4], om[4], sx[4], sy[4];
        cc_hi = keep_hi; cc_lo = keep_lo;
        cc_pixel_x(probe[p], 0xFF000000u, 0xFF000000u, 0, white, two, o0);
        cc_pixel_x(probe[p], 0xFFFFFFFFu, 0xFFFFFFFFu, 0, white, two, o1);
        cc_pixel_x(probe[p], 0xFF808080u, 0xFF808080u, 0, white, two, om);
        cc_hi = hi; cc_lo = lo;
        cc_pixel_x(probe[p], 0x12345678u, 0x9ABCDEF0u, 0, white, two, sx);
        cc_pixel_x(probe[p], 0xFFFFFFFFu, 0, 0x55555555u, white, two, sy);
        if (memcmp(sx, sy, 4)) ok = 0;
        for (int i = 0; i < 3 && ok; i++) {
            int k = o1[i] - o0[i];
            if (k < 0 || abs(sx[i] - o0[i]) > 2 || abs(om[i] - (o0[i] + k * 128 / 255)) > 3) ok = 0;
            else if (o1[i] < 255 && o0[i] > 0) {             /* not saturated: the factor is seen */
                if (K[i] < 0) K[i] = k;
                else if (abs(K[i] - k) > 3) ok = 0;
            }
        }
    }
    cc_hi = keep_hi; cc_lo = keep_lo;
    if (!ok) return 0;
    for (int i = 0; i < 3; i++) if (K[i] < 0) K[i] = 0;
    *nhi = hi; *nlo = lo; *fix = (uint32_t)K[0] | (uint32_t)K[1] << 8 | (uint32_t)K[2] << 16;
    return GB_BLEND_FIX;
}

/* The first cycle mixes the picture under the rectangle as TEXEL1: (X - under) * a + under, a an
 * alpha (the floor under the smash star, mixed with the star's mask). Drawn as X with alpha a and
 * the GE's alpha blending: the combiner is rewritten to that (*nhi, *nlo) and checked on probes. */
static int under_mode_t1(uint32_t* nhi, uint32_t* nlo) {
    uint32_t a = (cc_hi >> 20) & 0xF, c = (cc_hi >> 15) & 0x1F, b = (cc_lo >> 28) & 0xF, d = (cc_lo >> 15) & 7;
    static const uint8_t amap[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 3, 4, 5, 0, 0, 0 };   /* C alpha codes -> alpha D */
    if (b != 2 || d != 2 || a == 0 || a == 2 || a > 5 || c > 15 || !amap[c]) return 0;
    uint32_t hi = (cc_hi & ~(0x1Fu << 15 | 7u << 12 | 7u << 9)) | 31u << 15 | 7u << 12 | 7u << 9;
    uint32_t lo = (cc_lo & ~(0xFu << 28 | 7u << 15 | 7u << 12 | 7u << 9)) | 15u << 28 | a << 15 | 7u << 12 | (uint32_t)amap[c] << 9;
    static const uint32_t probe[4] = { 0xFFC87828u, 0x800A3CE6u, 0x40FFFFFFu, 0xC0408040u };
    static const uint32_t dst[3] = { 0, 0xFF808080u, 0xFFFFFFFFu };
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    uint32_t keep_hi = cc_hi, keep_lo = cc_lo;
    int ok = 1, two = CYCLE_TYPE() == CYC_2;
    for (int p = 0; p < 4 && ok; p++)
        for (int k = 0; k < 3 && ok; k++) {
            uint8_t o[4], sx[4], sy[4];
            cc_hi = keep_hi; cc_lo = keep_lo;
            cc_pixel_x(probe[p], dst[k], dst[k], 0, white, two, o);
            cc_hi = hi; cc_lo = lo;
            cc_pixel_x(probe[p], 0x12345678u, 0x9ABCDEF0u, 0, white, two, sx);
            cc_pixel_x(probe[p], 0xFFFFFFFFu, 0, 0x55555555u, white, two, sy);
            if (memcmp(sx, sy, 4)) ok = 0;              /* the rewritten combiner still reads the picture */
            for (int i = 0; i < 3 && ok; i++) {
                int D = (int)(dst[k] >> (8 * i) & 255), want = (sx[i] * sx[3] + D * (255 - sx[3])) / 255;
                if (abs(o[i] - want) > 3) ok = 0;
            }
        }
    cc_hi = keep_hi; cc_lo = keep_lo;
    if (!ok) return 0;
    *nhi = hi; *nlo = lo;
    return GB_BLEND_ALPHA;
}

/* How a rectangle mixes the screen under it, worked out on probes (up to ~80 runs of the combiner:
 * under_mode, then under_mode_fix, then under_mode_t1) once per combiner, cycle type, prim, env and
 * prim LOD, not for every rectangle: the power shots' glows draw dozens of them a frame, each
 * probing again (the slowdown when a power is used). */
typedef struct { uint32_t k[5]; int kind, ub; uint32_t nhi, nlo, fix; } UmEnt;
static UmEnt um_cache[32];
static const UmEnt* um_lookup(void) {
    uint32_t k[5] = { cc_hi | CYCLE_TYPE() << 24 | 1u << 31, cc_lo,
                      (uint32_t)prim_rgba[0] << 24 | (uint32_t)prim_rgba[1] << 16 | (uint32_t)prim_rgba[2] << 8 | prim_rgba[3],
                      (uint32_t)env_rgba[0] << 24 | (uint32_t)env_rgba[1] << 16 | (uint32_t)env_rgba[2] << 8 | env_rgba[3], prim_lod };
    UmEnt* e = &um_cache[((k[0] ^ k[1] * 3u ^ k[2] * 5u ^ k[3] * 7u ^ k[4]) * 2654435761u) >> 27];
    if (memcmp(e->k, k, sizeof(k)) == 0) { st.under_memo++; return e; }
    e->nhi = e->nlo = e->fix = 0;
    if ((e->ub = under_mode()) != 0) e->kind = 1;
    else if ((e->ub = under_mode_fix(&e->nhi, &e->nlo, &e->fix)) != 0 || (e->ub = under_mode_t1(&e->nhi, &e->nlo)) != 0) e->kind = 2;
    else e->kind = 0;
    memcpy(e->k, k, sizeof(k));
    return e;
}

/* ---------- rectangles (2D, screen space) ---------- */

static void rect_draw(float x0, float y0, float x1, float y1, int tile, float s0, float t0, float dsdx, float dtdy, int flip, int textured);
/* A rectangle drawn from TMEM rows past its end (the pause screen's blur: each 5-row strip of the
 * snapshot is loaded as rows 0 .. y + 4 of the screen, 768 bytes a row, so the rows it draws have
 * wrapped round to TMEM's start): the tile is moved down to the first row it samples (an even
 * number of rows, the odd rows' word swap stays as loaded), and its texture is decoded with TMEM's
 * wrap, as the RDP reads it. Before, only the rows up to TMEM's end were decoded: the strips were
 * drawn from the wrong rows (the paused match's players and score as noise). */
static void rect(float x0, float y0, float x1, float y1, int tile, float s0, float t0, float dsdx, float dtdy, int flip, int textured) {
    Tile* t = &tiles[tile & 7];
    uint32_t stride = t->line * 8;
    if (textured && !flip && dtdy > 0 && stride && t->siz != 3 && ((t->cmt & 2) || !t->maskt)) {
        float tsc = t->shiftt == 0 ? 1.0f : t->shiftt <= 10 ? 1.0f / (float)(1 << t->shiftt) : (float)(1 << (16 - t->shiftt));
        float v0 = t0 * tsc - (float)t->ult * 0.25f, v1 = v0 + (y1 - y0) * dtdy * tsc;
        uint32_t fit = (4096 - ((t->tmem * 8) & 0xFFF)) / stride;
        if (v0 >= 2.0f && v1 > (float)fit + 0.01f && (v1 - v0) * (float)stride <= 4096.0f) {
            uint32_t shift = (uint32_t)v0 & ~1u;
            Tile keep = *t;
            t->tmem = (t->tmem + shift * t->line) & 0x1FF;
            t->ult += shift * 4;
            if (t->lrt < t->ult) t->lrt = t->ult;
            tex_wrap = 1;
            st.tmem_wrap_rects++;
            rect_draw(x0, y0, x1, y1, tile, s0, t0, dsdx, dtdy, flip, textured);
            tex_wrap = 0;
            *t = keep;
            return;
        }
    }
    rect_draw(x0, y0, x1, y1, tile, s0, t0, dsdx, dtdy, flip, textured);
}
static void rect_draw(float x0, float y0, float x1, float y1, int tile, float s0, float t0, float dsdx, float dtdy, int flip, int textured) {
    if (soft_dirty) soft_settle();          /* before the combiner is changed for a moment below */
    /* The RDP draws nothing when the lower right corner is above or left of the upper left one
     * (a sprite partly off the left or top edge: its corner wraps to 1023). Drawn, it would cover
     * the screen. */
    if (x1 <= x0 || y1 <= y0) return;
    int img = 0;                        /* drawn by the GE into an image (its pixels are N64 pixels) */
    if (!on_screen) {
        if (gi_cur && CYCLE_TYPE() == CYC_FILL) {
            gi_note_fill(gi_cur, (int)x0, (int)y0, (int)x1, (int)y1, cimg.siz == 1 ? fill_color >> 24 : fill_color >> 16);
            if (!gi_cur->live && !gi_cur->used) { st.gi_fills_noted++; return; }   /* a view only cleared (no VRAM) */
        }
        int ye = (int)ceilf(y1) > scis_y1 ? scis_y1 : (int)ceilf(y1);
        if (gi_cur && gi_begin(gi_cur, ye)) img = 1;
        else if (gi_cur && gi_cur->idle) return;      /* nothing reads it: left out (counted by gi_begin) */
        else {
            if (textured) sl_fill();
            if (off_img) off_rect(off_img, x0, y0, x1, y1, tile, s0, t0, dsdx, dtdy, flip, textured);
            else st.offscreen++;
            return;
        }
    }
    flush_batch();
    PHASE(GPH_RECT);
    rect_tile = tile;
    int cyc = CYCLE_TYPE(), ub = 0;
    if (img && cyc == CYC_FILL) {
        int xs = (int)x0 < scis_x0 ? scis_x0 : (int)x0, ys = (int)y0 < scis_y0 ? scis_y0 : (int)y0;
        int xe = (int)x1 > scis_x1 ? scis_x1 : (int)x1, ye = (int)y1 > scis_y1 ? scis_y1 : (int)y1;
        gi_fill_px(gi_cur, xs, ys, xe, ye, cimg.siz == 1 ? fill_color >> 24 : fill_color >> 16);
        st.gi_rects++; st.rects++;
        PHASE_END();
        return;
    }
    uint32_t keep_hi = cc_hi, keep_lo = cc_lo;
    uint32_t ufix = 0;
    if (textured && cyc == CYC_2 && under_aligned(tile, x0, y0, s0, t0, dsdx, dtdy, flip)) {
        const UmEnt* e = um_lookup();
        ub = e->ub; ufix = e->fix;
        if (ub && e->kind == 1) {          /* the second cycle becomes COMBINED: what is left is the source */
            cc_hi = (cc_hi & ~0x1FFu) | 15u << 5 | 31u;
            cc_lo = (cc_lo & ~(0xFu << 24 | 7u << 21 | 7u << 18 | 7u << 6 | 7u << 3 | 7u)) | 15u << 24 | 7u << 21 | 7u << 18 | 7u << 3;
            color_ver++;
            st.under++;
        } else if (ub) {
            cc_hi = e->nhi; cc_lo = e->nlo;
            color_ver++;
            st.under++;
        } else {
            st.under_missed++;
            LOG_N(10, LV_INFO, LOG_GFX, "combiner %06X:%08X mixes the screen under a rectangle in a way not drawn yet", (unsigned)keep_hi, (unsigned)keep_lo);
        }
    }
    GbState s; make_state(&s, 1);
    if (ub) { s.blend = ub; s.blend_fix = ufix; }
    uint32_t col;
    if (cyc == CYC_FILL) {
        uint32_t c = cimg.siz == 3 ? fill_color : fill_color >> 16;
        col = cimg.siz == 3 ? rgba(c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, 255) : (c5551(c) | 0xFF000000u);
        s.tex = NULL;
    } else if (cyc == CYC_COPY) {
        col = 0xFFFFFFFFu;
    } else {
        static const uint8_t white[4] = { 255, 255, 255, 255 };
        col = ge_color(white);
    }
    if (!textured) s.tex = NULL;
    if (s.tex && cur_tex.scr) {          /* the picture's alpha byte is not the N64's: these texels are opaque */
        if (s.tex_alpha && s.tfx == GB_TFX_REPLACE) col |= 0xFF000000u;
        s.tex_alpha = 0;
    }
    gb_state(&s);
    state_dirty = 1;
    GbVertex v[2];
    float w = x1 - x0, h = y1 - y0;
    if (img) { v[0].x = x0; v[1].x = x1; v[0].y = y0; v[1].y = y1; }
    else {
        if (textured) { v[0].x = map_x(x0); v[1].x = map_x(x1); }     /* pictures keep their proportions */
        else { v[0].x = map_x0(x0); v[1].x = map_x1(x1); }             /* fills reach the screen edges */
        v[0].y = map_y(y0); v[1].y = map_y(y1);
    }
    v[0].z = v[1].z = (float)rect_depth; v[0].color = v[1].color = col;
    if (s.tex) {
        const Tile* t = &tiles[tile & 7];
        float u0 = s0 - (float)t->uls * 0.25f, vv0 = t0 - (float)t->ult * 0.25f;
        v[0].u = u0; v[0].v = vv0;
        if (!flip) { v[1].u = u0 + w * dsdx; v[1].v = vv0 + h * dtdy; }
        else { v[1].u = u0 + h * dsdx; v[1].v = vv0 + w * dtdy; }
        if (cur_tex.scr) {               /* texels of the picture are PSP pixels */
            v[0].u = map_x(cur_tex.sx + v[0].u); v[1].u = map_x(cur_tex.sx + v[1].u);
            v[0].v = map_y(cur_tex.sy + v[0].v); v[1].v = map_y(cur_tex.sy + v[1].v);
        }
    } else {
        v[0].u = v[0].v = v[1].u = v[1].v = 0;
    }
    if (textured && !img) {
        /* The TV shows only part of each line (x n64_x0 .. + n64_w): pictures outside it stay hidden. */
        float l = map_x(n64_x0), r = map_x(n64_x0 + n64_w), sx = v[1].x - v[0].x;
        if (v[1].x <= l || v[0].x >= r || sx <= 0) {
            if (ub) { cc_hi = keep_hi; cc_lo = keep_lo; color_ver++; state_dirty = 1; }
            st.rects++; PHASE_END(); return;
        }
        float* a0 = flip ? &v[0].v : &v[0].u;
        float* a1 = flip ? &v[1].v : &v[1].u;
        float da = (*a1 - *a0) / sx;
        if (v[0].x < l) { *a0 += (l - v[0].x) * da; v[0].x = l; }
        if (v[1].x > r) { *a1 -= (v[1].x - r) * da; v[1].x = r; }
        /* A picture over the whole width after the 3D (the star that closes the scene, fades): in
         * wide mode it reaches the screen edges too, its edge texels carried on (clamped), or the
         * 3D would go on showing in the sides. */
        if (aspect == ASPECT_WIDE && frame_tris && !layout2d && !flip && !cur_tex.scr && !ub &&
            x0 <= n64_x0 + 0.5f && x1 >= n64_x0 + n64_w - 0.5f && v[0].x <= l + 0.5f && v[1].x >= r - 0.5f) {
            if (cur_tex.tbw) {
                /* an image the GE drew: its rows run on past the picture's width in VRAM, nothing
                 * clamps there: each side drawn on its own from its edge column */
                GbVertex e[2] = { v[0], v[1] };
                if (v[0].x > 0.5f) {
                    e[0].x = 0; e[1].x = v[0].x; e[0].u = e[1].u = v[0].u + 0.5f * (v[1].u >= v[0].u ? 1.0f : -1.0f);
                    gb_rect(e, 0);
                }
                if (v[1].x < (float)GB_W - 0.5f) {
                    e[0] = v[0]; e[1] = v[1];
                    e[0].x = v[1].x; e[1].x = (float)GB_W; e[0].u = e[1].u = v[1].u - 0.5f * (v[1].u >= v[0].u ? 1.0f : -1.0f);
                    gb_rect(e, 0);
                }
            } else {
                *a0 -= v[0].x * da; v[0].x = 0;
                *a1 += ((float)GB_W - v[1].x) * da; v[1].x = (float)GB_W;
            }
            st.wide_rects++;
        }
        if (!frame_tris) {
            frame_rect_area += (v[1].x - v[0].x) * (v[1].y - v[0].y);
            if (!layout2d && frame_rect_area > 0.5f * (r - l) * (float)GB_H) { layout2d = 1; set_scissor(); gb_state(&s); }
        }
    }
    gb_rect(v, flip);
    st.rects++;
    st.gi_rects += (uint32_t)img;
    if (ub) { cc_hi = keep_hi; cc_lo = keep_lo; color_ver++; state_dirty = 1; }
    PHASE_END();
}

/* ---------- loads into TMEM ---------- */

static void load_block(uint32_t w0, uint32_t w1) {
    PHASE(GPH_TMEM);
    Tile* t = &tiles[(w1 >> 24) & 7];
    uint32_t uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF, lrs = (w1 >> 12) & 0xFFF, dxt = w1 & 0xFFF;
    t->uls = uls << 2; t->ult = ult << 2; t->lrs = lrs << 2; t->lrt = ult << 2;
    uint32_t texels = lrs - uls + 1, bytes = (texels << timg.siz) >> 1;
    if (bytes > 4096) bytes = 4096;
    uint32_t src = timg.addr + (((ult * timg.width + uls) << timg.siz) >> 1), dst = t->tmem * 8;
    uint32_t words = (bytes + 7) / 8, acc = 0;     /* acc = i * dxt: odd lines (bit 11) have their words swapped */
    sl_written(dst, dst + words * 8);
    under_load(dst, dst + words * 8, NULL, 0, 0);
    under_block(dst, dst + words * 8, src, dxt);
    gt_written(dst, dst + words * 8);
    tl_trim(dst, dst + words * 8, 0);
    if (gt_load(1, w0, w1, src, words * 8, dst, dst + words * 8, 0, 0)) { PHASE_END(); return; }
    if (on_screen && timg.addr == cimg.addr && screen_load(src & PMASK)) {
        /* the picture under a rectangle: drawn with GE blending, the RAM copy is never drawn */
        tmem_from_screen = 1; tmem_mark(dst, dst + words * 8, 0); tmem_gen++; PHASE_END(); return;
    }
    int rb = rb_begin(src);
    tmem_from_screen = screen_load(src & PMASK) && !rb;
    tmem_mark(dst, dst + words * 8, rb || off_overlaps(src, words * 8));
    if (!rb && (!tmem_from_screen || draws_dropped()) && !gt_replay && !(src & 3) && src + words * 8 <= RDRAM_SIZE && dst + words * 8 <= 4096 &&
        !off_overlaps(src, words * 8) && tl_enabled()) {
        tl_drop_covered(dst, dst + words * 8);
        TLoad* r = tl_new();
        r->block = 1; r->pending = 1; r->a = src; r->b = 1u << 28; r->d = words * 8; r->dxt = dxt; r->tstride = 8;
        r->dlo = r->lo = dst; r->dhi = r->hi = dst + words * 8;
        st.tl_deferred++;
        rb_px = NULL;
        tmem_gen++;
        PHASE_END();
        return;
    }
    tl_drop_covered(dst, dst + words * 8);
    tmem_sync(dst, dst + words * 8);
    st.tl_eager++;
    /* d is a multiple of 8: the big-endian bytes go in with one store per word */
    if (!rb && !(src & 3) && src + words * 8 <= RDRAM_SIZE && !off_overlaps(src, words * 8)) {
        const uint32_t* sp = (const uint32_t*)(void*)(g_rdram + src);
        for (uint32_t i = 0; i < words; i++, acc += dxt, sp += 2) {
            uint32_t* tw = (uint32_t*)(void*)&tmem[(dst + i * 8) & 0xFFF];
            uint32_t hi = sp[0], lo = sp[1];
            if ((acc >> 11) & 1) { tw[0] = __builtin_bswap32(lo); tw[1] = __builtin_bswap32(hi); }
            else { tw[0] = __builtin_bswap32(hi); tw[1] = __builtin_bswap32(lo); }
        }
    } else {
        /* runs from one source (a shadow row, RAM, past the end); the screen, unaligned loads and
         * words split between two sources go word by word */
        for (uint32_t i = 0; i < words; ) {
            uint32_t k = (words - i) * 8, run = 0;
            const uint8_t* b = NULL;
            if (!rb && !(src & 3)) { b = src_run(src + i * 8, &k); run = k / 8; }
            if (!run) run = 1, k = 0;
            for (uint32_t j = 0; j < run; j++, i++, acc += dxt) {
                uint32_t* tw = (uint32_t*)(void*)&tmem[(dst + i * 8) & 0xFFF], a = src + i * 8, hi = 0, lo = 0;
                if (!k) { hi = T32(a); lo = T32(a + 4); }
                else if (b) { hi = *(const uint32_t*)(const void*)(b + a); lo = *(const uint32_t*)(const void*)(b + a + 4); }
                if ((acc >> 11) & 1) { tw[0] = __builtin_bswap32(lo); tw[1] = __builtin_bswap32(hi); }
                else { tw[0] = __builtin_bswap32(hi); tw[1] = __builtin_bswap32(lo); }
            }
        }
    }
    rb_px = NULL;
    tmem_gen++;
    PHASE_END();
}

static void load_tile(uint32_t w0, uint32_t w1) {
    PHASE(GPH_TMEM);
    Tile* t = &tiles[(w1 >> 24) & 7];
    uint32_t uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF, lrs = (w1 >> 12) & 0xFFF, lrt = w1 & 0xFFF;
    t->uls = uls; t->ult = ult; t->lrs = lrs; t->lrt = lrt;
    uint32_t x0 = uls >> 2, y0 = ult >> 2, x1 = lrs >> 2, y1 = lrt >> 2;
    if (x1 < x0 || y1 < y0) { PHASE_END(); return; }
    uint32_t siz = timg.siz, stride = t->line * 8 * (siz == 3 ? 2 : 1);
    uint32_t rowbytes = ((x1 - x0 + 1) << siz) >> 1;
    if (rowbytes > 4096) rowbytes = 4096;
    uint32_t first = timg.addr + (((y0 * timg.width + x0) << siz) >> 1), last = timg.addr + (((y1 * timg.width + x0) << siz) >> 1) + rowbytes;
    if (!sl_replay) sl_written(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride);
    gt_written(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride);
    tl_trim(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride, 0);
    if (!on_screen || timg.addr != cimg.addr) {
        if (gt_load(0, w0, w1, first, last - first, t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride, x1 - x0 + 1, t->line)) {
            under_load(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride, t, x0, y0);
            PHASE_END();
            return;
        }
    }
    if (on_screen && timg.addr == cimg.addr && screen_load(first & PMASK)) {
        under_load(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride, t, x0, y0);   /* as below: GE blending */
        tmem_from_screen = 1; tmem_mark(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride, 0); tmem_gen++; PHASE_END(); return;
    }
    /* Rows of the screen drawn into an image the GE draws (the floor under the smash star, glows):
     * the GE textures them from its picture, in order after what it drew before: no wait. */
    if (!on_screen && gi_cur && !gi_cur_idle() && !sl_replay && siz == 2 && timg.siz == 2 && screen_load(first & PMASK) &&
        rowbytes == ((x1 - x0 + 1) << 1) && t->tmem * 8 + (y1 - y0 + 1) * stride <= 4096) {
        int sc = scr_slot(first & PMASK & ~1u), ps = 0;
        uint32_t k = sc >= 0 ? ((first & PMASK & ~1u) - scr_lo[sc]) >> 1 : 0;
        const void* px = sc >= 0 && scr_w[sc] == timg.width && k % scr_w[sc] + (x1 - x0 + 1) <= scr_w[sc] ?
                             gb_picture(sc == scr_slot(cur_scr), &ps) : NULL;
        if (px && sc != scr_slot(cur_scr) && scr_lo[sc] != pic_scr) { st.scr_other++; st.scr_other_rows += y1 - y0 + 1; }
        if (px) {
            sl.on = 1; sl.ti = (int)((w1 >> 24) & 7); sl.lw = (int)(x1 - x0 + 1); sl.lh = (int)(y1 - y0 + 1);
            sl.lo = t->tmem * 8; sl.hi = sl.lo + (y1 - y0 + 1) * stride; sl.w0 = w0; sl.w1 = w1;
            sl.x = (float)(k % scr_w[sc]); sl.y = (float)(k / scr_w[sc]);
            sl.px = px; sl.stride = ps; sl.nowait = 1; sl.tile = *t; sl.img = timg;
            tmem_from_screen = 0;
            under_load(sl.lo, sl.hi, t, x0, y0);
            tmem_mark(sl.lo, sl.hi, 1);
            st.scr_rows += (uint32_t)sl.lh;
            tmem_gen++;
            PHASE_END();
            return;
        }
    }
    int rb = rb_begin(first);
    if (rb && on_screen && !sl_replay && siz == 2 && rowbytes == ((x1 - x0 + 1) << 1) && t->tmem * 8 + (y1 - y0 + 1) * stride <= 4096) {
        int sc = scr_slot(first & PMASK & ~1u);
        if (sc >= 0 && scr_w[sc] == timg.width) {
            uint32_t k = ((first & PMASK & ~1u) - scr_lo[sc]) >> 1;
            if (k % scr_w[sc] + (x1 - x0 + 1) <= scr_w[sc]) {
                sl.on = 1; sl.ti = (int)((w1 >> 24) & 7); sl.lw = (int)(x1 - x0 + 1); sl.lh = (int)(y1 - y0 + 1);
                sl.lo = t->tmem * 8; sl.hi = sl.lo + (y1 - y0 + 1) * stride; sl.w0 = w0; sl.w1 = w1;
                sl.x = (float)(k % scr_w[sc]); sl.y = (float)(k / scr_w[sc]);
                sl.px = rb_px; sl.stride = rb_stride; sl.nowait = 0; sl.tile = *t; sl.img = timg;
                tmem_from_screen = 0;
                under_load(sl.lo, sl.hi, t, x0, y0);
                tmem_mark(sl.lo, sl.hi, 1);
                st.scr_rows += (uint32_t)sl.lh;
                rb_px = NULL;
                tmem_gen++;
                PHASE_END();
                return;
            }
        }
    }
    int shadow = rb || off_overlaps(first, last - first);
    tmem_from_screen = screen_load(first & PMASK) && !rb;
    under_load(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride, t, x0, y0);
    tmem_mark(t->tmem * 8, t->tmem * 8 + (y1 - y0 + 1) * stride, shadow);
    {
        uint32_t lo = t->tmem * 8, hi = lo + (y1 - y0 + 1) * stride;
        if (!rb && !shadow && (!tmem_from_screen || draws_dropped()) && !gt_replay && !sl_replay && last <= RDRAM_SIZE && stride && hi <= 4096 &&
            x0 < 4096 && y0 < 4096 && timg.width < 65536 && tl_enabled()) {
            if (rowbytes == stride) tl_drop_covered(lo, hi);
            TLoad* r = tl_new();
            r->block = 0; r->pending = 1; r->a = timg.addr; r->b = x0 | y0 << 12 | siz << 24; r->c = timg.width | (y1 - y0 + 1) << 16;
            r->d = rowbytes; r->tstride = stride;
            r->dlo = lo; r->dhi = hi;
            if (rowbytes == stride) { r->lo = lo; r->hi = hi; }   /* every byte its own (no gaps between rows) */
            st.tl_deferred++;
            rb_px = NULL;
            tmem_gen++;
            PHASE_END();
            return;
        }
        if (rowbytes == stride) tl_drop_covered(lo, hi);
        tmem_sync(lo, hi);
        st.tl_eager++;
    }
    /* A load longer than TMEM (rows 0 .. y + 4 of the screen for one strip of the pause's blur):
     * its first rows are written over by its last ones; only those that stay are read (it read
     * the whole screen picture back for every strip). */
    uint32_t ys = y0;
    if (rowbytes == stride && stride && (y1 - y0 + 1) * stride > 4096) {
        uint32_t keep_rows = (4096 + stride - 1) / stride;
        if (y1 - y0 + 1 > keep_rows) { ys = y1 + 1 - keep_rows; st.tmem_rows_skipped += ys - y0; }
    }
    for (uint32_t y = ys; y <= y1 && (y - y0) < 1024; y++) {
        uint32_t src = timg.addr + (((y * timg.width + x0) << siz) >> 1);
        uint32_t dst = t->tmem * 8 + (y - y0) * stride, sw = ((y - y0) & 1) ? 4 : 0;
        uint16_t run[1024];
        if (rb && !(rowbytes & 1) && rowbytes / 2 <= 1024 && rb_run(src, rowbytes / 2, run)) {
            for (uint32_t i = 0; i < rowbytes; i += 2) {
                tmem[((dst + i) ^ sw) & 0xFFF] = (uint8_t)(run[i / 2] >> 8);
                tmem[((dst + i + 1) ^ sw) & 0xFFF] = (uint8_t)run[i / 2];
            }
        } else if (!shadow && src + rowbytes <= RDRAM_SIZE) {
            tmem_copy(g_rdram, src, dst, sw, rowbytes);
        } else if (!rb) {
            for (uint32_t i = 0, k; i < rowbytes; i += k) {   /* by runs from one source */
                k = rowbytes - i;
                const uint8_t* b = src_run(src + i, &k);
                if (b) tmem_copy(b, src + i, dst + i, sw, k);
                else for (uint32_t j = 0; j < k; j++) tmem[((dst + i + j) ^ sw) & 0xFFF] = 0;
            }
        } else {
            for (uint32_t i = 0; i < rowbytes; i++) tmem[((dst + i) ^ sw) & 0xFFF] = (uint8_t)T8(src + i);
        }
    }
    rb_px = NULL;
    tmem_gen++;
    PHASE_END();
}

/* The screen load the GE was to draw straight from the picture, now as texels: something reads
 * that TMEM on the CPU, draws it another way, or the frame ends. Same load, same picture. */
static void sl_fill(void) {
    if (!sl.on) return;
    sl.on = 0;
    if (sl.nowait) { flush_batch(); gb_wait_gpu(); sl.nowait = 0; st.scr_waits++; }
    Tile keep = tiles[sl.ti];
    __typeof__(timg) keep_img = timg;
    int keep_fs = tmem_from_screen;
    tiles[sl.ti] = sl.tile; timg = sl.img;
    sl_replay = 1;
    load_tile(sl.w0, sl.w1);
    sl_replay = 0;
    tiles[sl.ti] = keep; timg = keep_img; tmem_from_screen = keep_fs;
    st.scr_fills++;
}

static void load_tlut(uint32_t w0, uint32_t w1) {
    Tile* t = &tiles[(w1 >> 24) & 7];
    uint32_t uls = (w0 >> 14) & 0x3FF, lrs = (w1 >> 14) & 0x3FF;
    if (lrs < uls) return;
    uint32_t n = lrs - uls + 1, src = timg.addr + uls * 2, dst = t->tmem * 8;
    sl_written(dst, dst + n * 8);
    gt_written(dst, dst + n * 8);
    tl_trim(dst, dst + n * 8, 0);
    tmem_sync(dst, dst + n * 8);
    int shadow = rb_begin(src) || off_overlaps(src, n * 2);
    under_load(dst, dst + n * 8, NULL, 0, 0);
    tmem_mark(dst, dst + n * 8, shadow);
    for (uint32_t i = 0; i < n && i < 256; i++) {
        uint32_t c = shadow ? T16(src + 2 * i) : P16(src + 2 * i);
        tmem[(dst + i * 8) & 0xFFF] = c >> 8; tmem[(dst + i * 8 + 1) & 0xFFF] = c & 0xFF;
    }
    rb_px = NULL;
    tmem_gen++;
}

/* ---------- the display list ---------- */

static inline uint32_t segaddr(uint32_t a) { return (seg[(a >> 24) & 0xF] + (a & 0x00FFFFFFu)) & 0x00FFFFFFu; }

static void send_viewport(void) {
    if (bound_gi) gb_viewport(vp_tx, vp_ty, vp_sx, vp_sy);          /* an image: N64 pixels are its pixels */
    else gb_viewport(map_x(vp_tx), map_y(vp_ty), vp_sx * kx / wide, vp_sy * ky);
}

static void set_viewport(uint32_t a) {
    vp_sx = (float)(int16_t)P16(a) / 4.0f; vp_sy = (float)(int16_t)P16(a + 2) / 4.0f; vp_sz = (float)(int16_t)P16(a + 4);
    vp_tx = (float)(int16_t)P16(a + 8) / 4.0f; vp_ty = (float)(int16_t)P16(a + 10) / 4.0f; vp_tz = (float)(int16_t)P16(a + 12);
    flush_batch();
    send_viewport();
    state_dirty = 1;
}

static void set_scissor(void) {
    flush_batch();
    if (bound_gi) {
        /* Never past the image: the GE only stops at the scissor, and the rows below an image (or
         * the columns right of its width) are the next image's VRAM (noise there on the PSP). */
        int x1 = scis_x1, y1 = scis_y1, w = bound_gi->w, h = bound_gi->t.h;
        if (x1 > w || y1 > h) {
            if (!bound_gi->scis_logged) {
                bound_gi->scis_logged = 1;
                LOG_N(20, LV_INFO, LOG_GFX, "image 0x%06X: the game's scissor (%d,%d)-(%d,%d) goes past its %dx%d in VRAM: kept inside",
                      (unsigned)bound_gi->addr, scis_x0, scis_y0, scis_x1, scis_y1, w, h);
            }
            st.gi_scis_clamped++;
            if (x1 > w) x1 = w;
            if (y1 > h) y1 = h;
        }
        gb_scissor(scis_x0, scis_y0, x1, y1);
        return;
    }
    float x0 = layout2d ? map_x((float)scis_x0) : map_x0((float)scis_x0), x1 = layout2d ? map_x((float)scis_x1) : map_x1((float)scis_x1);
    float l = map_x(n64_x0), r = map_x(n64_x0 + n64_w);
    if (layout2d && x0 < l) x0 = l;
    if (layout2d && x1 > r) x1 = r;
    gb_scissor((int)(x0 + 0.5f), (int)(map_y((float)scis_y0) + 0.5f), (int)(x1 + 0.5f), (int)(map_y((float)scis_y1) + 0.5f));
}

/* A fill of the depth buffer. All of it with the far value: cleared. Part of it (the VS screen
 * splits the screen on a diagonal: near on one side, far on the other, so each player's 3D shows
 * only on its side): those depths are written. N64 depths: 0 near .. 0xFFFC far; the GE's: 0xFFFF
 * near .. 0 far (see gb_clear_depth). */
static void depth_fill(float ulx, float uly, float lrx, float lry) {
    flush_batch();
    if (bound_gi) bind_to(NULL);
    uint32_t z = fill_color >> 16;
    if (ulx < (float)scis_x0) ulx = (float)scis_x0;
    if (uly < (float)scis_y0) uly = (float)scis_y0;
    if (lrx > (float)scis_x1) lrx = (float)scis_x1;
    if (lry > (float)scis_y1) lry = (float)scis_y1;
    if (lrx <= ulx || lry <= uly) return;
    int all = ulx <= n64_x0 + 0.5f && uly <= n64_y0 + 0.5f && lrx >= n64_x0 + n64_w - 0.5f && lry >= n64_y0 + n64_h - 0.5f;
    /* Both change the GE's own state (depth writes, texture): it is sent again before the next
     * triangle, or 3D drawn after a clear would not write depth on the PSP. */
    state_dirty = 1;
    if (all && z >= 0xFF00) { gb_clear_depth(); return; }
    st.depth_fills++;
    gb_fill_depth((int)(map_x0(ulx) + 0.5f), (int)(map_y(uly) + 0.5f), (int)(map_x1(lrx) + 0.5f), (int)(map_y(lry) + 0.5f),
                  z >= 0xFF00 ? 0.0f : z < 0x100 ? 65535.0f : (float)(0xFFFF - z));
}

/* A fill of the depth buffer also fills its memory: the scratch image the GE draws there. */
static void gi_zfill(float ulx, float uly, float lrx, float lry) {
    zfill_v = fill_color >> 16;
    for (int i = 0; i < n_gi; i++) {
        Gi* g = &gis[i];
        if (g->addr != zimg || !g->live) continue;
        int x0 = (int)ulx < scis_x0 ? scis_x0 : (int)ulx, y0 = (int)uly < scis_y0 ? scis_y0 : (int)uly;
        int x1 = (int)lrx > scis_x1 ? scis_x1 : (int)lrx, y1 = (int)lry > scis_y1 ? scis_y1 : (int)lry;
        gi_fill_px(g, x0, y0, x1, y1, zfill_v);
        st.gi_zfills++;
    }
}

/* A screen-wide image the TV never showed, once the game has shown its three buffers, is a
 * picture kept for later (0x238040: the last frame before a transition, flown away as a page over
 * the next scene): drawn by the CPU as an image, or it would read the live screen (trails). */
static int target_on_screen(uint32_t addr, uint32_t width, uint32_t siz, uint32_t z) {
    int shown = vi_is_screen(addr, width * 2 * 8);                    /* the TV's picture starts a few lines in */
    uint32_t vi_w = g_vi_mode ? rd32(g_vi_mode + 0x08) : 0;            /* the video mode's line width */
    return addr != z && siz >= 2 && (shown == 1 || (shown < 0 && width >= 300) || (width == vi_w && vi_screens() < 3));
}
static void fs_note(uint32_t key);
static void set_cimg_body(uint32_t w0, uint32_t w1);
static void set_cimg(uint32_t w0, uint32_t w1) {
    uint8_t ph_cimg = g_gfx_phase;
    g_gfx_phase = GPH_CIMG;
    set_cimg_body(w0, w1);
    g_gfx_phase = ph_cimg;
}
#ifdef MT_HOST
static void gi_dump(const Gi* g, const char* name);
#endif
static void set_cimg_body(uint32_t w0, uint32_t w1) {
    flush_batch();
#ifdef MT_HOST
    {   /* MT_GI_DUMP_SEQ=vi: each image the GE drew, when the game turns to another one (that VI only) */
        static int seq_vi = -2, n;
        if (seq_vi == -2) { const char* e = getenv("MT_GI_DUMP_SEQ"); seq_vi = e ? atoi(e) : -1; }
        if (seq_vi >= 0 && (int)g_vi_count == seq_vi && gi_cur && gi_cur->live) {
            char name[64]; snprintf(name, sizeof(name), "seq%03d-%06X-%u.ppm", n++, (unsigned)gi_cur->addr, (unsigned)gi_cur->bpp * 8);
            flush_batch(); gb_wait_gpu();
            gi_dump(gi_cur, name);
        }
    }
#endif
    cimg.fmt = (w0 >> 21) & 7; cimg.siz = (w0 >> 19) & 3; cimg.width = (w0 & 0xFFF) + 1; cimg.addr = segaddr(w1);
    if (fs_partial) { uint32_t k = cimg.addr | (cimg.width & 0x3FF) << 22; fs_mute = !fs_isnew(k) && !fs_issrc(k); }
    on_screen = target_on_screen(cimg.addr, cimg.width, cimg.siz, zimg);
    if (!on_screen && cimg.addr != zimg) fs_note(cimg.addr | (cimg.width & 0x3FF) << 22);
    if (on_screen && cimg.siz == 2) off_note_screen(cimg.addr, cimg.width, cimg.width * 2 * (uint32_t)(n64_h < 240 ? n64_h : 240));
    off_img = NULL; gi_cur = NULL;
    if (!on_screen) {
        gi_cur = gi_get(cimg.addr, cimg.width, cimg.siz);
        if (!gi_cur) off_img = off_get(cimg.addr, cimg.width, cimg.siz);
    } else if (bound_gi) bind_to(NULL);
    /* Each image the game draws into, once (the screen's two or three buffers, the depth buffer
     * cleared as a colour image, and the small images it later reads as textures). */
    static uint32_t seen[32]; static int nseen;
    uint32_t key = cimg.addr | (cimg.width & 0x3FF) << 22;
    int k = 0;
    while (k < nseen && seen[k] != key) k++;
    if (k == nseen && nseen < 32) {
        seen[nseen++] = key;
        LOGI(LOG_GFX, "draws into 0x%06X, %u wide, format %u/%u: %s", (unsigned)cimg.addr, (unsigned)cimg.width,
             (unsigned)cimg.fmt, (unsigned)cimg.siz, cimg.addr == zimg ? "the depth buffer (cleared; a scratch image drawn by the GE)" : on_screen ? "the screen" : gi_cur ? "an image drawn by the GE in VRAM" : off_img ? "an image drawn by the CPU" : "not drawn");
    }
    if (on_screen && (uint32_t)cimg.width != cimg_w_seen) { aspect_update(); update_proj(); mp_dirty = 1; send_viewport(); set_scissor(); }
}

#ifdef MT_HOST
/* MT_GFX_TRACE=from-to (VIs): every RDP/state command of those tasks on stdout, runs of vertices
 * and triangles summed up, with the image drawn into. For finding out how an effect is built. */
static int trace_tris;
static void trace_cmd(uint32_t pc, uint32_t w0, uint32_t w1) {
    uint32_t op = w0 >> 24;
    if (op == 0x01 || op == 0x05 || op == 0x06 || op == 0x07) { trace_tris += op == 0x01 ? 0 : op == 0x05 ? 1 : 2; return; }
    if (op == 0xE6 || op == 0xE7 || op == 0xE8 || op == 0xE9 || op == 0x00 || op == 0xE1 || op == 0xF1 || op == 0xDF || op == 0xDE) return;
    if (trace_tris) { printf("    %d tris into %06X%s\n", trace_tris, (unsigned)cimg.addr, on_screen ? " (screen)" : ""); trace_tris = 0; }
    printf("  %06X %02X %08X %08X", (unsigned)(pc - 8), (unsigned)op, (unsigned)w0, (unsigned)w1);
    if (op == 0xFD) printf("  timg %06X fmt %u siz %u w %u", (unsigned)segaddr(w1), (unsigned)((w0 >> 21) & 7), (unsigned)((w0 >> 19) & 3), (unsigned)((w0 & 0xFFF) + 1));
    if (op == 0xFF) printf("  cimg %06X siz %u w %u", (unsigned)segaddr(w1), (unsigned)((w0 >> 19) & 3), (unsigned)((w0 & 0xFFF) + 1));
    if (op == 0xF5) printf("  settile %u fmt %u siz %u line %u tmem %u pal %u cmt %u mt %u st %u cms %u ms %u ss %u", (unsigned)((w1 >> 24) & 7), (unsigned)((w0 >> 21) & 7), (unsigned)((w0 >> 19) & 3), (unsigned)((w0 >> 9) & 0x1FF), (unsigned)(w0 & 0x1FF), (unsigned)((w1 >> 20) & 0xF), (unsigned)((w1 >> 18) & 3), (unsigned)((w1 >> 14) & 0xF), (unsigned)((w1 >> 10) & 0xF), (unsigned)((w1 >> 8) & 3), (unsigned)((w1 >> 4) & 0xF), (unsigned)(w1 & 0xF));
    if (op == 0xE4 || op == 0xE5) printf("  texrect %.2f,%.2f-%.2f,%.2f tile %u st %08X d %08X", ((w1 >> 12) & 0xFFF) / 4.0, (w1 & 0xFFF) / 4.0, ((w0 >> 12) & 0xFFF) / 4.0, (w0 & 0xFFF) / 4.0, (unsigned)((w1 >> 24) & 7), (unsigned)P32(pc + 4), (unsigned)P32(pc + 12));
    if (op == 0xF6) printf("  fillrect %u,%u-%u,%u", (unsigned)((w1 >> 14) & 0x3FF), (unsigned)((w1 >> 2) & 0x3FF), (unsigned)((w0 >> 14) & 0x3FF), (unsigned)((w0 >> 2) & 0x3FF));
    printf("\n");
}
#endif

/* A display list's words: the game's RAM, or the ad hoc window's list past it (lobby.h), which only
 * run_dl reads (P32 and chk, which the vertex loads use too, stay as they were). */
static inline uint32_t DL32(uint32_t pa) { return pa - LOBBY_PHYS < LOBBY_BYTES ? *(const uint32_t*)(g_rdram + pa) : P32(pa); }
static void run_dl(uint32_t pc) {
    uint32_t stack[18]; int sp = 0;
    uint32_t half1 = 0;
    for (uint32_t guard = 0; guard < 400000; guard++) {
        uint32_t w0 = DL32(pc), w1 = DL32(pc + 4);
        cur_w0 = w0; cur_w1 = w1;
        pc += 8;
        if (!(++st.cmds & 1023)) audio_ai_early();   /* sound whose audio tasks are done, during a long frame too */
#ifdef MT_HOST
        if (trace_on) trace_cmd(pc, w0, w1);
#endif
        switch (w0 >> 24) {
        case 0x00: break;                                               /* G_NOOP */
        case 0x01: {                                                    /* G_VTX */
            int n = (w0 >> 12) & 0xFF, end = (w0 >> 1) & 0x7F;
            if (!fs_mute) load_vertices(segaddr(w1), n, end - n);       /* fs_mute: left undrawn (fs_safe) */
            break;
        }
        case 0x02: {                                                    /* G_MODIFYVTX */
            int where = (w0 >> 16) & 0xFF, i = (w0 & 0xFFFF) / 2;
            if (i >= NV) break;
            if (vlazy[i]) vtx_late(i);
            if (where == 0x10) { vb[i].c[0] = w1 >> 24; vb[i].c[1] = w1 >> 16; vb[i].c[2] = w1 >> 8; vb[i].c[3] = w1; vb[i].ver = 0; }
            else if (where == 0x14) { vb[i].s = (float)(int16_t)(w1 >> 16) / 32.0f; vb[i].t = (float)(int16_t)w1 / 32.0f; vb[i].ver = 0; }
            else LOG_N(5, LV_INFO, LOG_GFX, "G_MODIFYVTX 0x%02X not handled", where);
            break;
        }
        case 0x03: {                                                    /* G_CULLDL */
            int v0 = (w0 & 0xFFFF) / 2, v1 = (w1 & 0xFFFF) / 2;
            uint8_t all = 0xFF;
            for (int i = v0; i <= v1 && i < NV; i++) all &= vb[i].rej;
            if (!(all & 63)) {                          /* with the bits known; then all of them */
                int late = 0;
                for (int i = v0; i <= v1 && i < NV; i++) if (vlazy[i]) { vtx_late(i); late = 1; }
                if (late) { all = 0xFF; for (int i = v0; i <= v1 && i < NV; i++) all &= vb[i].rej; }
            }
            if (all & 63) { if (sp == 0) return; pc = stack[--sp]; }
            break;
        }
        case 0x04:                                                      /* G_BRANCH_Z: always take the near branch */
            if (sp == 0 && half1 == 0) break;
            pc = segaddr(half1);
            break;
        case 0x05:                                                      /* G_TRI1 */
            if (fs_mute) break;
            tri(((w0 >> 16) & 0xFF) / 2, ((w0 >> 8) & 0xFF) / 2, (w0 & 0xFF) / 2);
            break;
        case 0x06: case 0x07:                                           /* G_TRI2, G_QUAD */
            if (fs_mute) break;
            tri(((w0 >> 16) & 0xFF) / 2, ((w0 >> 8) & 0xFF) / 2, (w0 & 0xFF) / 2);
            tri(((w1 >> 16) & 0xFF) / 2, ((w1 >> 8) & 0xFF) / 2, (w1 & 0xFF) / 2);
            break;
        case 0xD7:                                                      /* G_TEXTURE */
            texs.level = (w0 >> 11) & 7; texs.tile = (w0 >> 8) & 7; texs.on = (w0 >> 1) & 0x7F;
            texs.sc = w1 >> 16; texs.tc = w1 & 0xFFFF;
            soft_dirty = 1;
            break;
        case 0xD8: {                                                    /* G_POPMTX */
            int n = (int)(w1 / 64);
            mv_top = mv_top >= n ? mv_top - n : 0;
            mp_dirty = lights_dirty = lookat_dirty = 1;
            break;
        }
        case 0xD9:                                                      /* G_GEOMETRYMODE */
            geom = (geom & (w0 | 0xFF000000u)) | w1;
            soft_dirty = 1;
            break;
        case 0xDA: {                                                    /* G_MTX */
            uint32_t p = (w0 & 0xFF) ^ 1;
            g_gfx_phase = GPH_MTX;
            Mat m; mat_read(&m, segaddr(w1));
            if (p & 4) {
                if (p & 2) proj = m; else mat_mul(&proj, &m, &proj);
                flush_batch();
                update_proj();
            } else {
                if ((p & 1) && mv_top + 1 < MV_DEPTH) { mv[mv_top + 1] = mv[mv_top]; mv_top++; }
                if (p & 2) mv[mv_top] = m; else mat_mul(&mv[mv_top], &m, &mv[mv_top]);
                lights_dirty = lookat_dirty = 1;
            }
            mp_dirty = 1;
            g_gfx_phase = GPH_DL;
            break;
        }
        case 0xDB: {                                                    /* G_MOVEWORD */
            uint32_t idx = (w0 >> 16) & 0xFF, off = w0 & 0xFFFF;
            switch (idx) {
            case 0x02: nlights = (int)(w1 / 24); if (nlights > 7) nlights = 7; lights_dirty = lookat_dirty = 1; break;
            case 0x06: seg[(off / 4) & 15] = w1 & 0x00FFFFFFu; break;
            case 0x08: fog_mul = (int16_t)(w1 >> 16); fog_off = (int16_t)w1; break;
            case 0x0A: {
                int l = (int)(off / 24);
                if (l < 8 && (off % 24) == 0) { light_col[l][0] = w1 >> 24; light_col[l][1] = w1 >> 16; light_col[l][2] = w1 >> 8; }
                break;
            }
            default: break;                                             /* clip ratio, perspnorm, forced matrix */
            }
            break;
        }
        case 0xDC: {                                                    /* G_MOVEMEM */
            uint32_t idx = w0 & 0xFF, off = ((w0 >> 8) & 0xFF) * 8, a = segaddr(w1);
            if (idx == 8) set_viewport(a);
            else if (idx == 10) {
                if (off == 0 || off == 24) {
                    int k = off / 24;
                    lookat_dir[k][0] = (int8_t)P8(a + 8); lookat_dir[k][1] = (int8_t)P8(a + 9); lookat_dir[k][2] = (int8_t)P8(a + 10);
                } else {
                    int l = (int)(off / 24) - 2;
                    if (l >= 0 && l < 8) {
                        for (int i = 0; i < 3; i++) { light_col[l][i] = (uint8_t)P8(a + i); light_dir[l][i] = (int8_t)P8(a + 8 + i); }
                    }
                }
                lights_dirty = lookat_dirty = 1;
            } else LOG_N(5, LV_INFO, LOG_GFX, "G_MOVEMEM %u not handled", (unsigned)idx);
            break;
        }
        case 0xDD: LOG_N(3, LV_WARN, LOG_GFX, "G_LOAD_UCODE not handled"); break;
        case 0xDE:                                                      /* G_DL */
            if (((w0 >> 16) & 0xFF) == 0) {
                if (sp >= 18) { st.dl_depth++; LOG_N(5, LV_ERROR, LOG_GFX, "display list nesting deeper than 18"); return; }
                stack[sp++] = pc;
            }
            pc = segaddr(w1);
            break;
        case 0xDF:                                                      /* G_ENDDL */
            if (sp == 0) return;
            pc = stack[--sp];
            break;
        case 0xE0: break;                                               /* G_SPNOOP */
        case 0xE1: half1 = w1; break;                                   /* G_RDPHALF_1 */
        case 0xE2: case 0xE3: {                                         /* G_SETOTHERMODE_L/H */
            uint32_t len = (w0 & 0xFF) + 1, shift = 32 - ((w0 >> 8) & 0xFF) - len;
            uint32_t mask = len >= 32 ? 0xFFFFFFFFu : ((1u << len) - 1) << shift;
            uint32_t* om = (w0 >> 24) == 0xE2 ? &om_l : &om_h;
            *om = (*om & ~mask) | (w1 & mask);
            soft_dirty = 1;
            break;
        }
        case 0xE4: case 0xE5: {                                         /* G_TEXRECT(FLIP) + RDPHALF_1/2 */
            uint32_t h1 = DL32(pc + 4), h2 = DL32(pc + 12);
            pc += 16;
            float lrx = ((w0 >> 12) & 0xFFF) / 4.0f, lry = (w0 & 0xFFF) / 4.0f;
            float ulx = ((w1 >> 12) & 0xFFF) / 4.0f, uly = (w1 & 0xFFF) / 4.0f;
            float s = (float)(int16_t)(h1 >> 16) / 32.0f, t = (float)(int16_t)h1 / 32.0f;
            float dsdx = (float)(int16_t)(h2 >> 16) / 1024.0f, dtdy = (float)(int16_t)h2 / 1024.0f;
            if (CYCLE_TYPE() == CYC_COPY) { dsdx /= 4.0f; lrx += 1; lry += 1; }
            if (!fs_mute) rect(ulx, uly, lrx, lry, (w1 >> 24) & 7, s, t, dsdx, dtdy, (w0 >> 24) == 0xE5, 1);
            break;
        }
        case 0xE6: case 0xE7: case 0xE8: case 0xE9: break;              /* syncs */
        case 0xEA: case 0xEB: case 0xEC: break;                         /* key, convert */
        case 0xED:                                                      /* G_SETSCISSOR */
            scis_x0 = (int)(((w0 >> 12) & 0xFFF) / 4); scis_y0 = (int)((w0 & 0xFFF) / 4);
            scis_x1 = (int)(((w1 >> 12) & 0xFFF) / 4); scis_y1 = (int)((w1 & 0xFFF) / 4);
            set_scissor();
            break;
        case 0xEE: prim_z = w1 >> 16; soft_dirty = 1; break;           /* G_SETPRIMDEPTH */
        case 0xEF: om_h = (om_h & 0xFF000000u) | (w0 & 0x00FFFFFFu); om_l = w1; soft_dirty = 1; break;
        case 0xF0: load_tlut(w0, w1); state_dirty = 1; break;
        case 0xF1: break;                                               /* G_RDPHALF_2 */
        case 0xF2: {                                                    /* G_SETTILESIZE */
            Tile* t = &tiles[(w1 >> 24) & 7];
            t->uls = (w0 >> 12) & 0xFFF; t->ult = w0 & 0xFFF; t->lrs = (w1 >> 12) & 0xFFF; t->lrt = w1 & 0xFFF;
            state_dirty = 1;
            break;
        }
        case 0xF3: load_block(w0, w1); state_dirty = 1; break;
        case 0xF4: load_tile(w0, w1); state_dirty = 1; break;
        case 0xF5: {                                                    /* G_SETTILE */
            Tile* t = &tiles[(w1 >> 24) & 7];
            t->fmt = (w0 >> 21) & 7; t->siz = (w0 >> 19) & 3; t->line = (w0 >> 9) & 0x1FF; t->tmem = w0 & 0x1FF;
            t->pal = (w1 >> 20) & 0xF; t->cmt = (w1 >> 18) & 3; t->maskt = (w1 >> 14) & 0xF; t->shiftt = (w1 >> 10) & 0xF;
            t->cms = (w1 >> 8) & 3; t->masks = (w1 >> 4) & 0xF; t->shifts = w1 & 0xF;
            state_dirty = 1;
            break;
        }
        case 0xF6: {                                                    /* G_FILLRECT */
            float lrx = (float)((w0 >> 14) & 0x3FF), lry = (float)((w0 >> 2) & 0x3FF);
            float ulx = (float)((w1 >> 14) & 0x3FF), uly = (float)((w1 >> 2) & 0x3FF);
            int cyc = CYCLE_TYPE();
            if (cyc >= CYC_COPY) { lrx += 1; lry += 1; }
            if (cimg.addr == zimg) { depth_fill(ulx, uly, lrx, lry); gi_zfill(ulx, uly, lrx, lry); break; }   /* (also in a task drawn for its new images) */
            if (fs_mute) break;
            rect(ulx, uly, lrx, lry, 0, 0, 0, 0, 0, 0, 0);
            break;
        }
        case 0xF7: fill_color = w1; break;
        case 0xF8: fog_rgba[0] = w1 >> 24; fog_rgba[1] = w1 >> 16; fog_rgba[2] = w1 >> 8; fog_rgba[3] = w1; break;
        case 0xF9: blend_rgba[0] = w1 >> 24; blend_rgba[1] = w1 >> 16; blend_rgba[2] = w1 >> 8; blend_rgba[3] = w1; soft_dirty = 1; break;
        case 0xFA:
            prim_lod = w0 & 0xFF;
            prim_rgba[0] = w1 >> 24; prim_rgba[1] = w1 >> 16; prim_rgba[2] = w1 >> 8; prim_rgba[3] = w1;
            soft_dirty = 1;
            break;
        case 0xFB:
            env_rgba[0] = w1 >> 24; env_rgba[1] = w1 >> 16; env_rgba[2] = w1 >> 8; env_rgba[3] = w1;
            soft_dirty = 1;
            break;
        case 0xFC: cc_hi = w0 & 0x00FFFFFFu; cc_lo = w1; soft_dirty = 1; break;
        case 0xFD: timg.fmt = (w0 >> 21) & 7; timg.siz = (w0 >> 19) & 3; timg.width = (w0 & 0xFFF) + 1; timg.addr = segaddr(w1); break;
        case 0xFE: zimg = segaddr(w1); break;
        case 0xFF: set_cimg(w0, w1); break;
        default:
            st.bad_cmd++;
            LOG_N(10, LV_WARN, LOG_GFX, "unknown command %08X %08X at 0x%06X", (unsigned)w0, (unsigned)w1, (unsigned)(pc - 8));
            break;
        }
    }
    LOG_N(5, LV_ERROR, LOG_GFX, "display list did not end after 400000 commands");
}

/* ---------- frames left undrawn (the game kept at its speed) ---------- */

/* When the game runs late (the PSP took longer than a frame for the game and its drawing), a task
 * is left undrawn: the TV keeps the frame before. The game's own work is the same (the renderer
 * never writes its RAM: ad hoc lockstep holds), only fewer frames are shown. As few as possible:
 * only once the game is a whole VI late (the lateness of the VI it was given last, so the time a
 * frame normally takes is not counted), at most two in a row (see fs_late2), three if still late
 * after two (fs_late3).
 * Never a task that draws into an image the last drawn task did not draw into (a transition's or
 * the pause's snapshot, drawn once and shown for many frames): such a task is always drawn.
 * Host: MT_FRAMESKIP=force leaves every other task that may go undrawn, force2 two of every three
 * (the pattern of a PSP far behind; tests). */
#define FS_N 16
static uint32_t fs_prev[FS_N], fs_cur[FS_N];
static int fs_nprev = -1, fs_ncur, fs_cur_full, fs_prev_full, fs_run, fs_mode = -1;
#ifdef MT_HOST
static uint32_t fs_fail, fs_bad_ti, fs_bad_in;   /* host trace: the first load from a screen or image drawn here, and the image drawn into then */
static char fs_awhy;
#endif
static char fs_why;                              /* the last decision's reason (host trace MT_FS_TRACE) */
static uint64_t fs_last_us;                      /* the last drawn task's time */
/* The second undrawn one in a row: as soon as the game is a VI late, like the first. At 3 VIs (until
 * 2026-12-14) a drawn task too slow for one in two (the heavier matches) let the game fall behind
 * until the scheduler gave up the time (100 ms late): simulated, doubles went from 90.6% to 95.9%
 * of the game's speed, the delay to the screen from 133 to 105 ms, with as many frames a second. */
static int64_t fs_late2 = 16667;
/* A third undrawn one in a row, only while the game is still a VI late after two: content heavier
 * than one drawn frame in three can carry (Ring Shot doubles, four players with rings: simulated,
 * 68% of the game's speed and 70% of frames at its pace became 81% and 85%; the other modes the
 * same or better, doubles 5218 -> 5097 ms per 300 VIs). Never more than three in a row. */
static int64_t fs_late3 = 16667;
/* The open frame holds only a task drawn for its new images alone (fs_safe 2): nothing on the screen
 * yet, so the next task may still go undrawn (it counts as undrawn: at most two in a row). Until
 * 2026-12-16 the next one was always drawn, and those draws, late already, made the scheduler give
 * up the time in 2P Ring Shot. */
static int fs_open_alone;
static void fs_note(uint32_t key) {
    for (int i = 0; i < fs_ncur; i++) if (fs_cur[i] == key) return;
#ifdef MT_HOST
    if (getenv("MT_FS_TRACE")) fprintf(stderr, "FS img %08X\n", key);
#endif
    if (fs_ncur < FS_N) fs_cur[fs_ncur++] = key; else fs_cur_full = 1;
}
static int fs_known(uint32_t key) {
    for (int i = 0; i < fs_nprev; i++) if (fs_prev[i] == key) return 1;
    return 0;
}
/* The images the task's display list draws into, every branch followed (G_CULLDL not: more lists
 * walked, never fewer): 1 when all are the screen, the depth buffer or images the last drawn task
 * drew into too. 2 when the others are images drawn only now and then (Ring Shot's and the cups'
 * scores and the players' faces beside them, every second or so, then shown for many frames): new
 * ones (at most FS_NEW), drawn with no texture loaded before from a screen, the depth buffer or an
 * image this task drew into that is not new (left undrawn: TMEM is loaded as usual in such a task,
 * but nothing is read back from what was not drawn; a new image is drawn, so reading it is fine)
 * and, for 3D, with vertices loaded after the change of image; they are drawn alone, the
 * rest of the task left undrawn (fs_mute). Images drawn every frame and read back in the task (the
 * players' shadows, 64x64, drawn by the GE and then loaded as textures) are drawn too when such a
 * new image needs them (fs_src, found by a second walk). 0 otherwise (a transition's or the pause's
 * snapshot). */
#define FS_NEW 8
#define FS_SRC 4
static uint32_t fs_new[FS_NEW], fs_src[FS_SRC], fs_want[FS_SRC];
static int fs_nnew, fs_nsrc, fs_nwant;
static int fs_isnew(uint32_t key) {
    for (int i = 0; i < fs_nnew; i++) if (fs_new[i] == key) return 1;
    return 0;
}
static int fs_issrc(uint32_t key) {
    for (int i = 0; i < fs_nsrc; i++) if (fs_src[i] == key) return 1;
    return 0;
}
static int fs_walk(uint32_t pc) {
    uint32_t sg[16] = { 0 }, stack[18], half1 = 0, z = zimg, drawn[32], dkey[32];   /* drawn: the images drawn into so far */
    uint32_t muted = 0;                          /* bit k: drawn[k] drawn into as an image left undrawn alone */
    int sp = 0, ndrawn = 0, cur_new = 0, bad_load = 0, alone = 1;
    uint32_t ti = 0;                             /* the texture image set last */
    uint64_t vmask = 0;                          /* vertices loaded since the change to a new image */
    fs_nnew = 0; fs_nwant = 0;
#ifdef MT_HOST
    fs_awhy = 0; fs_bad_ti = 0;
#define FS_NOTALONE(c) do { if (alone && !fs_awhy) fs_awhy = c; alone = 0; } while (0)
#else
#define FS_NOTALONE(c) (alone = 0)
#endif
    #define FS_SEG(a) ((sg[((a) >> 24) & 0xF] + ((a) & 0x00FFFFFFu)) & 0x00FFFFFFu)
    for (uint32_t guard = 0; guard < 400000; guard++) {
        uint32_t w0 = P32(pc), w1 = P32(pc + 4);
        pc += 8;
        switch (w0 >> 24) {
        case 0x01:                                   /* G_VTX: its vertices, for 3D into a new image */
            if (cur_new) {
                int n = (w0 >> 12) & 0xFF, end = (w0 >> 1) & 0x7F;
                for (int i = end - n; i < end; i++) if (i >= 0 && i < 64) vmask |= 1ull << i;
            }
            break;
        case 0x05: case 0x06: case 0x07:             /* 3D into a new image: its vertices and texture loaded there */
            if (cur_new) {
                uint32_t i0 = ((w0 >> 16) & 0xFF) / 2, i1 = ((w0 >> 8) & 0xFF) / 2, i2 = (w0 & 0xFF) / 2;
                uint64_t need = 1ull << (i0 & 63) | 1ull << (i1 & 63) | 1ull << (i2 & 63);
                if ((w0 >> 24) != 0x05) need |= 1ull << ((((w1 >> 16) & 0xFF) / 2) & 63) | 1ull << ((((w1 >> 8) & 0xFF) / 2) & 63) | 1ull << (((w1 & 0xFF) / 2) & 63);
                if ((vmask & need) != need) FS_NOTALONE('v');
                if (bad_load) FS_NOTALONE('s');
            }
            break;
        case 0x04: if (sp == 0 && half1 == 0) break; pc = FS_SEG(half1); break;
        case 0xDB: if (((w0 >> 16) & 0xFF) == 0x06) sg[((w0 & 0xFFFF) / 4) & 15] = w1 & 0x00FFFFFFu; break;
        case 0xDE:
            if (((w0 >> 16) & 0xFF) == 0) { if (sp >= 18) return 0; stack[sp++] = pc; }
            pc = FS_SEG(w1);
            break;
        case 0xDF:
            if (sp == 0) return !fs_nnew ? 1 : alone ? 2 : 0;
            pc = stack[--sp];
            break;
        case 0xE1: half1 = w1; break;
        case 0xE4: case 0xE5: if (cur_new && bad_load) FS_NOTALONE('s'); pc += 16; break;
        case 0xF0: case 0xF3: case 0xF4: {           /* a load: from a screen or an image drawn here? */
            if (ti == z || scr_slot(ti) >= 0) bad_load = 1;
            for (int i = 0; i < ndrawn; i++)          /* a new one is drawn: fine; another, drawn too if needed */
                if (drawn[i] == ti && (muted >> i & 1)) {
                    bad_load = 1;
                    int k = 0; while (k < fs_nwant && fs_want[k] != dkey[i]) k++;
                    if (k == fs_nwant && fs_nwant < FS_SRC) fs_want[fs_nwant++] = dkey[i];
                }
#ifdef MT_HOST
            if (bad_load && !fs_bad_ti) { fs_bad_ti = ti; fs_bad_in = ndrawn ? drawn[ndrawn - 1] : 0; }
#endif
            break;
        }
        case 0xFD: ti = FS_SEG(w1); break;
        case 0xFE: z = FS_SEG(w1); break;
        case 0xFF: {
            uint32_t a = FS_SEG(w1), w = (w0 & 0xFFF) + 1, key = a | (w & 0x3FF) << 22;
            int k = 0;
            while (k < ndrawn && drawn[k] != a) k++;
            if (k == ndrawn) { if (ndrawn < 32) { dkey[ndrawn] = key; drawn[ndrawn++] = a; } else { FS_NOTALONE('d'); k = -1; } }
            cur_new = 0;
            if (a != z && !target_on_screen(a, w, (w0 >> 19) & 3, z)) {
                if (!fs_known(key)) {
#ifdef MT_HOST
                    fs_fail = key;
#endif
                    cur_new = 1; vmask = 0;
                    if (!fs_isnew(key)) { if (fs_nnew < FS_NEW) fs_new[fs_nnew++] = key; else FS_NOTALONE('m'); }
                } else if (fs_issrc(key)) { cur_new = 1; vmask = 0; }
                else if (k >= 0) muted |= 1u << k;
            } else if (k >= 0) muted |= 1u << k;
            break;
        }
        default: break;
        }
    }
    #undef FS_SEG
    #undef FS_NOTALONE
    return 0;
}
static int fs_safe(uint32_t pc) {
    fs_nsrc = 0;
    int ok = fs_walk(pc);
    if (ok == 0 && fs_nnew && fs_nwant) {             /* new images that read others drawn here: those drawn too */
        memcpy(fs_src, fs_want, sizeof(fs_src)); fs_nsrc = fs_nwant;
        ok = fs_walk(pc);
        if (ok != 2) fs_nsrc = 0;
    }
    return ok;
}
static int fs_skip(uint32_t dl) {
    if (fs_mode < 0) {
#ifdef MT_HOST
        const char* e = getenv("MT_FRAMESKIP");
        fs_mode = e && !strcmp(e, "force") ? 2 : e && !strcmp(e, "force2") ? 3 : e && !strcmp(e, "auto") ? 1 : 0;
        const char* l2 = getenv("MT_FS_LATE2");     /* test: another lateness for the second in a row (us; 50000 before) */
        if (l2) fs_late2 = atol(l2);
        const char* l3 = getenv("MT_FS_LATE3");     /* test: a third in a row from this lateness (us) */
        if (l3) fs_late3 = atol(l3);
#else
        fs_mode = 1;
#endif
        if (fs_mode) LOGI(LOG_GFX, "frames left undrawn when the game runs late (%s)", fs_mode == 2 ? "every other one that may go: test" :
                          fs_mode == 3 ? "two of every three that may go: test" : "once it is a VI late, at most two in a row (three while still a VI late)");
    }
    fs_why = 'm';
    if (!fs_mode || fs_nprev < 0 || fs_prev_full || (frame_open && !fs_open_alone)) { fs_why = 'o'; return 0; }
    if (fs_run >= 2) {
        fs_why = '2';
        if (fs_run >= 3 || fs_mode != 1 || !fs_late3 || sched_late_us() < fs_late3) return 0;   /* a third in a row only that late */
    }
    if (fs_mode == 1) {
        fs_why = 'q';
        if (fs_last_us < 12000) return 0;            /* a quick frame: little to gain */
        int64_t late = sched_late_us();
        fs_why = 'l';
        if (late < 16667) return 0;                  /* less than a VI late: drawn */
        if (fs_run >= 1 && late < fs_late2) return 0;   /* the second in a row */
    } else if (fs_run >= fs_mode - 1) return 0;
    int ok = fs_safe(dl);
#ifdef MT_HOST
    static int alone_off = -1;                       /* host MT_FS_ALONE=0: such tasks drawn whole, as before (to compare) */
    if (alone_off < 0) { const char* e = getenv("MT_FS_ALONE"); alone_off = e && *e == '0'; }
    if (ok == 2 && alone_off) ok = 0;
#endif
    fs_why = ok == 1 ? 's' : ok == 2 ? 'p' : 'n';
    return ok;
}
static void fs_drawn(uint64_t us, int alone) {   /* alone: only its new images drawn (undrawn, as to the screen) */
    memcpy(fs_prev, fs_cur, sizeof(fs_prev));
    fs_nprev = fs_ncur; fs_prev_full = fs_cur_full;
    fs_ncur = 0; fs_cur_full = 0;
    if (alone) fs_run++;
    else { fs_run = 0; fs_last_us = us; }
}

#ifdef MT_HOST
/* The PSP renderer's time for a task, from its work (MT_GFX_SLOW=psp): the counts the PSP logs
 * per window, taken before and after the task, through psp_cost.h. */
#include "psp_cost.h"
typedef struct { uint32_t cmds, vtx, tris, rects, batches, tmem_rec, tmem_now, gi_tris, mix, scr, dfill; uint64_t dec; } PspWork;
static PspWork psp_work(void) {
    PspWork w = { st.cmds, st.vtx, st.tris, st.rects, st.batches, st.tl_deferred, st.tl_eager, st.gi_tris, st.under,
                  st.scr_rows, st.depth_fills, st.tex_frame_new };
    return w;
}
static float psp_d(uint64_t a, uint64_t b) { return b > a ? (float)(b - a) : 0.0f; }   /* 0 if the counts were reset */
static uint32_t psp_cost_us(const PspWork* a) {
    PspWork b = psp_work();
    float us = PSP_COST_CONST + PSP_COST_CMDS * psp_d(a->cmds, b.cmds) + PSP_COST_VERTS * psp_d(a->vtx, b.vtx) +
               PSP_COST_TRIS * psp_d(a->tris, b.tris) + PSP_COST_RECTS * psp_d(a->rects, b.rects) +
               PSP_COST_BATCHES * psp_d(a->batches, b.batches) + PSP_COST_TMEM_REC * psp_d(a->tmem_rec, b.tmem_rec) +
               PSP_COST_TMEM_NOW * psp_d(a->tmem_now, b.tmem_now) + PSP_COST_GI_TRIS * psp_d(a->gi_tris, b.gi_tris) +
               PSP_COST_MIX * psp_d(a->mix, b.mix) + PSP_COST_SCR * psp_d(a->scr, b.scr) +
               PSP_COST_DFILL * psp_d(a->dfill, b.dfill) + PSP_COST_DEC_KB * psp_d(a->dec, b.dec) / 1024.0f;
    return us > 0 ? (uint32_t)us : 0;
}
#endif

/* ---------- frames shown at the game's pace ---------- */

/* A drawn frame goes on screen a fixed time after its game time (the real time of the VI its task
 * started at): the same delay for every frame, so the motion keeps the game's speed even when some
 * frames take longer to draw or are left undrawn (shown as soon as drawn, a late frame and the
 * quick ones after it rushed to catch up: the game looked sped up and jerky). The delay is whole
 * VIs (game times are on the VI grid, so every frame lands at the same point between vblanks),
 * enough for the slowest of the last 16 frames from its game time to drawn, plus half a VI: it
 * grows at once and drops one VI only after 16 frames in a row that would fit (each change is one
 * uneven step). At most 8 VIs: a slower frame (a transition) is shown when ready and does not
 * count (the delay, and so the controls' lag, would stay up for seconds after it). Host:
 * MT_PACE=asap shows each frame at the next vblank, as the PSP did before (to compare). */
#define PACE_VI 16667u
#define PACE_MAX_VIS 8u
#define PACE_MAX_US (PACE_MAX_VIS * PACE_VI)
static uint32_t pace_d[16];
static int pace_i, pace_mode = -1, pace_low;
static uint32_t pace_vis, pace_lat;
static uint64_t pace_due(uint64_t game_us, uint64_t ready_us) {
    if (pace_mode < 0) {
        pace_mode = 1;
#ifdef MT_HOST
        const char* e = getenv("MT_PACE");
        if (e && !strcmp(e, "asap")) pace_mode = 0;
#endif
        LOGI(LOG_GFX, "%s", pace_mode ? "frames shown at the game's pace: each the same whole number of VIs after its game time (enough for the last 16 frames, at most 8)"
                                      : "frames shown at the next vblank once drawn (test)");
    }
    if (!game_us || !pace_mode) return 0;
    uint64_t d = ready_us > game_us ? ready_us - game_us : 0;
    if (d < PACE_MAX_US) pace_d[pace_i++ & 15] = (uint32_t)d;   /* a slower one (a transition) is just late */
    uint32_t m = 0;
    for (int i = 0; i < 16; i++) if (pace_d[i] > m) m = pace_d[i];
    uint32_t need = (m + PACE_VI / 2 + PACE_VI - 1) / PACE_VI;
    if (need > PACE_MAX_VIS) need = PACE_MAX_VIS;
    if (need > pace_vis) { pace_vis = need; pace_low = 0; }
    else if (need < pace_vis) { if (++pace_low >= 16) { pace_vis--; pace_low = 0; } }
    else pace_low = 0;
    pace_lat = pace_vis * PACE_VI;
    return game_us + pace_lat;
}

/* What went on screen when (the backend reports it, on the PSP from its own thread), for the log:
 * between two frames shown, the game moved some VIs; on screen the frame before stayed as many VIs
 * (even), fewer (the motion rushed ahead) or more (it was held back). */
#define SHOWN_N 64
static struct { uint64_t game, shown; } shown_ring[SHOWN_N];
static volatile uint32_t shown_w, shown_r;
static uint64_t mo_game, mo_shown;
void gfx_shown(uint64_t game_us, uint64_t shown_us) {
    uint32_t w = shown_w;
    if (w - shown_r >= SHOWN_N) return;
    shown_ring[w % SHOWN_N].game = game_us; shown_ring[w % SHOWN_N].shown = shown_us;
    shown_w = w + 1;
}
static void motion_drain(void) {
    while (shown_r != shown_w) {
        uint64_t g = shown_ring[shown_r % SHOWN_N].game, s = shown_ring[shown_r % SHOWN_N].shown;
        shown_r++;
        if (!g || s < g) continue;
        uint32_t lat = (uint32_t)(s - g);
        st.mo_lat += lat;
        if (lat > st.mo_lat_max) st.mo_lat_max = lat;
        st.mo_n++;
        if (mo_shown && g > mo_game && s > mo_shown) {
            uint32_t dg = (uint32_t)((g - mo_game + 8333) / 16667), ds = (uint32_t)((s - mo_shown + 8341) / 16683);
            if (ds == dg) st.mo_even++; else if (ds < dg) st.mo_fast++; else st.mo_slow++;
        }
        mo_game = g; mo_shown = s;
    }
}

/* ---------- a notice over the stopped game (net.c) ---------- */
void gfx_notice(const uint32_t* img, int w, int h) {
    if (!inited || init_failed) return;
    int dw = (int)((float)w * kx + 0.5f), dh = (int)((float)h * ky + 0.5f);
    if (dw > GB_W) dw = GB_W;
    if (dh > GB_H) dh = GB_H;
    gb_notice(img, w, h, (GB_W - dw) / 2, (GB_H - dh) / 2, dw, dh);
}
void gfx_notice_off(void) { gb_notice_off(); }

/* ---------- tasks ---------- */

static void reset_rsp(void) {
    memset(seg, 0, sizeof(seg));
    mv_top = 0; mat_ident(&mv[0]); mat_ident(&proj); mp_dirty = lights_dirty = lookat_dirty = 1;
    geom = 0; nlights = 1; texs.on = 0;
    for (int i = 0; i < NV; i++) { vb[i].ver = 0; vb[i].rej = 0x7F; vb[i].clip = 0; }
    vlazy_reset();
    update_proj();
}

/* The floating-point operations the PSP's FPU traps on, by default (src/sched.c mt_fpe_check) */
void mt_fpe_check(const char* where, int tid);
static void gfx_run_task_body(uint32_t task);
void gfx_run_task(uint32_t task) { mt_fpe_check("game", sched_current_id()); gfx_run_task_body(task); mt_fpe_check("renderer", sched_current_id()); }
static void gfx_run_task_body(uint32_t task) {
    if (init_failed) return;
    g_gfx_phase = GPH_TASK;
    gi_dma_check();
    if (!inited) {
#ifdef MT_HOST
        const char* a = getenv("MT_ASPECT");                     /* wide (default), 43, stretch */
        if (a) aspect = !strcmp(a, "43") ? ASPECT_43 : !strcmp(a, "stretch") ? ASPECT_STRETCH : ASPECT_WIDE;
#endif
        if (gb_init() != 0) { init_failed = 1; LOGE(LOG_GFX, "the screen could not be set up: no graphics"); return; }
        inited = 1;
        LOGI(LOG_GFX, "renderer started (F3DEX2 on %s, %dx%d)",
#ifdef __psp__
             "the GE",
#else
             "the software renderer",
#endif
             GB_W, GB_H);
    }
#ifdef MT_HOST
    /* MT_GFX_SLOW=draw[,game[,spread]] (microseconds): the PSP's costs, for pacing tests on the Mac
     * (paced VIs only: MT_PACED). Every task first takes `game` (the game's and the audio's own CPU
     * per frame on the PSP, drawn or not); a drawn one then takes at least `draw` in all, give or
     * take up to `spread` (the same sequence every run: frames do not all cost the same).
     * MT_GFX_SLOW=psp[,game[,spread]]: `draw` is what the PSP's renderer takes for that task's own
     * work (psp_cost.h: fitted on PSP logs by tools/psp-sim/fit.py); spread 3 ms unless given; game,
     * unless given, the game's own CPU since the task before (every thread but this one and the
     * audio tasks', in thousands of the Mac's instructions) times PSP_GAME_K (host MT_SIM_GAME=k).
     * tools/psp-sim/run.sh plays the scenes this way against the standard. */
    static uint64_t slow_draw_us, slow_game_us, slow_spread_us, slow_draw_now, slow_game_c;
    static uint32_t slow_seed = 12345;
    static int slow_read, slow_model, slow_game_model;
    static float slow_game_k = PSP_GAME_K;
    static int64_t slow_jitter;
    if (!slow_read) {
        slow_read = 1;
        const char* e = getenv("MT_GFX_SLOW");
        if (e) {
            slow_model = !strncmp(e, "psp", 3);
            slow_draw_us = slow_model ? 1 : (uint64_t)atol(e);
            if (slow_model) { slow_game_model = 1; slow_spread_us = 3000; }
            const char* c = strchr(e, ',');
            if (c) { slow_game_us = (uint64_t)atol(c + 1); slow_game_model = 0; c = strchr(c + 1, ','); }
            if (c) slow_spread_us = (uint64_t)atol(c + 1);
            const char* k = getenv("MT_SIM_GAME");
            if (k) slow_game_k = (float)atof(k);
            if (slow_game_model)
                LOGI(LOG_GFX, "test: the game's own work before each task, %.3f us a thousand of the Mac's instructions; each drawn one what the PSP's renderer takes for its work (give or take %u ms)",
                     (double)slow_game_k, (unsigned)(slow_spread_us / 1000));
            else if (slow_model)
                LOGI(LOG_GFX, "test: each task takes %u ms of game time, each drawn one what the PSP's renderer takes for its work (give or take %u ms)",
                     (unsigned)(slow_game_us / 1000), (unsigned)(slow_spread_us / 1000));
            else
                LOGI(LOG_GFX, "test: each task takes %u ms of game time, each drawn one %u ms more (give or take %u: the PSP's costs)",
                     (unsigned)(slow_game_us / 1000), (unsigned)(slow_draw_us / 1000), (unsigned)(slow_spread_us / 1000));
        }
    }
    slow_draw_now = 0;
    if (slow_game_model) {
        extern int g_audio_tid;
        uint64_t c = perf_tcpu_except(sched_current_id(), g_audio_tid);
        slow_game_us = slow_game_c ? (uint64_t)(slow_game_k * (float)(c - slow_game_c) / 1000.0f) : 0;
        slow_game_c = c ? c : 1;
    }
    if (slow_draw_us && !plat_unpaced()) {
        slow_seed = slow_seed * 1103515245u + 12345u;
        slow_jitter = slow_spread_us ? (int64_t)((slow_seed >> 8) % (2 * slow_spread_us + 1)) - (int64_t)slow_spread_us : 0;
        slow_draw_now = (uint64_t)((int64_t)slow_draw_us + slow_jitter);
        uint64_t g0 = plat_time_us(); while (plat_time_us() - g0 < slow_game_us) { }
    }
    PspWork w0 = psp_work();
#endif
    motion_drain();
    audio_ai_early();
    uint64_t t0 = plat_time_us();
    g_gfx_phase = GPH_SKIP;
    uint32_t dl = (uint32_t)mt_xlat(A(rd32(task + 0x30))) & 0x1FFFFFFFu;
    int fs_s = fs_skip(dl);
#ifdef MT_HOST
    static int fs_tr = -1;
    if (fs_tr < 0) fs_tr = getenv("MT_FS_TRACE") != NULL;
    if (fs_tr) fprintf(stderr, "FS vi %u late %lld %c %08X %c %06X %06X\n", (unsigned)g_vi_count, (long long)sched_late_us(), fs_why, fs_why == 'n' ? fs_fail : 0, fs_awhy ? fs_awhy : '-', (unsigned)fs_bad_ti, (unsigned)fs_bad_in);
#endif
    if (fs_s == 1) {
        fs_run++; st.skipped++;
        if (fs_run == 2) st.skipped2++;
        st.skip_us += plat_time_us() - t0;
        g_gfx_phase = GPH_NONE;
        return;
    }
    fs_partial = fs_mute = fs_s == 2;                 /* its new images alone (fs_safe): the rest left undrawn */
    g_gfx_phase = GPH_TASK;
    aspect_update();
    if (!frame_open) {
        g_gfx_phase = GPH_GE;
        bound_gi = NULL;
        gb_begin(0xFF000000u);
        g_gfx_phase = GPH_DL;
        arena = gb_arena(&arena_cap); arena_used = 0;
        frame_open = 1; drew_screen = 0;
        layout2d = 0; frame_tris = 0; frame_rect_area = 0;
        color_ver++;
        state_dirty = 1; soft_dirty = 1;
        if (scis_x1 > scis_x0) set_scissor();
        if (vp_sx != 0) send_viewport();
    }
    reset_rsp();
    task_vi = g_vi_count;
#ifdef MT_HOST
    {
        static int from = -1, to = -1;
        if (from == -1) { const char* e = getenv("MT_GFX_TRACE"); from = -2; if (e) sscanf(e, "%d-%d", &from, &to); }
        trace_on = from >= 0 && (int)g_vi_count >= from && (int)g_vi_count <= to;
        if (trace_on) printf("TASK vi %u dl %06X\n", (unsigned)g_vi_count, (unsigned)dl);
    }
#endif
    off_task++;
    bad_addr = 0;
    uint32_t tris0 = st.tris, rects0 = st.rects;
#ifdef MT_HOST
    {   int on = 0; for (int k = 0; k < GT_N; k++) on += gt[k].on;
        if (on != gt_live) { fprintf(stderr, "gt_live %d but %d records on\n", gt_live, on); abort(); } }
#endif
    g_gfx_phase = GPH_DL;
    run_dl(dl);
    { uint32_t ldl = lobby_dl(); if (ldl) run_dl(ldl); }   /* the ad hoc window over the main menu (lobby.c) */
    if (sl.nowait) sl.on = sl.nowait = 0;   /* drawn into an image from the GE's picture: nothing left to read */
    sl_fill();                          /* the picture it points to is shown no more after this */
    flush_batch();
#ifdef MT_HOST
    {   /* MT_GI_DUMP=vi: the images the GE draws, as PPM files in the current directory (see gi_dump) */
        static int dump_vi = -2;
        if (dump_vi == -2) { const char* e = getenv("MT_GI_DUMP"); dump_vi = e ? atoi(e) : -1; }
        if (dump_vi >= 0 && (int)g_vi_count >= dump_vi) {
            dump_vi = -1;
            for (int i = 0; i < n_gi; i++) {
                Gi* g = &gis[i];
                if (!g->live) continue;
                char name[64]; snprintf(name, sizeof(name), "gi-%06X-%u-%d-h%d-d%d.ppm", (unsigned)g->addr, (unsigned)g->bpp * 8, i, g->t.h, g->dhi);
                FILE* f = fopen(name, "wb");
                if (!f) continue;
                fprintf(f, "P6 %d %d 255\n", g->w, g->t.h);
                for (int y = 0; y < g->t.h; y++) {
                    const uint16_t* r = gb_target_row(&g->t, y);
                    for (int x = 0; x < g->w; x++) {
                        uint32_t c = r[x]; uint8_t px[3];
                        if (g->t.psm == GB_PSM_4444) { px[0] = (uint8_t)((c & 15) * 17); px[1] = (uint8_t)((c >> 4 & 15) * 17); px[2] = (uint8_t)((c >> 8 & 15) * 17); }
                        else { px[0] = (uint8_t)((c & 31) << 3); px[1] = (uint8_t)((c >> 5 & 31) << 3); px[2] = (uint8_t)((c >> 10 & 31) << 3); }
                        fwrite(px, 1, 3, f);
                    }
                }
                fclose(f);
            }
            for (int i = 0; i < n_off; i++) {          /* the CPU's images too (N64 RGBA5551) */
                Off* o = &offs[i];
                if (!o->px || o->bpp != 2) continue;
                char name[64]; snprintf(name, sizeof(name), "off-%06X-%d.ppm", (unsigned)o->addr, (int)o->rows);
                FILE* f = fopen(name, "wb");
                if (!f) continue;
                fprintf(f, "P6 %u %u 255\n", (unsigned)o->width, (unsigned)o->rows);
                for (uint32_t y = 0; y < o->rows; y++)
                    for (uint32_t x = 0; x < o->width; x++) {
                        uint32_t c = *(const uint16_t*)(o->px + ((y * o->width + x) * 2 ^ 2)); uint8_t px[3];
                        px[0] = (uint8_t)((c >> 11 & 31) << 3); px[1] = (uint8_t)((c >> 6 & 31) << 3); px[2] = (uint8_t)((c >> 1 & 31) << 3);
                        fwrite(px, 1, 3, f);
                    }
                fclose(f);
            }
        }
    }
#endif
    if (bad_addr) LOG_N(10, LV_WARN, LOG_GFX, "read outside RDRAM at 0x%08X (display list 0x%06X, command %08X:%08X, texture image 0x%06X %u wide size %u, drawing into 0x%06X, phase %u)", (unsigned)bad_addr, (unsigned)dl,
                        (unsigned)bad_cmd_w0, (unsigned)bad_cmd_w1, (unsigned)bad_t.addr, (unsigned)bad_t.width, (unsigned)bad_t.siz, (unsigned)cimg.addr, (unsigned)bad_phase);
    /* TMEM as the task left it: loads still only recorded are done now, while the RAM they read is
     * what it was (the next task may find the game's buffers changed). At most 4 KB. */
    g_gfx_phase = GPH_TASK;
    tmem_sync_all();
    tl_n = 0;                                        /* and what TMEM holds is known by its bytes only */
    int alone = fs_partial;
    if (alone) {                                     /* not shown: the frame stays open, a later task is drawn on it */
        fs_partial = fs_mute = 0;
        st.skipped++; st.skipped_alone++;
        fs_open_alone = 1;
    } else {
        fs_open_alone = 0;
        if (st.tris != tris0 || st.rects != rects0) drew_screen = 1;
    }
#ifdef MT_HOST
    if (slow_draw_now && slow_model) {
        int64_t us = (int64_t)psp_cost_us(&w0) + slow_jitter;
        slow_draw_now = us > 1000 ? (uint64_t)us : 1000;
    }
    while (slow_draw_now && plat_time_us() - t0 < slow_draw_now) {      /* MT_GFX_SLOW: the PSP's drawing */
        uint64_t tp = plat_time_us() + 5000;
        while (plat_time_us() < tp && plat_time_us() - t0 < slow_draw_now) { }
        audio_ai_early();                                                /* as every 1024 commands on the PSP */
    }
#endif
    if (drew_screen) {
        st.menu_frames += (uint32_t)layout2d;
        if ((uint32_t)arena_used > st.arena_peak) st.arena_peak = (uint32_t)arena_used;
        g_gfx_phase = GPH_END;
        if (bound_gi) bind_to(NULL);
        uint64_t game_us = sched_vi_time_us(task_vi);
        gb_present(pace_due(game_us, plat_time_us()), game_us);
        pic_scr = cur_scr;
        frame_open = 0;
        st.frames++;
    }
    st.tasks++;
    st.us += plat_time_us() - t0;
#ifdef MT_HOST
    if (fs_tr) { PspWork w1 = psp_work();
        fprintf(stderr, "FS drawn %llu us psp %llu tris %u rects %u batches %u tmemrec %u dec %u mix %u gi %u\n", (unsigned long long)(plat_time_us() - t0), (unsigned long long)slow_draw_now,
                w1.tris - w0.tris, w1.rects - w0.rects, w1.batches - w0.batches, w1.tmem_rec - w0.tmem_rec, (unsigned)((w1.dec - w0.dec) / 1024), w1.mix - w0.mix, w1.gi_tris - w0.gi_tris); }
#endif
    fs_drawn(plat_time_us() - t0, alone);
    g_gfx_phase = GPH_NONE;
}

int gfx_active(void) { return inited && !init_failed; }

#if MT_PROF
#define GPH_HOW "of 1 ms"
#else
#define GPH_HOW "at vblanks"
#endif
static const char* const gph_name[GPH_N] = { "between tasks", "display list", "vertices", "matrices", "triangles", "rectangles",
                                             "state", "texture lookup", "texture decode", "TMEM loads", "GE calls", "end of frame (GE wait)",
                                             "vertex colours", "texture hashing", "images drawn by the CPU", "deciding to leave a frame undrawn",
                                             "changes of the image drawn into", "start and end of tasks" };
/* What the renderer is doing, for the watchdog (another thread: a snapshot, maybe torn). */
void gfx_where(char* buf, int n) {
    unsigned ph = g_gfx_phase;
    snprintf(buf, (size_t)n, "%s, command %08X:%08X, drawing into 0x%06X%s, texture image 0x%06X, %u tasks drawn",
             ph < GPH_N ? gph_name[ph] : "?", (unsigned)cur_w0, (unsigned)cur_w1, (unsigned)cimg.addr,
             on_screen ? " (the screen)" : "", (unsigned)timg.addr, (unsigned)st.tasks);
}

/* The 4:3 picture's width over the screen's in wide mode (0.756 on the PSP), a little less so the
 * test keeps what is right at the edges: 1 when the 3D is shown 4:3 or stretched. Fixed for the
 * whole run (read by the game thread: no renderer state, the same on both PSPs). */
float gfx_cull_x_scale(void) {
    static float k;
    if (k == 0) {
        int a = ASPECT_WIDE;
#ifdef MT_HOST
        const char* e = getenv("MT_ASPECT");
        if (e) a = !strcmp(e, "43") ? ASPECT_43 : !strcmp(e, "stretch") ? ASPECT_STRETCH : ASPECT_WIDE;
#endif
        k = a == ASPECT_WIDE ? (float)GB_H * (4.0f / 3.0f) / (float)GB_W * 0.97f : 1.0f;
        if (k > 1.0f) k = 1.0f;
        LOGI(LOG_GFX, "the game's visibility test widened for the wide screen: horizontal factor x %.3f", (double)k);
    }
    return k;
}

void gfx_report(void) {
    if (!st.tasks) return;
    LOGI(LOG_PERF, "GFX %u tasks, %u frames shown (%u with a 2D layout: 3D kept in 4:3), %u.%u ms per task; %u commands, %u vertices, %u triangles (%u culled, %u outside, %u clipped), %u rectangles, %u batches",
         (unsigned)st.tasks, (unsigned)st.frames, (unsigned)st.menu_frames, (unsigned)(st.us / st.tasks / 1000), (unsigned)(st.us / st.tasks / 100 % 10),
         (unsigned)st.cmds, (unsigned)st.vtx, (unsigned)st.tris, (unsigned)st.culled, (unsigned)st.rejected, (unsigned)st.clipped,
         (unsigned)st.rects, (unsigned)st.batches);
    LOGI(LOG_PERF, "GFX textures: %u decoded, %u cache hits, cache %u KB (peak %u KB, %u evicted so far); vertices per frame peak %u of %d (full %u times); bad commands %u; vertex colours through the full combiner %u",
         (unsigned)st.tex_decoded, (unsigned)st.tex_hits, (unsigned)(tex_total >> 10), (unsigned)(st.tex_bytes_peak >> 10), (unsigned)tex_evictions,
         (unsigned)st.arena_peak, arena_cap, (unsigned)st.arena_full, (unsigned)st.bad_cmd, (unsigned)st.color_full);
    LOGI(LOG_PERF, "GFX TMEM: %u loads only recorded (%u copied later, read by the CPU; %u never needed), %u copied at once; textures found by what was loaded %u, by TMEM bytes %u (+%u from the screen or images); sources hashed in full %u, checked by 16 words %u%s",
         (unsigned)st.tl_deferred, (unsigned)st.tl_applied, (unsigned)st.tl_dropped, (unsigned)st.tl_eager, (unsigned)st.tex_srckey, (unsigned)st.tex_key_mixed, (unsigned)st.tex_key_vol,
         (unsigned)st.tl_hashed, (unsigned)st.tl_sampled, tl_verify > 0 ? (st.tl_stale ? " (VERIFY: some missed a change)" : " (verify: none missed a change)") : "");
    if (tl_verify > 0 && st.tl_stale) LOGI(LOG_PERF, "GFX TMEM verify: %u sampled checks missed a change the CPU made", (unsigned)st.tl_stale);
    if (st.tmem_wrap_rects || st.tmem_rows_skipped)
        LOGI(LOG_PERF, "GFX TMEM past its end: %u rectangles drawn from rows that wrapped to its start, %u rows of longer loads not read (loaded over)",
             (unsigned)st.tmem_wrap_rects, (unsigned)st.tmem_rows_skipped);
    LOGI(LOG_PERF, "GFX textures used by one frame: peak %u KB of %u KB; %u KB decoded into the cache in this window; %u made from the screen or the CPU's images (%u KB, %u waits for the GE)",
         (unsigned)(st.tex_frame_peak >> 10), (unsigned)((1u << POOL_ORDER) >> 10), (unsigned)(st.tex_frame_new >> 10),
         (unsigned)st.tex_ring, (unsigned)(st.ring_bytes >> 10), (unsigned)st.ring_waits);
    if (st.under || st.under_missed)
        LOGI(LOG_PERF, "GFX effects that mix the screen under them: %u drawn with GE blending (%u with the mix already worked out), %u not drawn yet",
             (unsigned)st.under, (unsigned)st.under_memo, (unsigned)st.under_missed);
    if (st.rb_px) LOGI(LOG_PERF, "GFX pixels the game copied from the screen: %u (the GE finished early for it %u times)", (unsigned)st.rb_px, (unsigned)gb_mid_syncs);
    if (st.scr_rows) LOGI(LOG_PERF, "GFX screen lines copied onto the screen: %u drawn by the GE straight from the picture, %u loads also copied into TMEM for the CPU",
                          (unsigned)st.scr_rows, (unsigned)st.scr_fills);
    if (st.scr_other) LOGI(LOG_PERF, "GFX copies of another screen read a picture of a different N64 frame (that frame undrawn): %u (%u rows)",
                           (unsigned)st.scr_other, (unsigned)st.scr_other_rows);
    gb_mid_syncs = 0;
    if (st.off_rects || st.offscreen || st.off_reads || st.off_tris)
        LOGI(LOG_PERF, "GFX images the game uses as textures: %u rectangles drawn by the CPU (%u pixels), %u TMEM words read back; %u rectangles not emulated (copies of the screen); 3D drawn into images (shadows): %u triangles not drawn yet",
             (unsigned)st.off_rects, (unsigned)st.off_px, (unsigned)st.off_reads, (unsigned)st.offscreen, (unsigned)st.off_tris);
    if (st.gi_tris || st.gi_rects || st.gi_loads || st.gi_spills)
        LOGI(LOG_PERF, "GFX images drawn by the GE in VRAM: %u triangles, %u rectangles, %u loads from them, %u draws textured straight from VRAM, %u read back by the CPU (%u rows); %u depth-buffer fills into its scratch image, %u fills through another view; %u DMAs over them, %u rows the game rewrote under them, %u images written all over (freed); %u KB of VRAM free",
             (unsigned)st.gi_tris, (unsigned)st.gi_rects, (unsigned)st.gi_loads, (unsigned)st.gi_tex, (unsigned)st.gi_spills, (unsigned)st.gi_spill_rows,
             (unsigned)st.gi_zfills, (unsigned)st.gi_alias_fills, (unsigned)st.gi_dma_drops, (unsigned)st.gi_ram_rows, (unsigned)st.gi_ram_again, (unsigned)(gb_target_free_bytes() >> 10));
    if (st.gi_scis_clamped)
        LOGI(LOG_PERF, "GFX scissor changes kept inside the image drawn into (the game's went past it, into other images' VRAM on the PSP): %u", (unsigned)st.gi_scis_clamped);
    if (st.pass2_tris || st.pass2_skipped)
        LOGI(LOG_PERF, "GFX two textures: %u triangles drawn again to multiply by the second texture, %u batches left with the first only (blended or cut out)",
             (unsigned)st.pass2_tris, (unsigned)st.pass2_skipped);
    if (st.vtx_wait)
        LOGI(LOG_PERF, "GFX vertices in loads wholly outside one side of the view: %u not transformed (%.0f%% of all), %u of them transformed later for a triangle",
             (unsigned)st.vtx_wait, st.vtx ? 100.0 * st.vtx_wait / st.vtx : 0.0, (unsigned)st.vtx_late);
    if (st.off_idle_rects || st.vtx_hidden || st.depth_fills || st.stale_tris || st.wide_rects)
        LOGI(LOG_PERF, "GFX work left out: %u rectangles into images nothing reads, %u vertices of 3D drawn into images (not transformed), %u screen triangles that used one of those vertices; %u partial depth fills, %u full-width pictures carried to the wide screen's edges",
             (unsigned)st.off_idle_rects, (unsigned)st.vtx_hidden, (unsigned)st.stale_tris, (unsigned)st.depth_fills, (unsigned)st.wide_rects);
    if (st.past_end) LOGI(LOG_PERF, "GFX texture bytes loaded from past the end of the 4 MB of RAM (read as zeros, as on the console): %u", (unsigned)st.past_end);
    if (st.skipped) LOGI(LOG_PERF, "GFX frames left undrawn to keep the game at its speed: %u, %u of them right after another, %u with only the images the game draws now and then (the TV kept the frame before; %u.%u ms to decide)",
                         (unsigned)st.skipped, (unsigned)st.skipped2, (unsigned)st.skipped_alone, (unsigned)(st.skip_us / 1000), (unsigned)(st.skip_us / 100 % 10));
#ifdef __psp__
    LOGI(LOG_PERF, "GFX GE: waited %u.%u ms per frame for it to finish; display list peak %u KB, restarts %u, triangles dropped %u",
         (unsigned)(st.frames ? gb_sync_us / st.frames / 1000 : 0), (unsigned)(st.frames ? gb_sync_us / st.frames / 100 % 10 : 0),
         (unsigned)(gb_list_peak >> 10), (unsigned)gb_list_restarts, (unsigned)gb_dropped);
    gb_sync_us = 0; gb_list_restarts = 0; gb_dropped = 0;
    if (gb_ge_resets) LOGW(LOG_GFX, "the GE was stopped %u times so the game could go on (it never finished a frame: see the error above)", (unsigned)gb_ge_resets);
    gb_ge_resets = 0;
#endif
    motion_drain();
    if (st.mo_n)
        LOGI(LOG_PERF, "GFX motion: of %u frames on screen, %u moved at the game's speed, %u rushed ahead, %u held back; on screen %u ms after their game time (at most %u; delay now %u ms); %u.%u ms waiting for the frame before, %u replaced unseen",
             (unsigned)st.mo_n, (unsigned)st.mo_even, (unsigned)st.mo_fast, (unsigned)st.mo_slow, (unsigned)(st.mo_lat / st.mo_n / 1000),
             (unsigned)(st.mo_lat_max / 1000), (unsigned)(pace_lat / 1000), (unsigned)(gb_hold_us / 1000), (unsigned)(gb_hold_us / 100 % 10), (unsigned)gb_replaced);
    gb_hold_us = 0; gb_replaced = 0;
    if (gb_wrong_target) {
        LOGW(LOG_GFX, "%u frames ended with the GE drawing into another of the three pictures (they flicker)", (unsigned)gb_wrong_target);
        gb_wrong_target = 0;
    }
    {   /* samples while the renderer ran, by what it was doing: the profiling build's sampler
         * every 1 ms, else the PSP's frame thread at every vblank (none on the Mac) */
        const char* const* name = gph_name;
        uint32_t tot = 0;
        for (int i = 1; i < GPH_N; i++) tot += g_gfx_phase_samples[i];
        if (tot) {
            char buf[400]; int n = 0;
            for (int i = 1; i < GPH_N; i++)
                if (g_gfx_phase_samples[i] && n < (int)sizeof(buf) - 48)
                    n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%s%s %u%%", n ? ", " : "", name[i],
                                  (unsigned)((g_gfx_phase_samples[i] * 100 + tot / 2) / tot));
            LOGI(LOG_PERF, "GFX time split (%u samples %s): %s", (unsigned)tot, GPH_HOW, buf);
        }
        memset(g_gfx_phase_samples, 0, sizeof(g_gfx_phase_samples));
    }
    uint32_t peak = st.tex_bytes_peak;
    memset(&st, 0, sizeof(st));
    st.tex_bytes_peak = peak;
}

#ifdef MT_HOST
/* An image the GE draws, as a PPM: its colours, then (right of them) its alpha as grey. */
static void gi_dump(const Gi* g, const char* name) {
    FILE* f = fopen(name, "wb");
    if (!f) return;
    fprintf(f, "P6 %d %d 255\n", g->w * 2, g->t.h);
    for (int y = 0; y < g->t.h; y++) {
        const uint16_t* r = gb_target_row(&g->t, y);
        for (int half = 0; half < 2; half++)
            for (int x = 0; x < g->w; x++) {
                uint32_t c = r[x]; uint8_t px[3];
                if (g->t.psm == GB_PSM_4444) {
                    if (half) px[0] = px[1] = px[2] = (uint8_t)((c >> 12) * 17);
                    else { px[0] = (uint8_t)((c & 15) * 17); px[1] = (uint8_t)((c >> 4 & 15) * 17); px[2] = (uint8_t)((c >> 8 & 15) * 17); }
                } else {
                    if (half) px[0] = px[1] = px[2] = (c >> 15) ? 255 : 0;
                    else { px[0] = (uint8_t)((c & 31) << 3); px[1] = (uint8_t)((c >> 5 & 31) << 3); px[2] = (uint8_t)((c >> 10 & 31) << 3); }
                }
                fwrite(px, 1, 3, f);
            }
    }
    fclose(f);
}
#endif
