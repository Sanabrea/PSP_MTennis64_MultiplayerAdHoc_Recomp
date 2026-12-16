/* Software renderer for the Mac test build: does what gfx_gu.c asks of the PSP's GE (same
 * projection, viewport, depth, texture functions, alpha test and blending) into a 480x272 image,
 * so screenshots taken here show what the PSP will draw.
 *
 *   MT_SHOTS="600,1500,..."   PNG of the first frame shown at or after each VI (shot-<VI>.png)
 *   MT_SHOT_EVERY=n           a PNG every n VIs
 * Files go to the run folder (MT_DIR). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "rt.h"
#include "gfx_be.h"
#include "gfx.h"

static uint32_t fb[GB_W * GB_H];        /* 0xAABBGGRR */
/* where draws go: the screen (fb, with depth) or an image (gb_target_bind), in its own format */
static void* cb = fb;
#define TB_BYTES 983040u
static uint8_t* tbv;                    /* TB_BYTES + slack past the end (the PSP's VRAM mirror) */
static int cb_stride = GB_W, cb_w = GB_W, cb_h = GB_H, cb_psm = GB_PSM_8888, cb_screen = 1;
static uint16_t zb[GB_W * GB_H];
static GbVertex arena[65535];
static GbState S;
static float P[16];
static float vcx, vcy, vhw, vhh;
static int sx0, sy0, sx1 = GB_W, sy1 = GB_H;
static uint32_t frames;
uint64_t gb_sync_us;
uint32_t gb_list_peak, gb_list_restarts, gb_dropped, gb_mid_syncs, gb_wrong_target, gb_ge_resets;
volatile uint64_t gb_sync_since;
void gb_ge_unstick(char* buf, int n) { if (n > 0) buf[0] = 0; }

static uint32_t shown[GB_W * GB_H];
static uint32_t shot_list[64];
static int shot_n, shot_i;
static uint32_t shot_every, shot_next;
static int null_raster;                 /* MT_GFX_NULL: measure gfx.c alone (nothing is drawn) */

int gb_init(void) {
    const char* s = getenv("MT_SHOTS");
    while (s && *s && shot_n < 64) {
        shot_list[shot_n++] = (uint32_t)strtoul(s, (char**)&s, 10);
        while (*s == ',' || *s == ' ') s++;
    }
    if (getenv("MT_SHOT_EVERY")) shot_every = (uint32_t)atoi(getenv("MT_SHOT_EVERY"));
    shot_next = getenv("MT_SHOT_FROM") ? (uint32_t)atoi(getenv("MT_SHOT_FROM")) : shot_every;   /* MT_SHOT_FROM=vi: the first one */
    null_raster = getenv("MT_GFX_NULL") != NULL;
    return 0;
}

void gb_text_mode(void) {}
uint32_t gb_frame(void) { return frames; }
void gb_texture_ready(const void* p, int bytes) { (void)p; (void)bytes; }
GbVertex* gb_arena(int* capacity) { *capacity = (int)(sizeof(arena) / sizeof(arena[0])); return arena; }

static void pace_begin(void);
void gb_begin(uint32_t clear) {
    pace_begin();
    gb_target_bind(NULL);
    for (int i = 0; i < GB_W * GB_H; i++) fb[i] = clear;
    memset(zb, 0, sizeof(zb));
}
void gb_clear_depth(void) { memset(zb, 0, sizeof(zb)); }
void gb_fill_depth(int x0, int y0, int x1, int y1, float z) {
    if (x0 < sx0) x0 = sx0;
    if (y0 < sy0) y0 = sy0;
    if (x1 > sx1) x1 = sx1;
    if (y1 > sy1) y1 = sy1;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) zb[y * GB_W + x] = (uint16_t)z;
}
void gb_viewport(float cx, float cy, float hw, float hh) { vcx = cx; vcy = cy; vhw = hw; vhh = hh; }
static int scis_req[4] = { 0, 0, GB_W, GB_H };
void gb_scissor(int x0, int y0, int x1, int y1) {
    scis_req[0] = x0; scis_req[1] = y0; scis_req[2] = x1; scis_req[3] = y1;
    sx0 = x0 < 0 ? 0 : x0; sy0 = y0 < 0 ? 0 : y0;
    sx1 = x1 > cb_w ? cb_w : x1; sy1 = y1 > cb_h ? cb_h : y1;
    if (!cb_screen) {
        /* As the GE: an image's bounds stop nothing, only the scissor. Columns past its width are
         * the next row's, rows past its height the next image's VRAM (up to the end of VRAM). */
        int bpp = cb_psm == GB_PSM_8888 ? 4 : 2;
        int rows_left = (int)((TB_BYTES - (uint32_t)((uint8_t*)cb - tbv)) / (uint32_t)(cb_stride * bpp)) - 1;
        sx1 = x1 > GB_W ? GB_W : x1;
        sy1 = y1 > GB_H ? GB_H : y1;
        if (sy1 > rows_left) sy1 = rows_left;
    }
    if (sx1 < sx0) sx1 = sx0;
    if (sy1 < sy0) sy1 = sy0;
}

/* ---------- images drawn into (the PSP keeps them in VRAM) ---------- */

/* Laid out as on the PSP: one block of VRAM after the pictures and depth (first fit, 256-byte
 * steps), never cleared: it starts with noise (MT_VRAM_NOISE=0: zeros) and keeps what freed images
 * left, so a read past what was drawn or uploaded shows here as it would on the PSP. */
#define TB_N 48
static uint32_t tb_off[TB_N], tb_len[TB_N];
static int tb_n;
static void tb_init(void) {
    if (tbv) return;
    tbv = malloc(TB_BYTES + (1u << 20));
    const char* e = getenv("MT_VRAM_NOISE");
    if (e && !strcmp(e, "0")) { memset(tbv, 0, TB_BYTES + (1u << 20)); return; }
    uint32_t r = 0x12345678u;
    for (uint32_t i = 0; i < TB_BYTES + (1u << 20); i += 4) { r = r * 1664525u + 1013904223u; memcpy(tbv + i, &r, 4); }
}
int gb_target_new(GbTarget* t, int stride, int h, int psm) {
    tb_init();
    uint32_t bytes = (uint32_t)(stride * h * (psm == GB_PSM_8888 ? 4 : 2)), at = 0;
    int k = 0;
    for (; k < tb_n; k++) {
        if (tb_off[k] >= at + bytes) break;
        at = (tb_off[k] + tb_len[k] + 255) & ~255u;
    }
    if (tb_n == TB_N || at + bytes > TB_BYTES) return -1;
    memmove(&tb_off[k + 1], &tb_off[k], (size_t)(tb_n - k) * sizeof(tb_off[0]));
    memmove(&tb_len[k + 1], &tb_len[k], (size_t)(tb_n - k) * sizeof(tb_len[0]));
    tb_off[k] = at; tb_len[k] = bytes; tb_n++;
    t->px = tbv + at; t->stride = stride; t->h = h; t->psm = psm;
    return 0;
}
void gb_target_free(GbTarget* t) {
    if (!t->px) return;
    uint32_t at = (uint32_t)((uint8_t*)t->px - tbv);
    for (int k = 0; k < tb_n; k++)
        if (tb_off[k] == at) {
            memmove(&tb_off[k], &tb_off[k + 1], (size_t)(tb_n - k - 1) * sizeof(tb_off[0]));
            memmove(&tb_len[k], &tb_len[k + 1], (size_t)(tb_n - k - 1) * sizeof(tb_len[0]));
            tb_n--;
            break;
        }
    t->px = NULL;
}
uint32_t gb_target_free_bytes(void) {
    uint32_t used = 0;
    for (int k = 0; k < tb_n; k++) used += tb_len[k];
    return TB_BYTES - used;
}
void gb_target_bind(const GbTarget* t) {
    if (t) { cb = t->px; cb_stride = t->stride; cb_w = t->stride; cb_h = t->h; cb_psm = t->psm; cb_screen = 0; }
    else { cb = fb; cb_stride = GB_W; cb_w = GB_W; cb_h = GB_H; cb_psm = GB_PSM_8888; cb_screen = 1; }
    gb_scissor(scis_req[0], scis_req[1], scis_req[2], scis_req[3]);
}
void gb_target_put(const GbTarget* t, int y0, int y1, const void* rows) {
    int bpp = t->psm == GB_PSM_8888 ? 4 : 2;
    memcpy((uint8_t*)t->px + (size_t)(y0 * t->stride * bpp), rows, (size_t)((y1 - y0) * t->stride * bpp));
}
const void* gb_target_row(const GbTarget* t, int y) {
    return (const uint8_t*)t->px + (size_t)(y * t->stride * (t->psm == GB_PSM_8888 ? 4 : 2));
}
void gb_projection(const float m[16]) { memcpy(P, m, sizeof(P)); }
void gb_state(const GbState* s) { S = *s; }

/* ---------- PNG ---------- */

static void put32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void chunk(FILE* f, const char* type, const uint8_t* data, uint32_t n) {
    uint8_t h[8]; put32(h, n); memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    if (n) fwrite(data, 1, n, f);
    uint32_t crc = (uint32_t)crc32(0, (const Bytef*)type, 4);
    if (n) crc = (uint32_t)crc32(crc, data, n);
    uint8_t c[4]; put32(c, crc); fwrite(c, 1, 4, f);
}
static void write_png_of(const char* path, const uint32_t* px) {
    static uint8_t raw[GB_H * (1 + GB_W * 3)];
    uint8_t* p = raw;
    for (int y = 0; y < GB_H; y++) {
        *p++ = 0;
        for (int x = 0; x < GB_W; x++) { uint32_t c = px[y * GB_W + x]; *p++ = c; *p++ = c >> 8; *p++ = c >> 16; }
    }
    uLongf zn = compressBound(sizeof(raw));
    uint8_t* z = malloc(zn);
    if (!z || compress2(z, &zn, raw, sizeof(raw), 6) != Z_OK) { free(z); return; }
    FILE* f = fopen(path, "wb");
    if (!f) { free(z); return; }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ihdr[13]; put32(ihdr, GB_W); put32(ihdr + 4, GB_H);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z, (uint32_t)zn);
    chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(z);
}

static void write_png(const char* path) { write_png_of(path, fb); }

/* A notice over the stopped game (net.c): blended into a copy of the picture on screen; with
 * MT_NOTICE_SHOTS each one shown is also a PNG (notice-<VI>-<n>.png), for the Mac's checks. */
static uint32_t nt_pic[GB_W * GB_H];
static int nt_count;
void gb_notice(const uint32_t* img, int w, int h, int x0, int y0, int dw, int dh) {
    if (!frames || dw <= 0 || dh <= 0) return;
    memcpy(nt_pic, shown, sizeof nt_pic);
    for (int y = 0; y < dh; y++) {
        int py = y0 + y;
        if (py < 0 || py >= GB_H) continue;
        const uint32_t* row = img + (y * h / dh) * w;
        for (int x = 0; x < dw; x++) {
            int px = x0 + x;
            if (px < 0 || px >= GB_W) continue;
            uint32_t s = row[x * w / dw], a = s >> 24, d = nt_pic[py * GB_W + px];
            if (!a) continue;
            uint32_t r = ((s >> 16 & 255) * a + (d & 255) * (255 - a)) / 255, g = ((s >> 8 & 255) * a + (d >> 8 & 255) * (255 - a)) / 255,
                     b = ((s & 255) * a + (d >> 16 & 255) * (255 - a)) / 255;
            nt_pic[py * GB_W + px] = 0xFF000000u | b << 16 | g << 8 | r;
        }
    }
    if (getenv("MT_NOTICE_SHOTS") && nt_count < 40) {
        char path[400];
        snprintf(path, sizeof(path), "%s/notice-%05u-%02d.png", plat_dir(), (unsigned)g_vi_count, nt_count++);
        write_png_of(path, nt_pic);
        LOGI(LOG_GFX, "notice picture %s", path);
    }
}
void gb_notice_off(void) {}

const void* gb_drawn(int* stride) { *stride = GB_W; return fb; }
int gb_picture_psm(void) { return GB_PSM_8888; }
const void* gb_picture(int drawn, int* stride) {
    if (!drawn && !frames) return NULL;
    *stride = GB_W;
    return drawn ? fb : shown;
}
const void* gb_row(const void* p, int n) { (void)n; return p; }
void gb_wait_gpu(void) {}
const void* gb_shown(int* stride) {
    if (!frames) return NULL;
    *stride = GB_W;
    return shown;
}

/* When each frame would go on screen on the PSP (paced runs only: MT_PACED), for the motion
 * statistics: vblanks every 16683 us (59.94 Hz). A frame with a time goes on at the vblank nearest
 * it; two frames may wait, as on the PSP (gfx_gu.c): the next frame's start waits here, the game
 * held back the same, while both still wait. Without a time it goes on at the next vblank; the
 * PSP's earlier code did that with no waiting, so a frame finished before the vblank replaced the
 * one before (MT_PACE=asap: as then). */
#define VBL_US 16683
uint64_t gb_hold_us;
uint32_t gb_replaced;
static uint64_t vbl0, q_at[2], q_game[2];  /* the frames waiting: the vblank each goes on at, its game time */
static int q_n;
static uint64_t vbl_after(uint64_t t) { return vbl0 + ((t - vbl0) / VBL_US + 1) * VBL_US; }
static void q_retire(uint64_t now) {       /* those whose vblank has come are on screen */
    while (q_n && q_at[0] <= now) {
        gfx_shown(q_game[0], q_at[0]);
        q_at[0] = q_at[1]; q_game[0] = q_game[1]; q_n--;
    }
}
static void pace_sim(uint64_t due, uint64_t game) {
    uint64_t now = plat_time_us();
    if (!vbl0) vbl0 = now;
    q_retire(now);
    uint64_t last = q_n ? q_at[q_n - 1] : 0, at;
    if (due) {
        uint64_t from = due > now + VBL_US / 2 ? due - VBL_US / 2 : now;
        at = vbl_after(from > now ? from - 1 : now);
        if (last && at <= last) at = last + VBL_US;
    } else {
        at = vbl_after(now);
        if (last && last == at) { gb_replaced++; q_n--; }   /* not shown: this one took its vblank */
    }
    if (q_n >= 2) { gb_replaced++; q_at[0] = q_at[1]; q_game[0] = q_game[1]; q_n--; }   /* (pace_begin keeps one free) */
    q_at[q_n] = at; q_game[q_n] = game; q_n++;
}
/* A frame starts: a picture to draw into, so at most one frame may still wait. */
static void pace_begin(void) {
    if (!vbl0) return;
    uint64_t now = plat_time_us();
    q_retire(now);
    if (q_n < 2) return;
    uint8_t ph = g_gfx_phase;
    g_gfx_phase = GPH_END;
    if (q_at[0] > now) { gb_hold_us += q_at[0] - now; while (plat_time_us() < q_at[0]) { } }
    q_retire(q_at[0]);
    g_gfx_phase = ph;
}

void gb_present(uint64_t due_us, uint64_t game_us) {
    if (game_us) pace_sim(due_us, game_us);
    frames++;
    memcpy(shown, fb, sizeof(shown));
    int shoot = 0;
    while (shot_i < shot_n && g_vi_count >= shot_list[shot_i]) { shot_i++; shoot = 1; }
    if (shot_every && g_vi_count >= shot_next) { shoot = 1; while (shot_next <= g_vi_count) shot_next += shot_every; }
    if (shoot) {
        char path[400];
        snprintf(path, sizeof(path), "%s/shot-%05u.png", plat_dir(), (unsigned)g_vi_count);
        write_png(path);
        LOGI(LOG_GFX, "screenshot %s", path);
    }
}

/* ---------- pixels ---------- */

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static inline uint32_t fetch(int x, int y) {
    if (S.pic) return ((const uint32_t*)S.tex)[clampi(y, 0, GB_H - 1) * S.tbw + clampi(x, 0, GB_W - 1)];   /* a picture */
    x = S.wrap_s ? x & (S.tw - 1) : clampi(x, 0, S.tw - 1);
    y = S.wrap_t ? y & (S.th - 1) : clampi(y, 0, S.th - 1);
    int row = S.tbw ? S.tbw : S.tw;
    if (S.psm == GB_PSM_8888) return ((const uint32_t*)S.tex)[y * row + x];
    uint32_t c = ((const uint16_t*)S.tex)[y * row + x];
    if (S.psm == GB_PSM_5551) {
        uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
        return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | ((c >> 15) ? 0xFF000000u : 0);
    }
    return (c & 15) * 17 | ((c >> 4) & 15) * 17 << 8 | ((c >> 8) & 15) * 17 << 16 | (c >> 12) * 17 << 24;
}
/* u, v in texels */
static uint32_t sample(float u, float v) {
    if (!S.linear) return fetch((int)floorf(u), (int)floorf(v));
    u -= 0.5f; v -= 0.5f;
    int x = (int)floorf(u), y = (int)floorf(v);
    float fx = u - (float)x, fy = v - (float)y;
    uint32_t c00 = fetch(x, y), c10 = fetch(x + 1, y), c01 = fetch(x, y + 1), c11 = fetch(x + 1, y + 1);
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        float a = (float)((c00 >> sh) & 255) * (1 - fx) + (float)((c10 >> sh) & 255) * fx;
        float b = (float)((c01 >> sh) & 255) * (1 - fx) + (float)((c11 >> sh) & 255) * fx;
        out |= (uint32_t)(a * (1 - fy) + b * fy + 0.5f) << sh;
    }
    return out;
}

/* One pixel: vertex colour c (0..255 per channel, floats), texel coordinates, depth. */
static inline uint32_t cb_read(int i) {
    if (cb_psm == GB_PSM_8888) return ((const uint32_t*)cb)[i];
    uint32_t c = ((const uint16_t*)cb)[i];
    if (cb_psm == GB_PSM_4444) return (c & 15) * 17 | ((c >> 4) & 15) * 17 << 8 | ((c >> 8) & 15) * 17 << 16 | (c >> 12) * 17 << 24;
    uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | ((c >> 15) ? 0xFF000000u : 0);
}
static void shade(int x, int y, float r, float g, float b, float a, float u, float v, float z) {
    int idx = y * GB_W + x, ci = y * cb_stride + x;
    int zi = (int)z + S.depth_bias;
    if (zi < 0) zi = 0;
    if (zi > 65535) zi = 65535;
    if (cb_screen && S.depth_test && zi < zb[idx]) return;
    if (S.tex) {
        uint32_t t = sample(u, v);
        float tr = (float)(t & 255), tg = (float)((t >> 8) & 255), tb = (float)((t >> 16) & 255), ta = (float)(t >> 24);
        float er = (float)(S.env & 255), eg = (float)((S.env >> 8) & 255), eb = (float)((S.env >> 16) & 255);
        switch (S.tfx) {
        case GB_TFX_MODULATE: r = r * tr / 255; g = g * tg / 255; b = b * tb / 255; if (S.tex_alpha) a = a * ta / 255; break;
        case GB_TFX_DECAL:
            if (S.tex_alpha) { r = r + (tr - r) * ta / 255; g = g + (tg - g) * ta / 255; b = b + (tb - b) * ta / 255; }
            else { r = tr; g = tg; b = tb; }
            break;
        case GB_TFX_BLEND:
            r = r * (255 - tr) / 255 + er * tr / 255; g = g * (255 - tg) / 255 + eg * tg / 255; b = b * (255 - tb) / 255 + eb * tb / 255;
            if (S.tex_alpha) a = a * ta / 255;
            break;
        case GB_TFX_REPLACE: r = tr; g = tg; b = tb; if (S.tex_alpha) a = ta; break;
        default: r += tr; g += tg; b += tb; if (S.tex_alpha) a = a * ta / 255; break;
        }
    }
    int ai = clampi((int)(a + 0.5f), 0, 255);
    if (S.alpha_test && ai <= S.alpha_ref) return;
    int ri = clampi((int)(r + 0.5f), 0, 255), gi = clampi((int)(g + 0.5f), 0, 255), bi = clampi((int)(b + 0.5f), 0, 255);
    if (S.blend) {
        uint32_t d = cb_read(ci);
        int dr = (int)(d & 255), dg = (int)((d >> 8) & 255), db = (int)((d >> 16) & 255);
        switch (S.blend) {
        case GB_BLEND_SCREEN: ri += dr * (255 - ri) / 255; gi += dg * (255 - gi) / 255; bi += db * (255 - bi) / 255; break;
        case GB_BLEND_ADD: ri = clampi(ri + dr, 0, 255); gi = clampi(gi + dg, 0, 255); bi = clampi(bi + db, 0, 255); break;
        case GB_BLEND_MUL: ri = ri * dr / 255; gi = gi * dg / 255; bi = bi * db / 255; break;
        case GB_BLEND_FIX:
            ri = clampi(ri + dr * (int)(S.blend_fix & 255) / 255, 0, 255);
            gi = clampi(gi + dg * (int)(S.blend_fix >> 8 & 255) / 255, 0, 255);
            bi = clampi(bi + db * (int)(S.blend_fix >> 16 & 255) / 255, 0, 255);
            break;
        default:
            ri = (ri * ai + dr * (255 - ai)) / 255;
            gi = (gi * ai + dg * (255 - ai)) / 255;
            bi = (bi * ai + db * (255 - ai)) / 255;
            break;
        }
    }
    if (cb_screen) {
        fb[idx] = (uint32_t)ri | (uint32_t)gi << 8 | (uint32_t)bi << 16 | 0xFF000000u;
        if (S.depth_write) zb[idx] = (uint16_t)zi;
        return;
    }
    /* an image: the alpha only through the stencil (alpha_write), as on the GE */
    if (cb_psm == GB_PSM_8888) {
        uint32_t al = S.alpha_write ? (uint32_t)S.alpha_val : ((const uint32_t*)cb)[ci] >> 24;
        ((uint32_t*)cb)[ci] = (uint32_t)ri | (uint32_t)gi << 8 | (uint32_t)bi << 16 | al << 24;
    } else if (cb_psm == GB_PSM_4444) {
        uint32_t al = S.alpha_write ? (uint32_t)S.alpha_val >> 4 : ((const uint16_t*)cb)[ci] >> 12;
        ((uint16_t*)cb)[ci] = (uint16_t)((uint32_t)ri >> 4 | ((uint32_t)gi >> 4) << 4 | ((uint32_t)bi >> 4) << 8 | al << 12);
    } else {
        uint32_t ab = S.alpha_write ? (S.alpha_val ? 1u : 0u) : ((const uint16_t*)cb)[ci] >> 15;
        ((uint16_t*)cb)[ci] = (uint16_t)((uint32_t)ri >> 3 | ((uint32_t)gi >> 3) << 5 | ((uint32_t)bi >> 3) << 10 | ab << 15);
    }
}

/* ---------- triangles ---------- */

typedef struct { float x, y, z, iw, uw, vw, rw, gw, bw, aw; } SV;   /* screen x, y, depth; attributes / w */

static void project(const GbVertex* g, SV* o) {
    float x = g->x, y = g->y, z = g->z;
    float cx = x * P[0] + y * P[4] + z * P[8] + P[12];
    float cy = x * P[1] + y * P[5] + z * P[9] + P[13];
    float cz = x * P[2] + y * P[6] + z * P[10] + P[14];
    float cw = x * P[3] + y * P[7] + z * P[11] + P[15];
    if (cw < 1e-6f) cw = 1e-6f;
    float iw = 1.0f / cw;
    o->x = vcx + cx * iw * vhw;
    o->y = vcy - cy * iw * vhh;
    o->z = (1.0f - cz * iw) * 32767.5f;
    o->iw = iw;
    float u = (g->u * S.su + S.ou) * (float)S.tw, v = (g->v * S.sv + S.ov) * (float)S.th;
    o->uw = u * iw; o->vw = v * iw;
    o->rw = (float)(g->color & 255) * iw; o->gw = (float)((g->color >> 8) & 255) * iw;
    o->bw = (float)((g->color >> 16) & 255) * iw; o->aw = (float)(g->color >> 24) * iw;
}

static void raster(const SV* a, const SV* b, const SV* c) {
    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (fabsf(area) < 1e-8f) return;
    float minx = fminf(a->x, fminf(b->x, c->x)), maxx = fmaxf(a->x, fmaxf(b->x, c->x));
    float miny = fminf(a->y, fminf(b->y, c->y)), maxy = fmaxf(a->y, fmaxf(b->y, c->y));
    int x0 = clampi((int)floorf(minx), sx0, sx1), x1 = clampi((int)ceilf(maxx), sx0, sx1);
    int y0 = clampi((int)floorf(miny), sy0, sy1), y1 = clampi((int)ceilf(maxy), sy0, sy1);
    float inv = 1.0f / area;
    for (int y = y0; y < y1; y++) {
        float py = (float)y + 0.5f;
        for (int x = x0; x < x1; x++) {
            float px = (float)x + 0.5f;
            float w0 = ((b->x - px) * (c->y - py) - (b->y - py) * (c->x - px)) * inv;
            float w1 = ((c->x - px) * (a->y - py) - (c->y - py) * (a->x - px)) * inv;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float iw = w0 * a->iw + w1 * b->iw + w2 * c->iw;
            float w = 1.0f / iw;
            float z = w0 * a->z + w1 * b->z + w2 * c->z;
            shade(x, y, (w0 * a->rw + w1 * b->rw + w2 * c->rw) * w, (w0 * a->gw + w1 * b->gw + w2 * c->gw) * w,
                  (w0 * a->bw + w1 * b->bw + w2 * c->bw) * w, (w0 * a->aw + w1 * b->aw + w2 * c->aw) * w,
                  (w0 * a->uw + w1 * b->uw + w2 * c->uw) * w, (w0 * a->vw + w1 * b->vw + w2 * c->vw) * w, z);
        }
    }
}

void gb_draw(const uint16_t* idx, int n) {
    if (null_raster) return;
    for (int i = 0; i + 2 < n; i += 3) {
        SV a, b, c;
        project(&arena[idx[i]], &a); project(&arena[idx[i + 1]], &b); project(&arena[idx[i + 2]], &c);
        raster(&a, &b, &c);
    }
}

/* ---------- rectangles ---------- */

void gb_rect(const GbVertex v[2], int flip) {
    if (null_raster) return;
    float x0 = v[0].x, y0 = v[0].y, x1 = v[1].x, y1 = v[1].y;
    if (x1 <= x0 || y1 <= y0) return;
    int ix0 = clampi((int)ceilf(x0 - 0.5f), sx0, sx1), ix1 = clampi((int)ceilf(x1 - 0.5f), sx0, sx1);
    int iy0 = clampi((int)ceilf(y0 - 0.5f), sy0, sy1), iy1 = clampi((int)ceilf(y1 - 0.5f), sy0, sy1);
    float du = (v[1].u - v[0].u), dv = (v[1].v - v[0].v);
    float r = (float)(v[0].color & 255), g = (float)((v[0].color >> 8) & 255), b = (float)((v[0].color >> 16) & 255), a = (float)(v[0].color >> 24);
    for (int y = iy0; y < iy1; y++) {
        float fy = ((float)y + 0.5f - y0) / (y1 - y0);
        for (int x = ix0; x < ix1; x++) {
            float fx = ((float)x + 0.5f - x0) / (x1 - x0);
            float u, t;
            if (!flip) { u = v[0].u + fx * du; t = v[0].v + fy * dv; }
            else { u = v[0].u + fy * du; t = v[0].v + fx * dv; }
            shade(x, y, r, g, b, a, u, t, v[0].z);
        }
    }
}
