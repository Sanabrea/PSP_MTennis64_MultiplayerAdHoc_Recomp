/* The PSP's GE as gfx.c's backend (sceGu). See gfx_be.h for what each call must do.
 *
 * VRAM (2 MiB): three 512x272 RGB565 colour buffers (one on screen, one finished and waiting for its
 * vblank, one being drawn), a 16-bit depth buffer, and in the rest the
 * small images the game draws into and textures from (gb_target_*). Textures stay in RAM.
 * The display list runs while it is built (GU_DIRECT moves the GE's stall address at each draw),
 * so vertices and indices are written back from the CPU cache before each draw command; the
 * frame ends with sceGuSync, so the next frame may reuse the vertex store and evicted textures. */
#include <pspdisplay.h>
#include <pspge.h>
#include <pspintrman.h>
#include <pspgu.h>
#include <pspkernel.h>
#include <psputils.h>
#include <pspdebug.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "gfx_be.h"
#include "gfx.h"

#define BUF_W 512
#define FB_BYTES (BUF_W * GB_H * 2)    /* RGB565, dithered like the N64's own 16-bit pictures */
#define LIST_BYTES (512 * 1024)
#define ARENA_VERTS 16384
#define INDEX_MAX (64 * 1024)

static unsigned int __attribute__((aligned(64))) list[LIST_BYTES / 4];
static GbVertex* arena;
static uint16_t* index_arena;
static int index_used, arena_flushed;
static uint32_t fb_rel[3], z_rel;
/* ordered dither for the 16-bit pictures (the N64 dithers its own) */
static ScePspIMatrix4 dither = { { -4, 0, -3, 1 }, { 2, -2, 3, -1 }, { -3, 1, -4, 0 }, { 3, -1, 2, -2 } };
/* VRAM after the depth buffer: blocks for the images the GE draws into (first fit, 256-byte steps) */
#define VRAM_BYTES (2u << 20)
#define TB_N 48
static uint32_t tb_lo, tb_off[TB_N], tb_len[TB_N];
static uint8_t tb_dead[TB_N];          /* freed while the GE may still read or write it: given back after the next wait */
static int tb_n;
static void tb_reap(void) {             /* the GE has finished everything sent */
    int j = 0;
    for (int k = 0; k < tb_n; k++)
        if (!tb_dead[k]) { tb_off[j] = tb_off[k]; tb_len[j] = tb_len[k]; tb_dead[j] = 0; j++; }
    tb_n = j;
}
static const GbTarget* bound;          /* the image draws go into; NULL: the frame's picture */
static int draw_buf, inited, in_frame;
static uint32_t vram_epoch = 1, vram_seen;   /* the GE may have written VRAM since gb_row last dropped the cache */
static int synced_at = -1;            /* list size right after the last mid-frame wait */
static uint32_t frames;
static GbState cur;
static int cur_valid;
static int scis[4];
static float vp[4] = { GB_W / 2, GB_H / 2, GB_W / 2, GB_H / 2 };
static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
static float proj[16] __attribute__((aligned(16)));

/* Statistics for the log (gfx.c prints them). */
uint64_t gb_sync_us;
uint32_t gb_list_peak, gb_list_restarts, gb_dropped, gb_mid_syncs, gb_wrong_target, gb_ge_resets;

/* ---------- frames put on screen at their vblank ---------- */

/* A thread above the game wakes at every vblank and shows the oldest finished frame waiting, once
 * the vblank nearest its time has come (gfx.c picks the time: the frame's game time plus a delay
 * the same for every frame, so the motion keeps the game's speed). Two frames may wait (with the
 * one on screen, the three pictures): a finished frame is queued at once and the game goes on;
 * only the next frame's start waits, if both still wait then, for a picture to draw into
 * (gb_begin). Until 2026-12-14 one frame waited at most and the next one waited at its end, with
 * the game held: 2-11 ms a drawn frame on the Bowser Stage (log 8b779098), while the game ran
 * late; the game logic before the next frame now runs in that time. The picture drawn next is
 * neither the one on screen nor one waiting, so nothing is ever drawn into a picture the TV is
 * reading. The queue is changed with interrupts off (the flipper is above the game). */
#define VBL_US 16683                    /* the PSP's vblank period (59.94 Hz) */
static volatile int fl_shown, fl_stop, fl_on;
static volatile int fq_buf[2], fq_head, fq_n;    /* waiting frames: fq_buf[fq_head] goes on first */
static volatile uint64_t fq_due[2], fq_game[2];
static int last_done;                   /* the last finished frame (waiting or on screen): gb_shown */
uint64_t gb_hold_us;
uint32_t gb_replaced;
static void flipper(void* arg) {
    (void)arg;
    while (!fl_stop) {
        sceDisplayWaitVblankStart();
#if !MT_PROF
        /* What the renderer is doing at each vblank (GFX time split in the log): this thread wakes
         * anyway, so the normal build gets the split without a sampler of its own. */
        { uint8_t ph = g_gfx_phase; if (ph < GPH_N) g_gfx_phase_samples[ph]++; }
#endif
        if (fl_stop || fq_n == 0) continue;
        int h = fq_head, q = fq_buf[h];
        uint64_t now = plat_time_us(), due = fq_due[h], game = fq_game[h];
        if (due && now + VBL_US / 2 < due) continue;            /* a later vblank is nearer its time */
        sceDisplaySetFrameBuf((void*)(0x44000000u + fb_rel[q]), BUF_W, PSP_DISPLAY_PIXEL_FORMAT_565, PSP_DISPLAY_SETBUF_IMMEDIATE);
        unsigned int f = sceKernelCpuSuspendIntr();
        fl_shown = q;
        fq_head = h ^ 1; fq_n--;
        sceKernelCpuResumeIntr(f);
        gfx_shown(game, now);
    }
    fl_on = 0;
}

/* Every wait for the GE goes through here, marked for the watchdog (plat_psp.c): a GE that never
 * finishes would leave the game, and the HOME menu, frozen until the PSP is switched off. */
volatile uint64_t gb_sync_since;
static void ge_wait(void) {
    uint64_t t0 = plat_time_us();
    gb_sync_since = t0 | 1;
    sceGuSync(0, 0);
    gb_sync_since = 0;
    gb_sync_us += plat_time_us() - t0;
}
/* The watchdog's last resort (its own thread): what the GE was given last, then its queue is
 * cancelled, so the wait above returns and the game goes on (that frame is lost). */
void gb_ge_unstick(char* buf, int n) {
    snprintf(buf, (size_t)n, "GE state %d, list %d of %d bytes; last set: vertices %06X indices %06X (base %06X) type %06X, "
             "texture %06X width %06X size %04X mode %06X format %u, picture %06X width %06X, %s",
             sceGeDrawSync(1), sceGuCheckList(), LIST_BYTES,
             sceGeGetCmd(0x01) & 0xFFFFFFu, sceGeGetCmd(0x02) & 0xFFFFFFu, sceGeGetCmd(0x10) & 0xFFFFFFu, sceGeGetCmd(0x12) & 0xFFFFFFu,
             sceGeGetCmd(0xA0) & 0xFFFFFFu, sceGeGetCmd(0xA8) & 0xFFFFFFu, sceGeGetCmd(0xB8) & 0xFFFFu, sceGeGetCmd(0xC2) & 0xFFFFFFu,
             sceGeGetCmd(0xC3) & 0xFu, sceGeGetCmd(0x9C) & 0xFFFFFFu, sceGeGetCmd(0x9D) & 0xFFFFFFu,
             bound ? "drawing into an image" : "drawing into the frame");
    PspGeBreakParam bp;
    memset(&bp, 0, sizeof(bp));
    sceGeBreak(1, &bp);
    gb_ge_resets++;
}

int gb_init(void) {
    arena = memalign(64, ARENA_VERTS * sizeof(GbVertex));
    index_arena = memalign(64, INDEX_MAX * sizeof(uint16_t));
    if (!arena || !index_arena) return -1;
    for (int i = 0; i < 3; i++) fb_rel[i] = (uint32_t)(i * FB_BYTES);
    z_rel = 3 * FB_BYTES;
    tb_lo = z_rel + BUF_W * GB_H * 2;
    sceGuInit();
    sceGuStart(GU_DIRECT, list);
    sceGuDrawBuffer(GU_PSM_5650, (void*)fb_rel[1], BUF_W);
    sceGuDispBuffer(GB_W, GB_H, (void*)fb_rel[0], BUF_W);
    sceGuDepthBuffer((void*)z_rel, BUF_W);
    sceGuOffset(2048 - GB_W / 2, 2048 - GB_H / 2);
    sceGuViewport(2048, 2048, GB_W, GB_H);
    sceGuDepthRange(65535, 0);
    sceGuScissor(0, 0, GB_W, GB_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_LIGHTING);
    sceGuSetDither(&dither);
    sceGuEnable(GU_DITHER);
    sceGuShadeModel(GU_SMOOTH);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuClearColor(0xFF000000);
    sceGuClearDepth(0);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    draw_buf = 1;
    fl_shown = 0; last_done = 0;
    fl_on = plat_flipper_start(flipper) == 0;
    if (!fl_on) LOGW(LOG_GFX, "no thread to show frames at their vblank: each is shown at the next one");
    inited = 1;
    return 0;
}

void gb_text_mode(void) {
    if (!inited) return;
    fl_stop = 1;
    for (int i = 0; i < 4 && fl_on; i++) sceDisplayWaitVblankStart();
    if (in_frame) { sceGuFinish(); in_frame = 0; }
    ge_wait();
    sceGuTerm();
    inited = 0;
    pspDebugScreenInit();
}

uint32_t gb_frame(void) { return frames; }
void gb_texture_ready(const void* p, int bytes) { sceKernelDcacheWritebackRange(p, (unsigned)bytes); }
GbVertex* gb_arena(int* capacity) { *capacity = ARENA_VERTS; return arena; }

static void apply_viewport(void);
static void apply_scissor(void) {
    int W = bound ? bound->stride : GB_W, H = bound ? bound->h : GB_H;
    int x0 = scis[0] < 0 ? 0 : scis[0], y0 = scis[1] < 0 ? 0 : scis[1];
    int x1 = scis[2] > W ? W : scis[2], y1 = scis[3] > H ? H : scis[3];
    if (x1 <= x0 || y1 <= y0) {                       /* nothing may be drawn: end before start */
        sceGuSendCommandi(212, (1 << 10) | 1);
        sceGuSendCommandi(213, 0);
        return;
    }
    sceGuScissor(x0, y0, x1, y1);                     /* pspsdk: the last two are the (excluded) end */
}

/* The picture the next frame is drawn into: neither on screen nor waiting. With two frames waiting
 * there is none until the older goes on screen: wait for it (at most 8 vblanks; then it is
 * dropped, so a stuck thread cannot stop the game). */
static void pick_buffer(void) {
    if (fq_n >= 2) {
        uint8_t ph = g_gfx_phase;
        g_gfx_phase = GPH_END;
        uint64_t t0 = plat_time_us();
        for (int i = 0; i < 8 && fq_n >= 2; i++) sceDisplayWaitVblankStart();
        gb_hold_us += plat_time_us() - t0;
        unsigned int f = sceKernelCpuSuspendIntr();
        if (fq_n >= 2) { fq_head ^= 1; fq_n--; gb_replaced++; }
        sceKernelCpuResumeIntr(f);
        g_gfx_phase = ph;
    }
    unsigned int f = sceKernelCpuSuspendIntr();
    int used = 1 << fl_shown;
    for (int i = 0; i < fq_n; i++) used |= 1 << fq_buf[(fq_head + i) & 1];
    sceKernelCpuResumeIntr(f);
    draw_buf = !(used & 1) ? 0 : !(used & 2) ? 1 : 2;
}

void gb_begin(uint32_t clear) {
    if (fl_on) pick_buffer();
    sceGuStart(GU_DIRECT, list);
    synced_at = -1;
    in_frame = 1;
    bound = NULL;
    sceGuDrawBuffer(GU_PSM_5650, (void*)fb_rel[draw_buf], BUF_W);   /* the library keeps it: see restart_list */
    sceGuEnable(GU_DITHER);
    sceGuScissor(0, 0, GB_W, GB_H);
    sceGuDepthMask(GU_TRUE);
    sceGuClearColor(clear);
    sceGuClearDepth(0);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
    sceGuSetMatrix(GU_VIEW, (const ScePspFMatrix4*)ident);
    sceGuSetMatrix(GU_MODEL, (const ScePspFMatrix4*)ident);
    sceGuSetMatrix(GU_PROJECTION, (const ScePspFMatrix4*)proj);
    sceGuTexFlush();
    apply_scissor();
    apply_viewport();
    cur_valid = 0;
    index_used = 0;
    arena_flushed = 0;
}

/* The GE runs what was sent, then the list starts again. sceGuStart sends the draw buffer the
 * library was last given with sceGuDrawBuffer (DrawBufferList does not tell it): sent again here,
 * or the rest of the frame would be drawn into another of the three pictures (flicker). The GE
 * keeps the rest of its state; textures rewritten since (the per-frame area starts over after a
 * wait) need its texture cache flushed. */
static void restart_list(void) {
    sceGuFinish();
    ge_wait();
    tb_reap();
    sceGuStart(GU_DIRECT, list);
    if (bound) sceGuDrawBufferList(bound->psm, (void*)((uint32_t)bound->px - 0x44000000u), bound->stride);
    else sceGuDrawBufferList(GU_PSM_5650, (void*)fb_rel[draw_buf], BUF_W);
    if (bound) sceGuDisable(GU_DITHER); else sceGuEnable(GU_DITHER);
    sceGuTexFlush();
    cur_valid = 0;
    vram_epoch++;
}

/* Run what is queued and start a new list (the list is about to fill up). */
static void list_check(void) {
    int used = sceGuCheckList();
    if ((uint32_t)used > gb_list_peak) gb_list_peak = (uint32_t)used;
    if (used < LIST_BYTES - 48 * 1024) return;
    restart_list();
    gb_list_restarts++;
}

void gb_present(uint64_t due_us, uint64_t game_us) {
    if (!in_frame) return;
    if (bound) gb_target_bind(NULL);
    int used = sceGuFinish();
    if ((uint32_t)used > gb_list_peak) gb_list_peak = (uint32_t)used;
    ge_wait();
    in_frame = 0;
    tb_reap();
    vram_epoch++;
    /* the GE's own draw-buffer register: the picture this frame went into (a wrong one = flicker) */
    if ((sceGeGetCmd(0x9C) & 0xFFFFFFu) != (fb_rel[draw_buf] & 0xFFFFFFu)) gb_wrong_target++;
    last_done = draw_buf;
    frames++;
    if (!fl_on) {                     /* no flipper thread: at the next vblank, as before */
        sceDisplaySetFrameBuf((void*)(0x44000000u + fb_rel[draw_buf]), BUF_W, PSP_DISPLAY_PIXEL_FORMAT_565, PSP_DISPLAY_SETBUF_NEXTFRAME);
        draw_buf = (draw_buf + 1) % 3;
        return;
    }
    /* queued for its vblank (gb_begin left a picture free, so at most one waits before it); the
     * next frame's picture is picked when it starts */
    unsigned int f = sceKernelCpuSuspendIntr();
    int t = (fq_head + fq_n) & 1;
    fq_buf[t] = draw_buf; fq_due[t] = due_us; fq_game[t] = game_us;
    fq_n++;
    sceKernelCpuResumeIntr(f);
}

/* The GE runs what was sent so far (one wait), then a new list starts: the CPU reads the picture
 * the game is drawing (it builds small images from it). No wait when nothing was sent since. */
void gb_wait_gpu(void) {
    if (!in_frame || sceGuCheckList() == synced_at) return;
    restart_list();
    synced_at = sceGuCheckList();
    gb_mid_syncs++;
}

const void* gb_drawn(int* stride) {
    if (!in_frame) return NULL;
    gb_wait_gpu();
    *stride = BUF_W;
    return (const void*)(0x44000000u + fb_rel[draw_buf]);
}

/* The same pixels through the data cache (VRAM at 0x04000000): read in 64-byte bursts instead of
 * one bus read per uncached pixel. Lines cached before the GE last wrote are dropped first (the
 * whole 16 KB cache, written back: once after each GE wait or frame, not per row). */
const void* gb_row(const void* p, int n) {
    (void)n;
    if (vram_seen != vram_epoch) { sceKernelDcacheWritebackInvalidateAll(); vram_seen = vram_epoch; }
    return (const void*)((uintptr_t)p & ~(uintptr_t)0x40000000u);
}

const void* gb_shown(int* stride) {
    if (!frames) return NULL;
    *stride = BUF_W;
    return (const void*)(0x44000000u + fb_rel[last_done]);   /* uncached: what the GE wrote */
}

/* ---------- a notice over the stopped game (net.c) ----------
 * The picture on screen stays as the game left it: it is copied into one of the two pictures not on
 * screen (no frame waits and none is being drawn: the game is stopped), the notice is blended into
 * that copy, and the copy is shown. gb_notice_off shows the game's picture again, before the game
 * draws its next frame (maybe into the copy). */
static int nt_on, nt_src, nt_buf;
static inline uint32_t nt_blend(uint32_t d, uint32_t s) {
    uint32_t a = s >> 24;
    if (!a) return d;
    uint32_t dr = d & 31, dg = d >> 5 & 63, db = d >> 11 & 31;
    dr = dr << 3 | dr >> 2; dg = dg << 2 | dg >> 4; db = db << 3 | db >> 2;
    uint32_t r = ((s >> 16 & 255) * a + dr * (255 - a)) / 255, g = ((s >> 8 & 255) * a + dg * (255 - a)) / 255, b = ((s & 255) * a + db * (255 - a)) / 255;
    return r >> 3 | (g >> 2) << 5 | (b >> 3) << 11;
}
void gb_notice(const uint32_t* img, int w, int h, int x0, int y0, int dw, int dh) {
    if (!frames || dw <= 0 || dh <= 0) return;
    if (!nt_on) {
        for (int i = 0; i < 12 && fq_n; i++) sceDisplayWaitVblankStart();   /* the frames waiting go on first */
        if (fq_n) return;
        nt_src = fl_on ? fl_shown : last_done;
        nt_buf = (nt_src + 1) % 3;
    }
    uint32_t* src = (uint32_t*)(0x44000000u + fb_rel[nt_src]);
    uint32_t* dst = (uint32_t*)(0x44000000u + fb_rel[nt_buf]);
    int ya = nt_on ? y0 : 0, yb = nt_on ? y0 + dh : GB_H;     /* the whole picture once, then the notice's rows */
    for (int y = ya; y < yb; y++) memcpy(dst + y * (BUF_W / 2), src + y * (BUF_W / 2), GB_W * 2);
    uint16_t* d16 = (uint16_t*)dst;
    for (int y = 0; y < dh; y++) {
        int py = y0 + y;
        if (py < 0 || py >= GB_H) continue;
        const uint32_t* row = img + (y * h / dh) * w;
        uint16_t* out = d16 + py * BUF_W;
        for (int x = 0; x < dw; x++) {
            int px = x0 + x;
            if (px < 0 || px >= GB_W) continue;
            out[px] = (uint16_t)nt_blend(out[px], row[x * w / dw]);
        }
    }
    sceDisplaySetFrameBuf((void*)dst, BUF_W, PSP_DISPLAY_PIXEL_FORMAT_565, PSP_DISPLAY_SETBUF_NEXTFRAME);
    nt_on = 1;
}
void gb_notice_off(void) {
    if (!nt_on) return;
    nt_on = 0;
    sceDisplaySetFrameBuf((void*)(0x44000000u + fb_rel[nt_src]), BUF_W, PSP_DISPLAY_PIXEL_FORMAT_565, PSP_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();         /* on screen before the game may draw into the copy */
}

/* ---------- images the GE draws into ---------- */

int gb_target_new(GbTarget* t, int stride, int h, int psm) {
    uint32_t bytes = (uint32_t)(stride * h * (psm == GB_PSM_8888 ? 4 : 2)), at = tb_lo;
    int k = 0;
    for (; k < tb_n; k++) {                          /* blocks are kept in address order */
        if (tb_off[k] >= at + bytes) break;
        at = (tb_off[k] + tb_len[k] + 255) & ~255u;
    }
    if (tb_n == TB_N || at + bytes > VRAM_BYTES) return -1;
    memmove(&tb_off[k + 1], &tb_off[k], (size_t)(tb_n - k) * sizeof(tb_off[0]));
    memmove(&tb_len[k + 1], &tb_len[k], (size_t)(tb_n - k) * sizeof(tb_len[0]));
    memmove(&tb_dead[k + 1], &tb_dead[k], (size_t)(tb_n - k) * sizeof(tb_dead[0]));
    tb_off[k] = at; tb_len[k] = bytes; tb_dead[k] = 0; tb_n++;
    t->px = (void*)(0x44000000u + at); t->stride = stride; t->h = h; t->psm = psm;
    return 0;
}

/* Draws already sent may still read or write the block: it stays taken until the GE has run them
 * (the next wait, at the latest the end of the frame), or a new image there would be overwritten. */
void gb_target_free(GbTarget* t) {
    uint32_t at = (uint32_t)t->px - 0x44000000u;
    for (int k = 0; k < tb_n; k++)
        if (tb_off[k] == at && !tb_dead[k]) { tb_dead[k] = 1; break; }
    if (!in_frame) tb_reap();
    t->px = NULL;
}

uint32_t gb_target_free_bytes(void) {
    uint32_t used = 0;
    for (int k = 0; k < tb_n; k++) if (!tb_dead[k]) used += tb_len[k];
    return VRAM_BYTES - tb_lo - used;
}

/* The draw buffer register (and its format and width); the texture cache is flushed so a texture
 * drawn just before is read fresh, and the state is sent again. */
void gb_target_bind(const GbTarget* t) {
    if (!in_frame) return;
    list_check();
    bound = t;
    if (t) { sceGuDrawBufferList(t->psm, (void*)((uint32_t)t->px - 0x44000000u), t->stride); sceGuDisable(GU_DITHER); }
    else { sceGuDrawBufferList(GU_PSM_5650, (void*)fb_rel[draw_buf], BUF_W); sceGuEnable(GU_DITHER); }
    sceGuTexFlush();
    cur_valid = 0;
}

/* CPU writes (uncached: straight to VRAM); only for images the GE is not using in this list. */
void gb_target_put(const GbTarget* t, int y0, int y1, const void* rows) {
    int bpp = t->psm == GB_PSM_8888 ? 4 : 2;
    memcpy((uint8_t*)t->px + (size_t)(y0 * t->stride * bpp), rows, (size_t)((y1 - y0) * t->stride * bpp));
    vram_epoch++;
}

const void* gb_target_row(const GbTarget* t, int y) {
    int bpp = t->psm == GB_PSM_8888 ? 4 : 2;
    return gb_row((const uint32_t*)((const uint8_t*)t->px + (size_t)(y * t->stride * bpp)), t->stride * bpp / 4);
}

int gb_picture_psm(void) { return GB_PSM_5650; }
const void* gb_picture(int drawn, int* stride) {
    if (drawn ? !in_frame : !frames) return NULL;
    *stride = BUF_W;
    return (const void*)(0x44000000u + fb_rel[drawn ? draw_buf : last_done]);
}

void gb_clear_depth(void) {
    sceGuScissor(0, 0, GB_W, GB_H);
    sceGuDepthMask(GU_TRUE);
    sceGuClearDepth(0);
    sceGuClear(GU_DEPTH_BUFFER_BIT);
    apply_scissor();
    cur_valid = 0;
}

void gb_fill_depth(int x0, int y0, int x1, int y1, float z) {
    if (!in_frame || x1 <= x0 || y1 <= y0) return;
    list_check();
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuEnable(GU_DEPTH_TEST);
    sceGuDepthFunc(GU_ALWAYS);
    sceGuDepthMask(GU_FALSE);
    sceGuPixelMask(0xFFFFFFFFu);                      /* depth only */
    GbVertex* q = sceGuGetMemory(2 * sizeof(GbVertex));
    memset(q, 0, 2 * sizeof(GbVertex));
    q[0].x = (float)x0; q[0].y = (float)y0; q[0].z = z;
    q[1].x = (float)x1; q[1].y = (float)y1; q[1].z = z;
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, q);
    sceGuPixelMask(0);
    cur_valid = 0;
}

static void apply_viewport(void) {
    /* exact floats (sceGuViewport takes ints): x scale, y scale, x centre, y centre */
    sceGuSendCommandf(66, vp[2]);
    sceGuSendCommandf(67, -vp[3]);
    sceGuSendCommandf(69, (float)(2048 - GB_W / 2) + vp[0]);
    sceGuSendCommandf(70, (float)(2048 - GB_H / 2) + vp[1]);
}
void gb_viewport(float cx, float cy, float hw, float hh) {
    vp[0] = cx; vp[1] = cy; vp[2] = hw; vp[3] = hh;
    if (in_frame) apply_viewport();
}

void gb_scissor(int x0, int y0, int x1, int y1) {
    scis[0] = x0; scis[1] = y0; scis[2] = x1; scis[3] = y1;
    if (in_frame) apply_scissor();
}

void gb_projection(const float m[16]) {
    memcpy(proj, m, sizeof(proj));
    if (in_frame) sceGuSetMatrix(GU_PROJECTION, (const ScePspFMatrix4*)proj);
}

void gb_state(const GbState* s) {
    int first = !cur_valid;
    if (first || s->tex != cur.tex || s->tw != cur.tw || s->th != cur.th || s->psm != cur.psm || s->tbw != cur.tbw) {
        if (s->tex) {
            sceGuEnable(GU_TEXTURE_2D);
            sceGuTexMode(s->psm, 0, 0, 0);
            sceGuTexImage(0, s->tw, s->th, s->tbw ? s->tbw : s->tw, s->tex);
            sceGuTexFlush();
        } else {
            sceGuDisable(GU_TEXTURE_2D);
        }
    }
    if (s->tex) {
        if (first || !cur.tex || s->tfx != cur.tfx || s->tex_alpha != cur.tex_alpha) sceGuTexFunc(s->tfx, s->tex_alpha ? GU_TCC_RGBA : GU_TCC_RGB);
        if (first || !cur.tex || s->linear != cur.linear) sceGuTexFilter(s->linear ? GU_LINEAR : GU_NEAREST, s->linear ? GU_LINEAR : GU_NEAREST);
        if (first || !cur.tex || s->wrap_s != cur.wrap_s || s->wrap_t != cur.wrap_t)
            sceGuTexWrap(s->wrap_s ? GU_REPEAT : GU_CLAMP, s->wrap_t ? GU_REPEAT : GU_CLAMP);
        if (first || !cur.tex || s->su != cur.su || s->sv != cur.sv) sceGuTexScale(s->su, s->sv);
        if (first || !cur.tex || s->ou != cur.ou || s->ov != cur.ov) sceGuTexOffset(s->ou, s->ov);
        if (s->tfx == GB_TFX_BLEND && (first || s->env != cur.env || cur.tfx != GB_TFX_BLEND)) sceGuTexEnvColor(s->env);
    }
    if (first || s->alpha_test != cur.alpha_test || s->alpha_ref != cur.alpha_ref) {
        if (s->alpha_test) { sceGuEnable(GU_ALPHA_TEST); sceGuAlphaFunc(GU_GREATER, s->alpha_ref, 0xFF); }
        else sceGuDisable(GU_ALPHA_TEST);
    }
    if (first || s->blend != cur.blend || (s->blend == GB_BLEND_FIX && s->blend_fix != cur.blend_fix)) {
        if (!s->blend) sceGuDisable(GU_BLEND);
        else {
            sceGuEnable(GU_BLEND);
            switch (s->blend) {
            case GB_BLEND_SCREEN: sceGuBlendFunc(GU_ADD, GU_FIX, GU_ONE_MINUS_SRC_COLOR, 0xFFFFFF, 0); break;
            case GB_BLEND_ADD: sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, 0xFFFFFF, 0xFFFFFF); break;
            case GB_BLEND_MUL: sceGuBlendFunc(GU_ADD, GU_DST_COLOR, GU_FIX, 0, 0); break;
            case GB_BLEND_FIX: sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, 0xFFFFFF, s->blend_fix & 0xFFFFFF); break;
            default: sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0); break;
            }
        }
    }
    if (first || s->depth_test != cur.depth_test || s->depth_write != cur.depth_write) {
        /* the GE writes depth only with the test on: "always" stands for writes without a test */
        if (s->depth_test || s->depth_write) {
            sceGuEnable(GU_DEPTH_TEST);
            sceGuDepthFunc(s->depth_test ? GU_GEQUAL : GU_ALWAYS);
        } else {
            sceGuDisable(GU_DEPTH_TEST);
        }
        sceGuDepthMask(s->depth_write ? GU_FALSE : GU_TRUE);
    }
    if (first || s->depth_bias != cur.depth_bias) sceGuDepthOffset((unsigned)s->depth_bias);
    /* The alpha of the picture drawn into is the GE's stencil: written only through stencil ops
     * (images the game reads back with their alpha: the coverage bit, an 8-bit image's value). */
    if (first || s->alpha_write != cur.alpha_write || s->alpha_val != cur.alpha_val) {
        if (s->alpha_write) {
            sceGuEnable(GU_STENCIL_TEST);
            sceGuStencilFunc(GU_ALWAYS, s->alpha_val, 0xFF);
            sceGuStencilOp(GU_REPLACE, GU_REPLACE, GU_REPLACE);
        } else sceGuDisable(GU_STENCIL_TEST);
    }
    cur = *s;
    cur_valid = 1;
}

void gb_draw(const uint16_t* idx, int n) {
    if (n < 3 || !in_frame) return;
    list_check();
    if (index_used + n > INDEX_MAX) { gb_dropped += (uint32_t)(n / 3); return; }
    uint16_t* dst = index_arena + index_used;
    int hi = 0;
    for (int i = 0; i < n; i++) { dst[i] = idx[i]; if (idx[i] > hi) hi = idx[i]; }
    index_used += (n + 7) & ~7;                       /* 16-byte steps */
    sceKernelDcacheWritebackRange(dst, (unsigned)(n * 2));
    if (hi + 1 > arena_flushed) {
        sceKernelDcacheWritebackRange(arena + arena_flushed, (unsigned)((hi + 1 - arena_flushed) * (int)sizeof(GbVertex)));
        arena_flushed = hi + 1;
    }
    sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_INDEX_16BIT | GU_TRANSFORM_3D,
                   n, dst, arena);
}

void gb_rect(const GbVertex v[2], int flip) {
    if (!in_frame) return;
    list_check();
    if (!flip) {
        GbVertex* q = sceGuGetMemory(2 * sizeof(GbVertex));
        q[0] = v[0]; q[1] = v[1];
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, q);
        return;
    }
    /* u runs down and v across: two triangles with the corners' coordinates swapped */
    GbVertex* q = sceGuGetMemory(4 * sizeof(GbVertex));
    q[0] = v[0];                                                                     /* top left */
    q[1] = v[0]; q[1].x = v[1].x; q[1].u = v[0].u; q[1].v = v[1].v;                  /* top right */
    q[2] = v[0]; q[2].y = v[1].y; q[2].u = v[1].u; q[2].v = v[0].v;                  /* bottom left */
    q[3] = v[1];                                                                     /* bottom right */
    sceGuDrawArray(GU_TRIANGLE_STRIP, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 4, 0, q);
}
