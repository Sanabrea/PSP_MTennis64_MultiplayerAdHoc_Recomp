/* Audio: the game's audio tasks, run by audio_hle.c (the game's own microcode in C, bit-exact) on the
 * PSP's Media Engine while the main CPU runs the game, and the buffers the game hands the AI, played.
 *
 * Determinism (ad hoc lockstep) and room for the Media Engine:
 * - A task's completion reaches the game at once, as before. Its writes go into the game's RAM three
 *   tasks later (when the game starts task N+3, those of task N): the same emulated moment on every
 *   machine, whatever the Media Engine's speed. When the game runs late it starts 2 or 3 audio
 *   tasks in a row, 1.5 ms apart on the PSP; with two tasks of room (depth 2) the main CPU waited
 *   for the Media Engine 40-96 times every 5 s in the PSP simulation, with three it has a game frame.
 *   The RAM is the same as with writes applied at once, except where the game itself writes over
 *   what a task just wrote (one scene change: deterministic, see NOTES.md).
 * - A task reads what earlier tasks wrote whether or not it is in the RAM yet (the two before's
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
 * every task, compared). MT_AUDIO_DEPTH (host): 3 (default), 2, 1, or 0 (writes in at once).
 * MT_WAV=file (host): what the AI plays, as a WAV file (game time); MT_WAV_OUT=file: what the PSP's
 * speaker would play (aout.c, real time). MT_AUDIO_RACE=1 (host): logs RAM a task
 * read that the game changed within 3 tasks (what the copy at the start must cover). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "audio.h"
#include "audio_rsp.h"
#include "aout.h"

enum { M_OFF, M_DRY, M_ON, M_ASP, M_CHECK };
static int aud_mode = -1, depth = 3;

/* A job for the Media Engine. The main CPU fills the first part before starting it; the job
 * writes only the second; the main CPU reads that once the job is done. */
#define NJOB 4                         /* depth + 1 */
typedef struct __attribute__((aligned(64))) {
    uint32_t task[16];
    const AudWrites* prev;             /* the task before's writes, not in the RAM yet (or NULL) */
    const AudWrites* prev2;            /* the one before that's */
    AudSnap snap;
    int32_t result __attribute__((aligned(64)));
    uint32_t fallback;                 /* the HLE left the task to the microcode */
    AudStats stats;
    AudWrites out;
    uint8_t dmem0[4096] __attribute__((aligned(64)));   /* DMEM before the HLE, for that */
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
        if ((e = getenv("MT_AUDIO_DEPTH"))) depth = atoi(e) < 0 ? 0 : atoi(e) > 3 ? 3 : atoi(e);
#endif
        LOGI(LOG_AI, "audio tasks: MT_AUDIO=%s, writes in %d tasks later", names[aud_mode], depth);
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

/* Every read the task's commands make (audio_hle.c and the microcode read the same): the list,
 * decoder states (ADPCM: its own, or the loop's when looping: the word at DMEM 0xE, set by
 * SETLOOP), resampler and envelope states, LOADBUFF (samples, delay lines), ADPCM codebooks. */
static void snap_take(AudSnap* s, const uint32_t* task) {
    s->n = s->used = s->over = 0;
    memset(s->slot, 0, sizeof(s->slot));
    uint32_t list = task[12], len = task[13];
    if (len > 16384 || list + len > RDRAM_SIZE) { s->over++; return; }
    snap_add(s, list, ((list & 7) + len + 15) & ~7u);
    if (task[6] != ucode_data) {
        ucode_data = task[6];
        ucode_loop = ram_b(ucode_data + 0xE) << 24 | ram_b(ucode_data + 0xF) << 16 | ram_b(ucode_data + 0x10) << 8 | ram_b(ucode_data + 0x11);
    }
    uint32_t loop = ucode_loop;
    for (uint32_t c = 0; c + 8 <= len; c += 8) {
        uint32_t w0 = ram_w(list + c), w1 = ram_w(list + c + 4);
        switch ((w0 >> 24) & 0x7F) {
        case 1: if (!((w1 >> 28) & 1)) snap_add(s, ((w1 >> 28) & 2) ? loop : w0 & 0xFFFFFF, 32); break;
        case 3: if (!((w0 >> 16) & 1)) snap_add(s, w1 & 0xFFFFFF, dma_len(0x4F)); break;
        case 4: { uint32_t n = (w0 >> 12) & 0xFFF; if (n) snap_add(s, w1 & 0xFFFFFF, dma_len(n - 1)); break; }
        case 5: if (!(w1 >> 30)) snap_add(s, w0 & 0xFFFFFF, dma_len(0xF)); break;
        case 11: { uint32_t n = w0 & 0xFFFF; if (n && n <= 0xB00) snap_add(s, w1 & 0xFFFFFF, dma_len(n - 1)); break; }
        case 15: loop = w1 & 0xFFFFFF; break;
        }
    }
}

/* ---- the job (Media Engine, or the main CPU) ---- */

static void job_run(void* arg) {
    AudJob* j = (AudJob*)arg;
    aud_setup(g_rdram, RDRAM_SIZE, j->task, &j->out, j->prev, j->prev2, &j->snap);
    memcpy(j->dmem0, rsp_dmem, sizeof(j->dmem0));
    int r = aud_hle_task(j->task);
    j->fallback = 0;
    if (r == AUD_HLE_FALLBACK) {
        memcpy(rsp_dmem, j->dmem0, sizeof(j->dmem0));
        aud_set_out(&j->out);
        j->fallback = 1;
        r = aud_asp(j->task);
    }
    j->stats = aud_stats;
    j->result = r;
}

/* MT_AUDIO=check (host): the microcode, then the HLE from the same DMEM, compared */
static uint8_t dm_asp[4096];
static AudWrites chk_out;
static uint64_t chk_tasks, chk_bad, chk_fallback, chk_asp_us, chk_hle_us;
static void job_check(AudJob* j) {
    aud_setup(g_rdram, RDRAM_SIZE, j->task, &j->out, j->prev, j->prev2, &j->snap);
    memcpy(j->dmem0, rsp_dmem, sizeof(j->dmem0));
    uint64_t t0 = plat_time_us();
    int r1 = aud_asp(j->task);
    chk_asp_us += plat_time_us() - t0;
    memcpy(dm_asp, rsp_dmem, sizeof(dm_asp));
    memcpy(rsp_dmem, j->dmem0, sizeof(j->dmem0));
    aud_set_out(&chk_out);
    t0 = plat_time_us();
    int r2 = aud_hle_task(j->task);
    chk_hle_us += plat_time_us() - t0;
    j->stats = aud_stats;
    j->result = r1; j->fallback = 0;
    chk_tasks++;
    if (r2 == AUD_HLE_FALLBACK) { chk_fallback++; memcpy(rsp_dmem, dm_asp, sizeof(dm_asp)); return; }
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

/* ---- MT_AUDIO_RACE (host): RAM a task read live (not copied) that the game changed 1-3 tasks later ---- */
#ifdef MT_HOST
typedef struct { uint32_t dram, n; uint64_t h; } RaceRead;
typedef struct { RaceRead r[512]; uint32_t n; uint32_t wd[AUD_MAX_WRITES], wl[AUD_MAX_WRITES], wn; } RaceJob;
static RaceRead race_cur[512];
static uint32_t race_cur_n, race_seq;
static int race_on = -1;
static RaceJob* race_hist;
static uint64_t race_diff[4], race_same[4], race_skip[4];
static uint64_t race_hash(const uint8_t* p, uint32_t n) { uint64_t h = 1469598103934665603ull; for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
void race_note(const uint8_t* ram, uint32_t dram, uint32_t n) {
    if (race_on > 0 && race_cur_n < 512 && dram + n <= RDRAM_SIZE) { RaceRead* r = &race_cur[race_cur_n++]; r->dram = dram; r->n = n; r->h = race_hash(ram + dram, n); }
}
static int race_written(uint32_t lo, uint32_t hi, uint32_t from) {
    for (uint32_t s = from; s < race_seq; s++) {
        RaceJob* j = &race_hist[s & 3];
        for (uint32_t k = 0; k < j->wn; k++) if (j->wd[k] < hi && j->wd[k] + j->wl[k] > lo) return 1;
    }
    return 0;
}
static void race_check(void) {          /* at a StartGo, before anything is applied */
    if (race_on < 0) { race_on = getenv("MT_AUDIO_RACE") != NULL; if (race_on) race_hist = calloc(4, sizeof(RaceJob)); }
    if (race_on <= 0) return;
    for (uint32_t lag = 1; lag <= 3 && lag <= race_seq; lag++) {
        uint32_t k = race_seq - lag;
        RaceJob* j = &race_hist[k & 3];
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
    RaceJob* j = &race_hist[race_seq & 3];
    memcpy(j->r, race_cur, race_cur_n * sizeof(RaceRead)); j->n = race_cur_n; race_cur_n = 0;
    j->wn = o->n; for (uint32_t k = 0; k < o->n; k++) { j->wd[k] = o->w[k].dram; j->wl[k] = o->w[k].len; }
    race_seq++;
}
#else
static void race_check(void) {}
static void race_job_done(const AudWrites* o) { (void)o; }
#endif

/* ---- the Media Engine's cost on the PSP (host: MT_GFX_SLOW=psp, tools/psp-sim) ----
 * Estimated from the work the task did; refit from the PSP's log (audio lines) when one exists. */
#define ME_US_BASE    30.0f
#define ME_US_CMD     0.25f
#define ME_US_ADPCM   1.10f    /* per frame of 16 samples */
#define ME_US_RESAMP  2.60f    /* per 8 outputs, in the microcode's order (output over the input) */
#define ME_US_RESAMP_FAST 2.15f/* per 8 outputs, from a plain copy of the input (PSP code: 52 vs 76 instructions an output) */
#define ME_US_ENVMIX_BUF  0.80f/* per 8 samples into one of the 4 buffers (was 3.20 for all 4, 36 instructions a word) */
#define ME_US_ENVMIX_ZERO 0.26f/* the same at gain 0: a range check (12 instructions a word) */
#define ME_US_MIXER   0.80f    /* per 8 samples */
#define ME_US_DMA_KB  4.00f
/* the main CPU's part per task, besides what it measures itself: the cache write-back before the
 * job, and the copies at the PSP's speed (snapshot in, writes out) */
#define CPU_US_BASE   20.0f
#define CPU_US_KB     5.00f
static float me_cost_us(const AudStats* s) {
    return ME_US_BASE + ME_US_CMD * s->cmds + ME_US_ADPCM * s->adpcm_frames +
           ME_US_RESAMP * (s->resample_groups - s->resample_fast) + ME_US_RESAMP_FAST * s->resample_fast +
           ME_US_ENVMIX_BUF * (4 * s->envmix_groups - s->envmix_zero) + ME_US_ENVMIX_ZERO * s->envmix_zero +
           ME_US_MIXER * s->mixer_groups + ME_US_DMA_KB * (s->dma_bytes / 1024.0f);
}
static int sim = -1;                   /* host: simulating the PSP's timing */
static uint64_t sim_me_free;           /* when the simulated Media Engine is free */
static void spin_until(uint64_t t) { while (plat_time_us() < t) { } }

/* ---- per window, for the log ---- */
static struct { uint64_t tasks, me_us, me_max, wait_us, waits, cpu_us, fallbacks, write_b, snap_b, snap_over,
                adpcm, resample, resample_fast, envmix, envmix_zero, mixer, cmds, dma; } win;

static void ai_flush(void);

/* Task seq's writes into the game's RAM (waiting for its job if needed), then the AI buffers. */
static void apply_one(uint32_t seq) {
    AudJob* j = &jobs[seq % NJOB];
    uint64_t t0 = plat_time_us();
    if (sim > 0) spin_until(jinfo[seq % NJOB].sim_done);
    uint32_t waited = plat_me_wait(j, sizeof(*j));
    uint64_t t1 = plat_time_us();
    if (sim > 0) waited = (uint32_t)(t1 - t0);
    if (waited) { win.wait_us += waited; win.waits++; }
    if (j->result) LOG_N(10, LV_ERROR, LOG_SP, "audio task: the microcode stopped (exit %d)", (int)j->result);
    if (j->out.bad) LOG_N(10, LV_ERROR, LOG_SP, "audio task: %u DMAs not done (IMEM, or more than %u writes / %u bytes)", (unsigned)j->out.bad, AUD_MAX_WRITES, AUD_WRITE_BYTES);
    if (j->fallback) win.fallbacks++;
    const AudStats* s = &j->stats;
    win.adpcm += s->adpcm_frames; win.resample += s->resample_groups; win.envmix += s->envmix_groups;
    win.resample_fast += s->resample_fast; win.envmix_zero += s->envmix_zero;
    win.mixer += s->mixer_groups; win.cmds += s->cmds; win.dma += s->dma_bytes;
    win.write_b += j->out.used;
    g_perf.audio_write_bytes += j->out.used;
    if (mode() != M_DRY) {
        const AudWrites* o = &j->out;
        for (uint32_t i = 0; i < o->n; i++) {
            uint32_t d = o->w[i].dram, n = o->w[i].len;
            if (d + n <= RDRAM_SIZE) memcpy(g_rdram + d, o->bytes + o->w[i].at, n);   /* both 8-byte aligned, same layout */
        }
    }
    applied_seq = seq;
    ai_flush();
    if (sim > 0) spin_until(plat_time_us() + (uint64_t)(CPU_US_KB * j->out.used / 1024.0f));
    win.cpu_us += plat_time_us() - t1;
}
static void apply_upto(uint32_t seq) { while (applied_seq < seq && applied_seq + 1 < next_seq) apply_one(applied_seq + 1); }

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
    j->prev = applied_seq + 1 < seq ? &jobs[(seq - 1) % NJOB].out : NULL;
    j->prev2 = applied_seq + 2 < seq ? &jobs[(seq - 2) % NJOB].out : NULL;
    snap_take(&j->snap, j->task);
    win.snap_b += j->snap.used;
    if (j->snap.over) { win.snap_over++; LOG_N(5, LV_WARN, LOG_SP, "audio task: %u ranges not copied at the start (list %u bytes)", (unsigned)j->snap.over, (unsigned)j->task[13]); }
    next_seq++;
    uint64_t me_us = 0;
    if (mode() == M_CHECK) job_check(j);
    else if (mode() == M_ASP) {
        aud_setup(g_rdram, RDRAM_SIZE, j->task, &j->out, j->prev, j->prev2, &j->snap);
        j->result = aud_asp(j->task); j->fallback = 0; j->stats = aud_stats;
    } else { plat_me_start(job_run, j, sizeof(*j)); me_us = plat_me_last_us(); }
    race_job_done(&j->out);
    if (sim > 0) {
        /* the Media Engine's time for this job on the PSP, from its work (host: done already) */
        float me = me_cost_us(&j->stats);
        /* the PSP's CPU queues the job once the copy is done; the Mac ran the job itself in that
         * time (about 80 us, inside the modeled copy), which the PSP's CPU does not */
        uint64_t queued = t0 + (uint64_t)(CPU_US_BASE + CPU_US_KB * j->snap.used / 1024.0f);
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
    return 1;
}

/* Every task's writes in now (the RAM hash, for comparing machines, then covers all of them). */
void audio_sync(void) { if (aud_mode > M_OFF) apply_upto(next_seq - 1); }

void audio_report(void) {
    if (!win.tasks) return;
    uint64_t n = win.tasks;
    LOGI(LOG_PERF, "audio: %llu tasks on the %s, %u us each (max %u)%s; main CPU %u us each, waited for it %llu times (%u.%u ms); copied %u B in, %u.%u KB out each; HLE left %llu to the microcode",
         (unsigned long long)n, plat_me_name(), (unsigned)(win.me_us / n), (unsigned)win.me_max, sim > 0 ? " (simulated)" : "",
         (unsigned)(win.cpu_us / n), (unsigned long long)win.waits, (unsigned)(win.wait_us / 1000), (unsigned)(win.wait_us / 100 % 10),
         (unsigned)(win.snap_b / n), (unsigned)(win.write_b / n / 1024), (unsigned)(win.write_b / n % 1024 * 10 / 1024), (unsigned long long)win.fallbacks);
    LOGI(LOG_PERF, "audio work per task: %u commands, %u ADPCM frames, %u resample (%u%% from a plain copy), %u envelope (%u%% of the buffer passes at gain 0), %u mixer groups of 8, %u KB DMA",
         (unsigned)(win.cmds / n), (unsigned)(win.adpcm / n), (unsigned)(win.resample / n),
         (unsigned)(win.resample ? win.resample_fast * 100 / win.resample : 0), (unsigned)(win.envmix / n),
         (unsigned)(win.envmix ? win.envmix_zero * 100 / (4 * win.envmix) : 0), (unsigned)(win.mixer / n), (unsigned)(win.dma / n / 1024));
    if (chk_tasks)
        LOGI(LOG_PERF, "audio check: %llu tasks, %llu differ, %llu not handled by the HLE; microcode %u us/task, HLE %u us/task",
             (unsigned long long)chk_tasks, (unsigned long long)chk_bad, (unsigned long long)chk_fallback,
             (unsigned)(chk_asp_us / chk_tasks), (unsigned)(chk_hle_us / chk_tasks));
#ifdef MT_HOST
    if (race_on > 0)
        LOGI(LOG_PERF, "audio race: changed/same/skipped after 1 task %llu/%llu/%llu, 2 tasks %llu/%llu/%llu, 3 tasks %llu/%llu/%llu",
             race_diff[1], race_same[1], race_skip[1], race_diff[2], race_same[2], race_skip[2], race_diff[3], race_same[3], race_skip[3]);
    memset(race_diff, 0, sizeof(race_diff)); memset(race_same, 0, sizeof(race_same)); memset(race_skip, 0, sizeof(race_skip));
#endif
    aout_report();
    plat_audio_report();
    memset(&win, 0, sizeof(win));
    chk_tasks = chk_bad = chk_fallback = chk_asp_us = chk_hle_us = 0;
}

/* ---- the AI: buffers given by osAiSetNextBuffer, played once the tasks before are in ---- */

static struct { uint32_t phys, len, after; } aiq[8];
static uint32_t aiq_n;

void audio_set_freq(uint32_t hz) { if (hz) plat_audio_rate(hz); }

void audio_ai_buffer(uint32_t vaddr, uint32_t len) {
    if (mode() == M_OFF) return;
    if (aiq_n == 8) { LOG_N(5, LV_WARN, LOG_AI, "AI buffer dropped (8 waiting for their audio tasks)"); return; }
    aiq[aiq_n].phys = phys(vaddr); aiq[aiq_n].len = len & ~3u; aiq[aiq_n].after = next_seq - 1; aiq_n++;
    if (applied_seq >= next_seq - 1) ai_flush();
}

static void ai_flush(void) {
    uint32_t k = 0;
    while (k < aiq_n && aiq[k].after <= applied_seq) {
        uint32_t p = aiq[k].phys, len = aiq[k].len;
        if (p + len <= RDRAM_SIZE) plat_audio_push((const uint32_t*)(const void*)(g_rdram + p), len / 4);
        k++;
    }
    if (k) { memmove(aiq, aiq + k, (aiq_n - k) * sizeof(aiq[0])); aiq_n -= k; }
}
