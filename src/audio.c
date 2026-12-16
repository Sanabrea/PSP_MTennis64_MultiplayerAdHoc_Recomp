/* Audio: the game's audio tasks, run by audio_hle.c (the game's own microcode in C, bit-exact) on the
 * PSP's Media Engine while the main CPU runs the game, and the buffers the game hands the AI, played.
 *
 * Determinism (ad hoc lockstep) and room for the Media Engine:
 * - A task's completion reaches the game at once, as before. Its writes go into the game's RAM five
 *   tasks later (when the game starts task N+5, those of task N): the same emulated moment on every
 *   machine, whatever the Media Engine's speed. When the game runs late it starts several audio
 *   tasks in a row, 1.5 ms apart on the PSP (3-4 in doubles, where a drawn frame takes ~60 ms); with
 *   three tasks of room the game waited for the Media Engine 1.2 s in 4.5 minutes of simulated
 *   doubles (PSP timing), with five 0.2 s. The RAM is the same as with writes applied at once,
 *   except where the game itself writes over what a task just wrote (scene changes: deterministic,
 *   see NOTES.md).
 * - A task reads what earlier tasks wrote whether or not it is in the RAM yet (the four before's
 *   writes are overlaid, older first: audio_rsp.cpp), as on the RSP.
 * - Everything a task reads is copied when it starts (AudSnap, ~16 KB): the game changes some of
 *   it while the task may still run (the next command list is built in the same place, decoder
 *   states are reset, delay lines cleared). The Media Engine reads only that and the microcode's
 *   own data, so its timing never matters. MT_AUDIO_RACE checks that nothing else is read.
 * - The Media Engine writes only its job (64-byte lines of its own); the main CPU copies the writes
 *   in. The AI buffers are played once the tasks before them are in.
 *
 * MT_AUDIO (host): off (tasks discarded), dry (run, writes thrown away), on (default: HLE, the
 * microcode for anything it does not do), asp (the recompiled microcode only), check (both on
 * every task, compared). MT_AUDIO_DEPTH (host): 5 (default), 4 .. 1, or 0 (writes in at once).
 * MT_WAV=file (host): what the AI plays, as a WAV file (game time); MT_WAV_OUT=file: what the PSP's
 * speaker would play (aout.c, real time). MT_AUDIO_RACE=1 (host): logs RAM a task
 * read that the game changed within 5 tasks (what the copy at the start must cover). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "snap.h"
#include "audio.h"
#include "audio_rsp.h"
#include "aout.h"

enum { M_OFF, M_DRY, M_ON, M_ASP, M_CHECK };
static int aud_mode = -1, depth = AUD_DEPTH_MAX;
static int wp_on = -1;                  /* skip the copies the next tasks make useless (below); 0: every copy
                                         * (MT_AUDIO_COPYALL on the Mac, a failed check, not M_ON) */

/* A job for the Media Engine. The main CPU fills the first part before starting it; the job
 * writes only the second; the main CPU reads that once the job is done. */
#define NJOB (AUD_DEPTH_MAX + 1)       /* depth + 1 at most */
typedef struct __attribute__((aligned(64))) {
    uint32_t task[16];
    const AudWrites* prev[AUD_DEPTH_MAX - 1];   /* the tasks before's writes not in the RAM yet, the newest first (then NULL) */
    AudSnap snap;
    int32_t result __attribute__((aligned(64)));
    uint32_t fallback;                 /* the HLE left the task to the microcode */
    AudStats stats;
    AudWrites out;
} AudJob;
static AudJob jobs[NJOB];
static struct { uint64_t sim_done; } jinfo[NJOB];   /* the main CPU's own notes */
static uint32_t next_seq = 1, applied_seq;   /* tasks 1..next_seq-1 started, ..applied_seq in RAM */
static uint32_t ucode_loop;                  /* the word at DMEM 0xE when a task starts */
static uint32_t ucode_data = ~0u;

static uint32_t phys(uint32_t a) {
    if (!a) return 0;
    return (a & 0xC0000000u) == 0x80000000u ? a & 0x1FFFFFFFu : (uint32_t)mt_xlat_slow(A(a)) & 0x1FFFFFFFu;
}
static inline uint32_t ram_w(uint32_t p) { return p + 4 <= RDRAM_SIZE ? *(const uint32_t*)(const void*)(g_rdram + p) : 0; }
static inline uint32_t ram_b(uint32_t p) { return p < RDRAM_SIZE ? g_rdram[p ^ 3] : 0; }

static int mode(void) {
    if (aud_mode < 0) {
        const char* e = getenv("MT_AUDIO");
        static const char* const names[] = { "off", "dry", "on", "asp", "check" };
        aud_mode = M_ON;
        for (int i = 0; e && i < 5; i++) if (!strcmp(e, names[i])) aud_mode = i;
#ifdef MT_HOST
        if ((e = getenv("MT_AUDIO_DEPTH"))) depth = atoi(e) < 0 ? 0 : atoi(e) > AUD_DEPTH_MAX ? AUD_DEPTH_MAX : atoi(e);
        { extern int aud_sim_old; const char* o = getenv("MT_SIM_ME"); aud_sim_old = o && !strcmp(o, "old"); }
#endif
        wp_on = aud_mode == M_ON && depth >= 2;
#ifdef MT_HOST
        if (getenv("MT_AUDIO_COPYALL")) wp_on = 0;
#endif
        LOGI(LOG_AI, "audio tasks: MT_AUDIO=%s, writes in %d tasks later; copies the next tasks make useless %s", names[aud_mode], depth, wp_on ? "skipped" : "made");
    }
    return aud_mode;
}

/* ---- the copy made when a task starts ---- */

/* n bytes at dram, as rsp_dma_read rounds them (8-byte aligned; it will look for this address) */
static void snap_add(AudSnap* s, uint32_t dram, uint32_t n) {
    dram &= 0xFFFFF8;
    if (!n || dram + n > RDRAM_SIZE) return;
    uint32_t h = aud_snap_hash(dram);
    if (s->n) {                                     /* r[0], the list, is not looked up by address */
        for (uint32_t i = 0; i < AUD_SNAP_SLOTS && s->slot[h]; i++, h = (h + 1) & (AUD_SNAP_SLOTS - 1)) {
            AudRange* r = &s->r[s->slot[h] - 1];
            if (r->dram == dram) {
                if (r->len >= n) return;            /* already there */
                break;                              /* longer now: a new copy takes the slot */
            }
        }
    }
    if (s->n == AUD_SNAP_RANGES || s->used + n > AUD_SNAP_BYTES) { s->over++; return; }
    s->r[s->n].dram = dram; s->r[s->n].len = n; s->r[s->n].at = s->used;
    memcpy(s->bytes + s->used, g_rdram + dram, n);  /* same layout, 8-byte aligned */
    s->used += n;
    if (s->n) s->slot[h] = (uint16_t)(s->n + 1);
    s->n++;
}
static inline uint32_t dma_len(uint32_t len) { return ((len & 0xFFF) | 7) + 1; }   /* as rsp_dma_read */

/* ---- what each task writes, known from its list when it starts ----
 * SAVEBUFF and the ADPCM, resampler and envelope states: audio_hle.c writes exactly these, in list
 * order (checked when the task is applied; if not, an error, and every copy is made from then on).
 * A map keeps, for each 16 bytes, the newest started task that writes all of them. With it the
 * main CPU copies less, and the RAM is the same as before at every audio_sync (so at every hash), as
 * are the AI buffers:
 *  - at the start, a read whose 16-byte pieces a task not in the RAM yet (an overlay, or this task
 *    earlier in its list) wrote last is not copied: those writes serve it;
 *  - when a task is applied, the pieces a later task (of the depth - 1 after it) writes again are
 *    not copied into the RAM: every task that starts before that one is in the RAM has it as an
 *    overlay, and then it lands. Only in 4 KB pages that tasks read (data passed from task to task:
 *    the reverb's delay line, the states), never over an AI buffer (ai_flush reads those from RAM).
 * The map is made of 1 KB pieces (a 4 KB page's 256 entries), taken when a page is first written,
 * LW_PAGES at most (then that page is copied as before). */
#define WP_MAX AUD_MAX_WRITES
#define LW_PAGES 32
typedef struct {
    uint32_t n, d[WP_MAX], l[WP_MAX];   /* in list order, for the check */
    uint16_t full[WP_MAX], sup[WP_MAX]; /* its whole 16-byte pieces, and how many a later write took over */
} WPred;
static WPred wpred[NJOB];
static uint8_t lw_idx[RDRAM_SIZE >> 12];                 /* page -> its map piece + 1 */
static uint32_t lw_seq[LW_PAGES][256], lw_used, lw_set, lw_chk;
static uint8_t lw_wi[LW_PAGES][256];                    /* which write of that task */
static int16_t wp_of[AUD_MAX_WRITES];                    /* apply_one: a write's place in its prediction (-1: none) */
static uint32_t read_pg[(RDRAM_SIZE >> 12) / 32];
static struct { uint32_t phys, len; } ai_seen[8];

static int pg_read(uint32_t d, uint32_t n) {
    for (uint32_t p = d >> 12, e = (d + n - 1) >> 12; p <= e; p++) if (p >= (RDRAM_SIZE >> 12) || !(read_pg[p >> 5] & (1u << (p & 31)))) return 0;
    return 1;
}
static void pg_mark(uint32_t d, uint32_t n) {
    for (uint32_t p = d >> 12, e = (d + n - 1) >> 12; p <= e && p < (RDRAM_SIZE >> 12); p++) read_pg[p >> 5] |= 1u << (p & 31);
}
/* task seq will write [d, d+n) (its write number w->n): in the map, the 16-byte pieces it fills
 * whole, in pages tasks read; a piece an unapplied write had (this task's earlier ones included)
 * counts as taken over for that write */
static void wp_add(WPred* w, uint32_t seq, uint32_t d, uint32_t n) {
    if (w->n == WP_MAX || d + n > RDRAM_SIZE) return;    /* not predicted: copied */
    uint32_t i = w->n++, u = (d + 15) >> 4, e = (d + n) >> 4;
    w->d[i] = d; w->l[i] = n; w->sup[i] = 0;
    w->full[i] = (uint16_t)(e > u ? e - u : 0);
    if (e <= u || !pg_read(d, n)) return;
    while (u < e) {
        uint32_t p = u >> 8, pe = (p + 1) << 8 < e ? (p + 1) << 8 : e;
        uint32_t k = lw_idx[p];
        if (!k && lw_used < LW_PAGES) k = lw_idx[p] = (uint8_t)(++lw_used);
        if (!k) { u = pe; continue; }
        uint32_t* ms = lw_seq[k - 1];
        uint8_t* mw = lw_wi[k - 1];
        lw_set += pe - u;
        for (; u < pe; u++) {
            uint32_t o = ms[u & 255];
            if ((int32_t)(o - applied_seq) > 0) wpred[o % NJOB].sup[mw[u & 255]]++;
            ms[u & 255] = seq; mw[u & 255] = (uint8_t)i;
        }
    }
}
/* the 16-byte pieces from u on that a task after seq writes last: how many (up to e) */
static uint32_t lw_run(uint32_t seq, uint32_t u, uint32_t e) {
    uint32_t u0 = u;
    while (u < e) {
        uint32_t k = lw_idx[u >> 8];
        if (!k) break;
        const uint32_t* m = lw_seq[k - 1];
        uint32_t pe = ((u >> 8) + 1) << 8 < e ? ((u >> 8) + 1) << 8 : e, a = u;
        while (u < pe && (int32_t)(m[u & 255] - seq) > 0) u++;
        lw_chk += u - a + 1;
        if (u < pe) break;
    }
    return u - u0;
}
static int lw_after(uint32_t seq, uint32_t d, uint32_t n) {
    uint32_t u = d >> 4, e = (d + n + 15) >> 4;
    return lw_run(seq, u, e) == e - u;
}
static int ai_over(uint32_t d, uint32_t n) {
    for (int i = 0; i < 8; i++) if (ai_seen[i].len && d < ai_seen[i].phys + ai_seen[i].len && ai_seen[i].phys < d + n) return 1;
    return 0;
}
/* task seq's writes as its list said (in order; others may come between): wp_of for each */
static void wp_check(uint32_t seq, const AudWrites* o) {
    const WPred* w = &wpred[seq % NJOB];
    uint32_t i = 0;
    for (uint32_t k = 0; k < o->n; k++) {
        if (i < w->n && o->w[k].dram == w->d[i] && o->w[k].len == w->l[i]) wp_of[k] = (int16_t)i++;
        else wp_of[k] = -1;
    }
    if (i < w->n) {
        wp_on = 0;
        LOG_N(3, LV_ERROR, LOG_SP, "audio task %u did not write 0x%06X +%u as its list says: every copy made from now on", (unsigned)seq, (unsigned)w->d[i], (unsigned)w->l[i]);
    }
}
/* write k of task seq into the RAM, but for the 16-byte pieces a later write takes over: bytes copied */
static uint32_t apply_write(uint32_t seq, uint32_t k, uint32_t d, uint32_t n, const uint8_t* src, int skip) {
    const WPred* w = &wpred[seq % NJOB];
    int i = skip ? wp_of[k] : -1;
    if (i < 0 || !w->sup[i]) { memcpy(g_rdram + d, src, n); return n; }
    if (w->sup[i] == w->full[i] && !((d | n) & 15)) return 0;   /* all taken over */
    uint32_t copied = 0, end = d + n;
    for (uint32_t u = d >> 4, e = (end + 15) >> 4; u < e; ) {
        u += lw_run(seq, u, e);
        if (u == e) break;
        uint32_t a = u;                                /* then the pieces to copy */
        while (u < e && lw_run(seq, u, u + 1) == 0) u++;
        uint32_t lo = a << 4 > d ? a << 4 : d, hi = u << 4 < end ? u << 4 : end;
        memcpy(g_rdram + lo, src + (lo - d), hi - lo);
        copied += hi - lo;
    }
    return copied;
}

/* Every read the task's commands make (audio_hle.c and the microcode read the same): the list,
 * decoder states (ADPCM: its own, or the loop's when looping: the word at DMEM 0xE, set by
 * SETLOOP), resampler and envelope states, LOADBUFF (samples, delay lines), ADPCM codebooks; but not
 * what cov (nc predictions: this task's own so far, then the overlays') covers. Its writes go into self. */
static void snap_take(AudSnap* s, const uint32_t* task, uint32_t seq, WPred* self, int skip) {
    s->n = s->used = s->over = 0;
    memset(s->slot, 0, sizeof(s->slot));
    self->n = 0;
    uint32_t list = task[12], len = task[13];
    if (len > 16384 || list + len > RDRAM_SIZE) { s->over++; return; }
    snap_add(s, list, ((list & 7) + len + 15) & ~7u);
    if (task[6] != ucode_data) {
        ucode_data = task[6];
        ucode_loop = ram_b(ucode_data + 0xE) << 24 | ram_b(ucode_data + 0xF) << 16 | ram_b(ucode_data + 0x10) << 8 | ram_b(ucode_data + 0x11);
    }
    uint32_t loop = ucode_loop;
#define SNAP_READ(dram, n) do { uint32_t d_ = (dram) & 0xFFFFF8, n_ = (n); pg_mark(d_, n_); if (!skip || !lw_after(applied_seq, d_, n_)) snap_add(s, d_, n_); } while (0)
    for (uint32_t c = 0; c + 8 <= len; c += 8) {
        uint32_t w0 = ram_w(list + c), w1 = ram_w(list + c + 4);
        switch ((w0 >> 24) & 0x7F) {
        case 1: if (!((w1 >> 28) & 1)) SNAP_READ(((w1 >> 28) & 2) ? loop : w0 & 0xFFFFFF, 32);
                wp_add(self, seq, w0 & 0xFFFFF8, 32); break;
        case 3: if (!((w0 >> 16) & 1)) SNAP_READ(w1 & 0xFFFFFF, dma_len(0x4F));
                wp_add(self, seq, w1 & 0xFFFFF8, dma_len(0x4F)); break;
        case 4: { uint32_t n = (w0 >> 12) & 0xFFF; if (n) SNAP_READ(w1 & 0xFFFFFF, dma_len(n - 1)); break; }
        case 5: if (!(w1 >> 30)) SNAP_READ(w0 & 0xFFFFFF, dma_len(0xF));
                wp_add(self, seq, w0 & 0xFFFFF8, dma_len(0xF)); break;
        case 6: { uint32_t n = (w0 >> 12) & 0xFFF; if (n) wp_add(self, seq, w1 & 0xFFFFF8, dma_len(n - 1)); break; }
        case 11: { uint32_t n = w0 & 0xFFFF; if (n && n <= 0xB00) snap_add(s, w1 & 0xFFFFFF, dma_len(n - 1)); break; }
        case 15: loop = w1 & 0xFFFFFF; break;
        }
    }
#undef SNAP_READ
}

/* ---- the job (Media Engine, or the main CPU) ---- */

/* the command list as the task's DMA reads it (8-byte aligned; whole commands), from the copy made
 * at the start: NULL if it is not there (then the microcode runs the task) */
static const uint8_t* job_list(const AudJob* j, uint32_t* len) {
    const AudRange* l = &j->snap.r[0];
    uint32_t base = j->task[12] & 0xFFFFF8;
    *len = (j->task[13] + 7) & ~7u;
    if (!j->snap.n || base < l->dram || base + *len > l->dram + l->len) return NULL;
    return j->snap.bytes + l->at + (base - l->dram);
}
static void job_run(void* arg) {
    AudJob* j = (AudJob*)arg;
    const int on_me = aud_on_me();               /* counts its time (CP0) and keeps DMEM in its own memory */
    uint32_t c0 = on_me ? aud_cyc() : 0;
    aud_use_me_memory(on_me);
    aud_setup(g_rdram, RDRAM_SIZE, j->task, &j->out, j->prev, &j->snap);
    uint32_t c1 = on_me ? aud_cyc() : 0, len;
    const uint8_t* list = job_list(j, &len);
    int r;
    if (list && aud_hle_ok(list, len)) { r = aud_hle_task(j->task); j->fallback = 0; }
    else { r = aud_asp(j->task); j->fallback = 1; }
    if (on_me) { aud_stats.cyc[AUD_CY_SETUP] = c1 - c0; aud_stats.cyc[AUD_CY_JOB] = aud_cyc() - c0; }
    j->stats = aud_stats;
    j->result = r;
}

/* MT_AUDIO=check (host): the microcode, then the HLE from the same DMEM, compared */
static uint8_t dm_asp[4096];
static AudWrites chk_out;
static uint64_t chk_tasks, chk_bad, chk_fallback, chk_asp_us, chk_hle_us;
static uint8_t dm_start[4096];
static void job_check(AudJob* j) {
    aud_setup(g_rdram, RDRAM_SIZE, j->task, &j->out, j->prev, &j->snap);
    memcpy(dm_start, rsp_dmem, sizeof(dm_start));
    uint64_t t0 = plat_time_us();
    int r1 = aud_asp(j->task);
    chk_asp_us += plat_time_us() - t0;
    memcpy(dm_asp, rsp_dmem, sizeof(dm_asp));
    memcpy(rsp_dmem, dm_start, sizeof(dm_start));
    aud_set_out(&chk_out);
    j->result = r1; j->fallback = 0;
    chk_tasks++;
    uint32_t len;
    const uint8_t* list = job_list(j, &len);
    if (!list || !aud_hle_ok(list, len)) { j->stats = aud_stats; chk_fallback++; memcpy(rsp_dmem, dm_asp, sizeof(dm_asp)); return; }
    t0 = plat_time_us();
    int r2 = aud_hle_task(j->task);
    chk_hle_us += plat_time_us() - t0;
    j->stats = aud_stats;
    const AudWrites *a = &j->out, *b = &chk_out;
    int bad = r1 != r2 || a->n != b->n || a->used != b->used, wbad = -1;
    uint32_t wat = 0;
    for (uint32_t i = 0; !bad && i < a->n; i++) {
        if (a->w[i].dram != b->w[i].dram || a->w[i].len != b->w[i].len) { bad = 1; wbad = (int)i; break; }
        for (uint32_t k = 0; k < a->w[i].len; k++)
            if (a->bytes[a->w[i].at + k] != b->bytes[b->w[i].at + k]) { bad = 1; wbad = (int)i; wat = k; break; }
    }
    char ranges[200]; int rn = 0, nr = 0;
    ranges[0] = 0;
    for (uint32_t x = 0; x < 4096; x++) {
        if (dm_asp[x ^ 3] == rsp_dmem[x ^ 3]) continue;
        uint32_t y = x;
        while (y + 1 < 4096 && dm_asp[(y + 1) ^ 3] != rsp_dmem[(y + 1) ^ 3]) y++;
        if (nr++ < 8 && rn < (int)sizeof(ranges) - 12) rn += snprintf(ranges + rn, sizeof(ranges) - rn, " %03X-%03X", (unsigned)x, (unsigned)y);
        x = y;
    }
    if (nr) bad = 1;
    if (bad) {
        chk_bad++;
        LOG_N(20, LV_ERROR, LOG_SP, "audio check: a task differs (exit %d/%d, writes %u/%u, %u/%u bytes; first bad write %d (RAM 0x%06X) at +%u; DMEM ranges %d:%s)",
              r1, r2, (unsigned)a->n, (unsigned)b->n, (unsigned)a->used, (unsigned)b->used,
              wbad, wbad >= 0 ? (unsigned)a->w[wbad].dram : 0u, (unsigned)wat, nr, ranges);
    }
    memcpy(rsp_dmem, dm_asp, sizeof(dm_asp));   /* go on from the microcode's state */
}

/* ---- MT_AUDIO_RACE (host): RAM a task read live (not copied) that the game changed 1-AUD_DEPTH_MAX tasks later ---- */
#ifdef MT_HOST
typedef struct { uint32_t dram, n; uint64_t h; } RaceRead;
typedef struct { RaceRead r[512]; uint32_t n; uint32_t wd[AUD_MAX_WRITES], wl[AUD_MAX_WRITES], wn; } RaceJob;
static RaceRead race_cur[512];
static uint32_t race_cur_n, race_seq;
static int race_on = -1;
static RaceJob* race_hist;
static uint64_t race_diff[8], race_same[8], race_skip[8];
static uint64_t race_hash(const uint8_t* p, uint32_t n) { uint64_t h = 1469598103934665603ull; for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
void race_note(const uint8_t* ram, uint32_t dram, uint32_t n) {
    if (race_on > 0 && race_cur_n < 512 && dram + n <= RDRAM_SIZE) { RaceRead* r = &race_cur[race_cur_n++]; r->dram = dram; r->n = n; r->h = race_hash(ram + dram, n); }
}
static int race_written(uint32_t lo, uint32_t hi, uint32_t from) {
    for (uint32_t s = from; s < race_seq; s++) {
        RaceJob* j = &race_hist[s & 7];
        for (uint32_t k = 0; k < j->wn; k++) if (j->wd[k] < hi && j->wd[k] + j->wl[k] > lo) return 1;
    }
    return 0;
}
static void race_check(void) {          /* at a StartGo, before anything is applied */
    if (race_on < 0) { race_on = getenv("MT_AUDIO_RACE") != NULL; if (race_on) race_hist = calloc(8, sizeof(RaceJob)); }
    if (race_on <= 0) return;
    for (uint32_t lag = 1; lag <= AUD_DEPTH_MAX && lag <= race_seq; lag++) {
        uint32_t k = race_seq - lag;
        RaceJob* j = &race_hist[k & 7];
        for (uint32_t i = 0; i < j->n; i++) {
            RaceRead* r = &j->r[i];
            if (race_written(r->dram, r->dram + r->n, k)) { race_skip[lag]++; continue; }
            if (race_hash(g_rdram + r->dram, r->n) != r->h) {
                race_diff[lag]++;
                LOG_N(20, LV_WARN, LOG_SP, "race: RAM 0x%06X +%u read by audio task %u changed %u tasks later", (unsigned)r->dram, (unsigned)r->n, (unsigned)k, (unsigned)lag);
            } else race_same[lag]++;
        }
    }
}
static void race_job_done(const AudWrites* o) {
    if (race_on <= 0) return;
    RaceJob* j = &race_hist[race_seq & 7];
    memcpy(j->r, race_cur, race_cur_n * sizeof(RaceRead)); j->n = race_cur_n; race_cur_n = 0;
    j->wn = o->n; for (uint32_t k = 0; k < o->n; k++) { j->wd[k] = o->w[k].dram; j->wl[k] = o->w[k].len; }
    race_seq++;
}
#else
static void race_check(void) {}
static void race_job_done(const AudWrites* o) { (void)o; }
#endif

/* ---- the Media Engine's cost on the PSP (host: MT_GFX_SLOW=psp, tools/psp-sim) ----
 * Fitted to the PSP's log of 2026-12-11 (3f5f8b07: the attract demo, RAM identical to the Mac's
 * through VI 1500): jobs sampled with little overlay work took 2.0x the per-unit estimates below
 * (5344 us for task 300, 5768 for 600), and the heavy windows saturated the Media Engine (100
 * waits, 762 ms in VI 1200-1500) once the old overlay's scans (~0.03 us each) are added.
 * The units' estimates come from the PSP code's instructions (old: before 2026-12-11; new: the
 * kernels as now, from their compiled loops: ADPCM 0.49x, resample 0.70x from a plain copy (0.83x
 * with every clamp) and 0.97x in place, envelope 0.86x (0.54x at gain 0), mixer 0.31x). MT_SIM_ME=old prices the code of fccb1f4 (to check
 * the fit against that log), new (default) the code as built now. Refit from the per-kernel CP0
 * counts in the PSP's log (audio on the Media Engine ... lines) when one exists. */
#define ME_K          2.25f    /* real / estimate: 2.0 on the light jobs sampled, 2.25 reproduces the heavy windows' waits */
#define ME_US_SCAN    0.03f    /* per earlier write looked at for a DMA row */
#define ME_US_WORD    0.02f    /* per word taken from one */
#define ME_US_BASE    30.0f
#define ME_US_CMD     0.25f
#define ME_US_ADPCM   1.10f    /* per frame of 16 samples */
#define ME_US_RESAMP  2.60f    /* per 8 outputs, in the microcode's order (output over the input) */
#define ME_US_RESAMP_FAST 2.15f/* per 8 outputs, from a plain copy of the input */
#define ME_US_ENVMIX_BUF  0.80f/* per 8 samples into one of the 4 buffers */
#define ME_US_ENVMIX_ZERO 0.26f/* the same at gain 0: a range check */
#define ME_US_MIXER   0.80f    /* per 8 samples */
#define ME_US_DMA_KB  4.00f
static const float me_new[6] = { 0.49f, 0.97f, 0.70f, 0.86f, 0.31f, 0.54f };   /* ADPCM, resample, resample fast (tame table; 0.83 with every clamp), envelope, mixer, envelope at gain 0 */
/* The main CPU's part per task on the PSP: what the same code (the copy at the start with the map,
 * the copy into RAM) takes on the Mac, in its thread's own instructions, times the PSP/Mac ratio fitted on
 * the PSP's log (build a5b0b63, 2026-12-11: 221-582 us a task at the start, 103-218 into RAM; host
 * MT_SIM_AUD=start,apply for other ratios), plus the cache write-back and invalidation around the
 * Media Engine's job (26 and 17 us a task on the PSP). An earlier model priced bytes and map
 * pieces from guesses (0.03-0.04 us a piece): the PSP took 0.3. */
#define AUD_QUEUE_US 26.0f
#define AUD_COLLECT_US 17.0f
#ifdef MT_HOST
static float AUD_K_START = 7.7f, AUD_K_APPLY = 7.5f;   /* us per thousand Mac instructions: a5b0b63 on the PSP 490 and 190 us a task in matches; the Mac 63.6 and 25.2 thousand */
int g_audio_tid = -1;                  /* the thread that starts audio tasks (gfx.c: not the game's own CPU) */
#endif
static int sim_old = -1;
static float me_cost_us(const AudStats* s) {
    if (sim_old < 0) {
        const char* e = getenv("MT_SIM_ME"); sim_old = e && !strcmp(e, "old");
#ifdef MT_HOST
        if ((e = getenv("MT_SIM_AUD"))) { AUD_K_START = (float)atof(e); const char* c = strchr(e, ','); AUD_K_APPLY = c ? (float)atof(c + 1) : AUD_K_START; }
#endif
    }
    const float* f = me_new;
    static const float one[6] = { 1, 1, 1, 1, 1, 1 };
    if (sim_old) f = one;
    float est = ME_US_BASE + ME_US_CMD * s->cmds + f[0] * ME_US_ADPCM * s->adpcm_frames +
                f[1] * ME_US_RESAMP * (s->resample_groups - s->resample_fast) +
                ME_US_RESAMP_FAST * (f[2] * (s->resample_fast - s->resample_wild) + (sim_old ? 1.0f : 0.83f) * s->resample_wild) +
                f[3] * ME_US_ENVMIX_BUF * (4 * s->envmix_groups - s->envmix_zero) + f[5] * ME_US_ENVMIX_ZERO * s->envmix_zero +
                f[4] * ME_US_MIXER * s->mixer_groups + ME_US_DMA_KB * (s->dma_bytes / 1024.0f);
    float ovl = sim_old ? ME_US_SCAN * s->old_scan + ME_US_WORD * s->old_words : ME_US_SCAN * s->ovl_scan + ME_US_WORD * s->ovl_words;
    return ME_K * est + ovl;
}
static int sim = -1;                   /* host: simulating the PSP's timing */
static uint64_t sim_me_free;           /* when the simulated Media Engine is free */
#ifdef MT_HOST
/* The simulation's waits run Mac instructions in the game's thread: not the game's own work (that
 * is priced at the PSP's rate: counting the wait too would price it twice and more). */
static void spin_until(uint64_t t) { uint64_t c = plat_thread_instr(); while (plat_time_us() < t) { } sched_not_game(plat_thread_instr() - c); }
#else
static void spin_until(uint64_t t) { while (plat_time_us() < t) { } }
#endif

/* ---- per window, for the log ---- */
static struct { uint64_t tasks, me_us, me_max, wait_us, waits, cpu_us, cpu_snap, cpu_queue, cpu_collect, cpu_apply, lw_ops, fallbacks, write_b, skip_b, snap_b, snap_over, ram_b,
                adpcm, resample, resample_fast, resample_wild, envmix, envmix_zero, envmix_lanes, mixer, cmds, dma, dma_rows, ovl_scan, ovl_words,
                cyc[8], cyc_max, timed, mac_snap, mac_apply, mac_early, ai_early, ai_ram; } win;

static void ai_flush(void);

/* Task seq's writes into the game's RAM (waiting for its job if needed), then the AI buffers. */
static void apply_one(uint32_t seq) {
    AudJob* j = &jobs[seq % NJOB];
    uint64_t t0 = plat_time_us();
    if (sim > 0) spin_until(jinfo[seq % NJOB].sim_done);
    uint32_t waited = plat_me_wait(j, sizeof(*j));
    /* The EBOOT is ending (HOME): the Media Engine has left its jobs, this one may be half done;
     * nothing of it is used any more (the PSP test of f3e0df0 logged an error per PSP at the exit).
     * Counted as done: 2d00cb9 returned without it, and the exit's last RAM hash (audio_sync) then
     * waited for it forever, at the exit thread's priority: HOME left both PSPs on "Please wait..."
     * with even the power switch unanswered (the Mac: tools/mac-check, MT_EXIT_HOME). */
    if (plat_me_leaving()) { applied_seq = seq; return; }
    uint64_t t1 = plat_time_us();
    if (sim > 0) waited = (uint32_t)(t1 - t0);
    if (waited) { win.wait_us += waited; win.waits++; }
    if (t1 - t0 > waited) win.cpu_collect += t1 - t0 - waited;
    if (j->result) LOG_N(10, LV_ERROR, LOG_SP, "audio task: the microcode stopped (exit %d)", (int)j->result);
    if (j->out.bad) LOG_N(10, LV_ERROR, LOG_SP, "audio task: %u DMAs not done (IMEM, or more than %u writes / %u bytes)", (unsigned)j->out.bad, AUD_MAX_WRITES, AUD_WRITE_BYTES);
    if (j->fallback) win.fallbacks++;
    const AudStats* s = &j->stats;
#ifdef MT_HOST
    {   static int dump = -1; if (dump < 0) dump = getenv("MT_AUDIO_TASKLOG") != NULL;
        if (dump && (seq % 300 == 0 || seq % 300 == 299 || seq % 300 == 1))
            LOGI(LOG_PERF, "audio task %u: %u cmds, %u adpcm, %u res (%u fast), %u env (%u zero), %u mixer, %u dma B, %u rows, %u scans, %u words, model %u us",
                 (unsigned)seq, (unsigned)s->cmds, (unsigned)s->adpcm_frames, (unsigned)s->resample_groups, (unsigned)s->resample_fast, (unsigned)s->envmix_groups,
                 (unsigned)s->envmix_zero, (unsigned)s->mixer_groups, (unsigned)s->dma_bytes, (unsigned)s->dma_rows, (unsigned)s->ovl_scan, (unsigned)s->ovl_words, (unsigned)me_cost_us(s)); }
#endif
    win.adpcm += s->adpcm_frames; win.resample += s->resample_groups; win.envmix += s->envmix_groups;
    win.resample_fast += s->resample_fast; win.envmix_zero += s->envmix_zero;
    win.mixer += s->mixer_groups; win.cmds += s->cmds; win.dma += s->dma_bytes;
    win.dma_rows += s->dma_rows; win.ram_b += s->ram_bytes; win.ovl_scan += s->ovl_scan; win.ovl_words += s->ovl_words; win.envmix_lanes += s->envmix_lanes; win.resample_wild += s->resample_wild;
    if (s->cyc[AUD_CY_JOB]) {                    /* the Media Engine's own count of this job */
        for (int k = 0; k < 8; k++) win.cyc[k] += s->cyc[k];
        if (s->cyc[AUD_CY_JOB] > win.cyc_max) win.cyc_max = s->cyc[AUD_CY_JOB];
        win.timed++;
        uint32_t tpms = plat_me_ticks_per_ms();
        if (tpms) {
            uint64_t us = (uint64_t)s->cyc[AUD_CY_JOB] * 1000 / tpms;
            win.me_us += us;
            if (us > win.me_max) win.me_max = us;
        }
    }
    uint32_t copied = 0, chk0 = lw_chk;
#ifdef MT_HOST
    uint64_t c0 = plat_thread_instr();
#endif
    if (mode() != M_DRY) {
        const AudWrites* o = &j->out;
        if (wp_on > 0) wp_check(seq, o);
        for (uint32_t i = 0; i < o->n; i++) {
            uint32_t d = o->w[i].dram, n = o->w[i].len;
            if (d + n > RDRAM_SIZE) continue;
            uint32_t c = apply_write(seq, i, d, n, o->bytes + o->w[i].at, wp_on > 0 && pg_read(d, n) && !ai_over(d, n));   /* both 8-byte aligned, same layout */
            copied += c;
            win.skip_b += n - c;
        }
    }
    win.write_b += copied;
    g_perf.audio_write_bytes += copied;
    applied_seq = seq;
    ai_flush();
    win.lw_ops += lw_chk - chk0;
#ifdef MT_HOST
    uint64_t mac = plat_thread_instr() - c0;
    win.mac_apply += mac;
    if (sim > 0) spin_until(plat_time_us() + (uint64_t)(AUD_K_APPLY * (float)mac / 1000.0f + AUD_COLLECT_US));
#endif
    win.cpu_us += plat_time_us() - t1;
    win.cpu_apply += plat_time_us() - t1;
}
static void apply_upto(uint32_t seq) {
    while (applied_seq < seq && applied_seq + 1 < next_seq) {
        uint32_t a = applied_seq;
        apply_one(a + 1);
        if (applied_seq == a) { LOG_N(3, LV_ERROR, LOG_SP, "audio task %u not collected: left (the loop waiting for it would never end)", (unsigned)(a + 1)); break; }
    }
}

/* osSpTaskStartGo with an M_AUDTASK: 1 when run (its completion is raised by the caller). */
int audio_task(uint32_t task) {
    if (mode() == M_OFF) return 0;
    static int sim_psp = -1;           /* the PSP's timing: only once real time has started (MT_PACED=n starts at VI n) */
    if (sim_psp < 0) { const char* e = getenv("MT_GFX_SLOW"); sim_psp = e && !strncmp(e, "psp", 3); }
    sim = sim_psp && !plat_unpaced();
    race_check();
    uint32_t seq = next_seq;
    if (depth && seq > (uint32_t)depth) apply_upto(seq - depth);
    uint64_t t0 = plat_time_us();
    AudJob* j = &jobs[seq % NJOB];
    for (int i = 0; i < 16; i++) j->task[i] = rd32(task + 4 * i);
    static const int ptr[] = { 4, 6, 8, 10, 11, 12, 14 };   /* as osSpTaskLoad: these to physical */
    for (unsigned i = 0; i < sizeof(ptr) / sizeof(ptr[0]); i++) j->task[ptr[i]] = phys(j->task[ptr[i]]);
    for (int k = 1; k < AUD_DEPTH_MAX; k++)
        j->prev[k - 1] = k < depth && applied_seq + (uint32_t)k < seq ? &jobs[(seq - (uint32_t)k) % NJOB].out : NULL;
    uint32_t set0 = lw_set, chk0 = lw_chk;
#ifdef MT_HOST
    uint64_t c0 = plat_thread_instr();
    g_audio_tid = sched_current_id();
#endif
    snap_take(&j->snap, j->task, seq, &wpred[seq % NJOB], wp_on > 0);
    float start_us = 0;
#ifdef MT_HOST
    { uint64_t mac = plat_thread_instr() - c0; win.mac_snap += mac; start_us = AUD_K_START * (float)mac / 1000.0f + AUD_QUEUE_US; }
#endif
    win.lw_ops += lw_set - set0 + lw_chk - chk0;
    win.snap_b += j->snap.used;
    uint64_t t_snap = plat_time_us();
    win.cpu_snap += t_snap - t0;
    if (j->snap.over) { win.snap_over++; LOG_N(5, LV_WARN, LOG_SP, "audio task: %u ranges not copied at the start (list %u bytes)", (unsigned)j->snap.over, (unsigned)j->task[13]); }
    next_seq++;
    uint64_t me_us = 0;
    if (mode() == M_CHECK) job_check(j);
    else if (mode() == M_ASP) {
        aud_setup(g_rdram, RDRAM_SIZE, j->task, &j->out, j->prev, &j->snap);
        j->result = aud_asp(j->task); j->fallback = 0; j->stats = aud_stats;
    } else { plat_me_start(job_run, j, sizeof(*j)); me_us = plat_me_last_us(); }
    if (plat_me_async()) win.cpu_queue += plat_time_us() - t_snap;
    race_job_done(&j->out);
    if (sim > 0) {
        /* the Media Engine's time for this job on the PSP, from its work (host: done already) */
        float me = me_cost_us(&j->stats);
        /* the PSP's CPU queues the job once the copy is done; the Mac ran the job itself in that
         * time (about 80 us, inside the modeled copy), which the PSP's CPU does not */
        uint64_t queued = t0 + (uint64_t)start_us;
        uint64_t start = sim_me_free > queued ? sim_me_free : queued;
        sim_me_free = jinfo[seq % NJOB].sim_done = start + (uint64_t)me;
        me_us = (uint64_t)me;
        spin_until(queued);
    }
    win.me_us += me_us;
    if (me_us > win.me_max) win.me_max = me_us;
    /* the main CPU's own part (the host runs the job itself: not counted) */
    uint64_t cpu = plat_time_us() - t0;
    if (!plat_me_async() && cpu >= me_us && sim <= 0) cpu -= me_us;
    win.cpu_us += cpu;
    g_perf.audio_us += plat_time_us() - t0;
    g_perf.audio_run++;
    win.tasks++;
    if (!depth) apply_upto(seq);
    audio_ai_early();
    return 1;
}

/* Every task's writes in now (the RAM hash, for comparing machines, then covers all of them). */
void audio_sync(void) { if (aud_mode > M_OFF) apply_upto(next_seq - 1); }

void audio_report(void) {
    if (!win.tasks) return;
    uint64_t n = win.tasks;
    LOGI(LOG_PERF, "audio: %llu tasks on the %s, %u us each (max %u)%s; main CPU %u us each, waited for it %llu times (%u.%u ms); copied %u B in, %u.%u KB out each (%u.%u KB not, written again by the next tasks); HLE left %llu to the microcode",
         (unsigned long long)n, plat_me_name(), (unsigned)(win.me_us / n), (unsigned)win.me_max, sim > 0 ? " (simulated)" : "",
         (unsigned)(win.cpu_us / n), (unsigned long long)win.waits, (unsigned)(win.wait_us / 1000), (unsigned)(win.wait_us / 100 % 10),
         (unsigned)(win.snap_b / n), (unsigned)(win.write_b / n / 1024), (unsigned)(win.write_b / n % 1024 * 10 / 1024),
         (unsigned)(win.skip_b / n / 1024), (unsigned)(win.skip_b / n % 1024 * 10 / 1024), (unsigned long long)win.fallbacks);
    LOGI(LOG_PERF, "audio main CPU per task: %u us copying at the start (with the list and the map), %u queueing (cache written back), %u collecting (cache invalidated), %u copying into RAM; %u map pieces",
         (unsigned)(win.cpu_snap / n), (unsigned)(win.cpu_queue / n), (unsigned)(win.cpu_collect / n), (unsigned)(win.cpu_apply / n), (unsigned)(win.lw_ops / n));
#ifdef MT_HOST
    LOGI(LOG_PERF, "audio main CPU per task on the Mac: %.1f thousand instructions copying at the start, %.1f copying into RAM, %.1f sending sound early",
         (double)win.mac_snap / (double)n / 1000.0, (double)win.mac_apply / (double)n / 1000.0, (double)win.mac_early / (double)n / 1000.0);
#endif
    LOGI(LOG_PERF, "audio to the speaker: %llu AI buffers as soon as the Media Engine had done their tasks, %llu once their writes were in the RAM",
         (unsigned long long)win.ai_early, (unsigned long long)win.ai_ram);
    if (win.ram_b) LOGW(LOG_SP, "audio: %llu bytes read from the RAM by the tasks (not in the copy made at the start): not deterministic", (unsigned long long)win.ram_b);
    LOGI(LOG_PERF, "audio work per task: %u commands, %u ADPCM frames, %u resample (%u%% from a plain copy), %u envelope (%u%% of the buffer passes at gain 0), %u mixer groups of 8, %u KB DMA",
         (unsigned)(win.cmds / n), (unsigned)(win.adpcm / n), (unsigned)(win.resample / n),
         (unsigned)(win.resample ? win.resample_fast * 100 / win.resample : 0), (unsigned)(win.envmix / n),
         (unsigned)(win.envmix ? win.envmix_zero * 100 / (4 * win.envmix) : 0), (unsigned)(win.mixer / n), (unsigned)(win.dma / n / 1024));
    LOGI(LOG_PERF, "audio DMA per task: %u rows read, %u earlier writes looked at for them, %u words taken from those; %u envelope buffer-groups with a gain per lane; %u resample groups with every clamp",
         (unsigned)(win.dma_rows / n), (unsigned)(win.ovl_scan / n), (unsigned)(win.ovl_words / n), (unsigned)(win.envmix_lanes / n), (unsigned)(win.resample_wild / n));
    if (win.timed) {                             /* the Media Engine's CP0 Count per task, by kind of work, and per unit */
        uint64_t t = win.timed;
        #define PU(k, units) ((units) != 0 ? (double)win.cyc[k] / (double)(units) : 0.0)
        LOGI(LOG_PERF, "audio on the Media Engine, Count ticks per task (%u per ms): job %llu (max %llu; setup %llu), ADPCM %llu (%.0f a frame), resample %llu (%.0f a group of 8), envelope %llu (%.0f a buffer-group), mixer %llu (%.0f a group), load/save %llu (%.1f a KB of DMA), other %llu",
             (unsigned)plat_me_ticks_per_ms(), (unsigned long long)(win.cyc[AUD_CY_JOB] / t), (unsigned long long)win.cyc_max, (unsigned long long)(win.cyc[AUD_CY_SETUP] / t),
             (unsigned long long)(win.cyc[AUD_CY_ADPCM] / t), PU(AUD_CY_ADPCM, win.adpcm),
             (unsigned long long)(win.cyc[AUD_CY_RESAMPLE] / t), PU(AUD_CY_RESAMPLE, win.resample),
             (unsigned long long)(win.cyc[AUD_CY_ENVMIX] / t), PU(AUD_CY_ENVMIX, 4 * win.envmix),
             (unsigned long long)(win.cyc[AUD_CY_MIXER] / t), PU(AUD_CY_MIXER, win.mixer),
             (unsigned long long)(win.cyc[AUD_CY_LOADSAVE] / t), PU(AUD_CY_LOADSAVE, win.dma / 1024),
             (unsigned long long)(win.cyc[AUD_CY_OTHER] / t));
        #undef PU
    }
    if (chk_tasks)
        LOGI(LOG_PERF, "audio check: %llu tasks, %llu differ, %llu not handled by the HLE; microcode %u us/task, HLE %u us/task",
             (unsigned long long)chk_tasks, (unsigned long long)chk_bad, (unsigned long long)chk_fallback,
             (unsigned)(chk_asp_us / chk_tasks), (unsigned)(chk_hle_us / chk_tasks));
#ifdef MT_HOST
    if (race_on > 0)
        LOGI(LOG_PERF, "audio race: changed/same/skipped after 1 task %llu/%llu/%llu, 2 tasks %llu/%llu/%llu, 3 tasks %llu/%llu/%llu, 4 tasks %llu/%llu/%llu, 5 tasks %llu/%llu/%llu",
             race_diff[1], race_same[1], race_skip[1], race_diff[2], race_same[2], race_skip[2], race_diff[3], race_same[3], race_skip[3],
             race_diff[4], race_same[4], race_skip[4], race_diff[5], race_same[5], race_skip[5]);
    memset(race_diff, 0, sizeof(race_diff)); memset(race_same, 0, sizeof(race_same)); memset(race_skip, 0, sizeof(race_skip));
#endif
    aout_report();
    plat_audio_report();
    memset(&win, 0, sizeof(win));
    chk_tasks = chk_bad = chk_fallback = chk_asp_us = chk_hle_us = 0;
}

/* ---- the AI: buffers given by osAiSetNextBuffer, played once the tasks before are in ---- */

static struct { uint32_t phys, len, after, sent; } aiq[8];
static uint32_t aiq_n;
static int ai_late = -1;               /* host MT_AI_LATE=1: each buffer only once its tasks are in the RAM (5 tasks later) */

void audio_set_freq(uint32_t hz) { if (hz) plat_audio_rate(hz); }

void audio_ai_buffer(uint32_t vaddr, uint32_t len) {
    if (mode() == M_OFF) return;
    if (aiq_n == 8) { if (!plat_me_leaving()) LOG_N(5, LV_WARN, LOG_AI, "AI buffer dropped (8 waiting for their audio tasks)"); return; }   /* (at the HOME exit the tasks are left: nothing to tell) */
    aiq[aiq_n].phys = phys(vaddr); aiq[aiq_n].len = len & ~3u; aiq[aiq_n].after = next_seq - 1; aiq[aiq_n].sent = 0; aiq_n++;
    {   /* never a skipped write over it (apply_one): the last 8 different buffers */
        static uint32_t ai_next;
        int i = 0;
        while (i < 8 && !(ai_seen[i].phys == phys(vaddr) && ai_seen[i].len >= (len & ~3u))) i++;
        if (i == 8) { ai_seen[ai_next & 7].phys = phys(vaddr); ai_seen[ai_next & 7].len = len & ~3u; ai_next++; }
    }
    if (applied_seq >= next_seq - 1) ai_flush();
    else audio_ai_early();
}

static void ai_flush(void) {
    uint32_t k = 0;
    while (k < aiq_n && aiq[k].after <= applied_seq) {
        uint32_t p = aiq[k].phys, len = aiq[k].len;
        if (!aiq[k].sent && p + len <= RDRAM_SIZE) { plat_audio_push((const uint32_t*)(const void*)(g_rdram + p), len / 4); win.ai_ram++; }
        k++;
    }
    if (k) { memmove(aiq, aiq + k, (aiq_n - k) * sizeof(aiq[0])); aiq_n -= k; }
}

/* An AI buffer's sound as soon as the Media Engine has done the tasks before it, not when their
 * writes go into the game's RAM (5 tasks later): the game's sound then reached the speaker in
 * bursts, up to 200 ms apart when a frame took long, and it ran dry (PSP log of a5b0b63: 1-5
 * times every 5 s). The buffer is read from the RAM with those tasks' writes over it, oldest
 * first: what the RAM will hold once they are in. Nothing is written into the RAM here, so the
 * game runs exactly as before. Called at each audio task, each graphics task and each VI. */
static uint32_t ai_tmp[0x4000 / 4];
static int ai_ready(uint32_t after);
/* the oldest buffer not sent yet, if it can go now; else -1 (ai_flush plays it from the RAM) */
static int ai_next(void) {
    for (uint32_t k = 0; k < aiq_n; k++) {
        if (aiq[k].sent) continue;
        if (aiq[k].after <= applied_seq || !ai_ready(aiq[k].after)) return -1;
        if (aiq[k].phys + aiq[k].len > RDRAM_SIZE || aiq[k].len > sizeof(ai_tmp)) return -1;
        return (int)k;
    }
    return -1;
}
static int ai_ready(uint32_t after) {
    for (uint32_t s = applied_seq + 1; s <= after; s++) {
        if (sim > 0) { if (plat_time_us() < jinfo[s % NJOB].sim_done) return 0; }
        else if (!plat_me_poll(&jobs[s % NJOB], sizeof(AudJob))) return 0;
    }
    return 1;
}
void audio_ai_early(void) {
    if (ai_late < 0) {
        ai_late = 0;
#ifdef MT_HOST
        ai_late = getenv("MT_AI_LATE") != NULL;
#endif
    }
    if (ai_late || aud_mode != M_ON || !depth) return;
    int k = ai_next();
    if (k < 0) return;                                 /* the usual case: nothing measured */
#ifdef MT_HOST
    uint64_t c0 = plat_thread_instr();
#endif
    for (; k >= 0; k = ai_next()) {
        uint32_t p = aiq[k].phys, len = aiq[k].len;
        memcpy(ai_tmp, g_rdram + p, len);
        for (uint32_t s = applied_seq + 1; s <= aiq[k].after; s++) {
            const AudWrites* o = &jobs[s % NJOB].out;
            for (uint32_t i = 0; i < o->n; i++) {
                uint32_t d = o->w[i].dram, n = o->w[i].len;
                uint32_t a = d > p ? d : p, b = d + n < p + len ? d + n : p + len;
                if (a < b) memcpy((uint8_t*)ai_tmp + (a - p), o->bytes + o->w[i].at + (a - d), b - a);   /* both 4-byte aligned: the same word layout */
            }
        }
        plat_audio_push(ai_tmp, len / 4);
        aiq[k].sent = 1;
        win.ai_early++;
    }
#ifdef MT_HOST
    uint64_t mac = plat_thread_instr() - c0;          /* the PSP's cost of it, as for the copies into RAM */
    win.mac_early += mac;
    sched_not_game(mac);                               /* priced here, whichever thread sends */
    if (sim > 0) spin_until(plat_time_us() + (uint64_t)(AUD_K_APPLY * (float)mac / 1000.0f));
#endif
}

/* An ad hoc session's start (snap.c): every task's writes in the RAM, then the maps that decide
 * which copies to skip as they are at boot, so both machines skip the same ones from here on. */
void audio_session_reset(void) {
    if (aud_mode <= M_OFF) return;
    apply_upto(next_seq - 1);
    memset(wpred, 0, sizeof(wpred));
    memset(lw_idx, 0, sizeof(lw_idx));
    memset(lw_seq, 0, sizeof(lw_seq));
    memset(lw_wi, 0, sizeof(lw_wi));
    lw_used = 0;
    memset(read_pg, 0, sizeof(read_pg));
    memset(ai_seen, 0, sizeof(ai_seen));
    ucode_data = ~0u;
    ucode_loop = 0;
}
