#include <stdlib.h>
/* Timing report: every 5 emulated seconds (300 VI retraces) a PERF block in log.txt and a summary
 * on screen. "CPU" is real time minus the time slept waiting for the next retrace, so it is what
 * the game (plus this runtime) costs; with graphics and audio discarded that is the game alone.
 * A game frame is one graphics task (the game runs at 30 fps: one task every 2 retraces). */
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "audio.h"
#include "gfx.h"
#include "net.h"
#include "snap.h"

Perf g_perf;

#define WINDOW_VIS 300
#define MAX_IDS 64

static Perf w0;                         /* counters at the window start */
static uint64_t w_real0, f_real0, f_sleep0, run_real0;
static uint32_t w_vi0, w_frames;
static uint64_t f_sum, f_min, f_max, f_hist[4];
static uint64_t t_cpu[MAX_IDS];
static uint64_t tot_frames, tot_cpu_sum, tot_max;

static uint64_t t_tot[MAX_IDS];        /* since boot */
#ifdef MT_HOST
static uint64_t t_tcpu[MAX_IDS], t_ttot[MAX_IDS];   /* the Mac: each thread's own instructions (sched.c) */
void perf_thread_tcpu(int id, uint64_t us) { if (id >= 0 && id < MAX_IDS) { t_tcpu[id] += us; t_ttot[id] += us; } }
uint64_t perf_tcpu_except(int a, int b) {
    uint64_t s = 0;
    for (int i = 0; i < MAX_IDS; i++) if (i != a && i != b) s += t_ttot[i];
    return s;
}
#endif
void perf_thread_cpu(int id, uint64_t us) { if (id >= 0 && id < MAX_IDS) { t_cpu[id] += us; t_tot[id] += us; } }
/* Every thread's CPU since boot but two (the renderer's and the audio tasks' threads): the game's
 * own work, which the Mac's simulation of the PSP scales to the PSP's speed (gfx.c). */
uint64_t perf_cpu_except(int a, int b) {
    uint64_t s = 0;
    for (int i = 0; i < MAX_IDS; i++) if (i != a && i != b) s += t_tot[i];
    return s;
}

static void window_reset(void) {
    w0 = g_perf;
    w_real0 = plat_time_us();
    w_vi0 = g_vi_count;
    w_frames = 0;
    f_sum = f_max = 0;
    f_min = ~0ull;
    memset(f_hist, 0, sizeof(f_hist));
    memset(t_cpu, 0, sizeof(t_cpu));
#ifdef MT_HOST
    memset(t_tcpu, 0, sizeof(t_tcpu));
#endif
}

void perf_start(void) {
    run_real0 = f_real0 = plat_time_us();
    f_sleep0 = 0;
    window_reset();
}

static uint64_t f_excl0;
static uint32_t xlat_seen;

void perf_gfx_task(void) {
    uint64_t now = plat_time_us();
    uint64_t cpu = (now - f_real0) - (g_perf.sleep_us - f_sleep0) - (g_perf.excl_us - f_excl0);
    f_real0 = now;
    f_sleep0 = g_perf.sleep_us;
    f_excl0 = g_perf.excl_us;
    if (g_perf.gfx_tasks <= 1) return;   /* the first one includes the whole boot */
    w_frames++;
    tot_frames++;
    f_sum += cpu; tot_cpu_sum += cpu;
    if (cpu < f_min) f_min = cpu;
    if (cpu > f_max) f_max = cpu;
    if (cpu > tot_max) tot_max = cpu;
    f_hist[cpu < 16667 ? 0 : cpu < 33333 ? 1 : cpu < 50000 ? 2 : 3]++;
}

#define D(f) (unsigned long long)(g_perf.f - w0.f)
#define MS(us) (unsigned)((us) / 1000), (unsigned)((us) / 100 % 10)

/* Same on the PSP and the Mac: a PSP log can be checked against a Mac run (first 4 MiB, osMemSize
 * skipped, 32-bit FNV-1a over words: about 10 ms on the PSP, not counted as game CPU time). */
/* FNV-1a over the first 4 MiB in four interleaved lanes (word i goes to lane i % 4), so the PSP's
 * multiplies overlap instead of waiting for each other: about 4x faster than one chain (the single
 * chain, build d4c5eec and older, printed other values). osMemSize (0x318) counts as 0. */
static uint32_t rdram_hash32(void) {
    audio_sync();
    const uint32_t* w = (const uint32_t*)g_rdram;
    uint32_t h0 = 2166136261u, h1 = h0 ^ 1, h2 = h0 ^ 2, h3 = h0 ^ 3;
    for (uint32_t i = 0; i < 0x400000u / 4; i += 4) {
        uint32_t a = w[i], b = w[i + 1], c = w[i + 2], d = w[i + 3];
        if (i == 0x318 / 4 - 2) c = 0;
        h0 = (h0 ^ a) * 16777619u; h1 = (h1 ^ b) * 16777619u;
        h2 = (h2 ^ c) * 16777619u; h3 = (h3 ^ d) * 16777619u;
    }
    return ((h0 * 16777619u ^ h1) * 16777619u ^ h2) * 16777619u ^ h3;
}
#ifdef MT_HOST
/* "3000" or "2700,3000,3300": is this VI one of them? (MT_DUMP_RAM_AT) */
static int vi_listed(const char* e) {
    for (;;) {
        if ((uint32_t)atoi(e) == g_vi_count) return 1;
        e = strchr(e, ',');
        if (!e) return 0;
        e++;
    }
}
#endif

static void report(void) {
    g_perf.xlat_slow += mt_xlat_count - xlat_seen;
    xlat_seen = mt_xlat_count;
    uint64_t real = plat_time_us() - w_real0, slept = g_perf.sleep_us - w0.sleep_us;
    uint64_t cpu = real > slept ? real - slept : 0;
    uint64_t avg = w_frames ? f_sum / w_frames : 0;
    LOGI(LOG_PERF, "window VI %u-%u: %u game frames (graphics tasks %llu, audio tasks %llu, swaps %llu), real %u.%u ms, CPU %u.%u ms (%u%%), slept %u.%u ms, late VIs %llu (%llu so late their time was let go: %llu ms)",
         (unsigned)w_vi0, (unsigned)g_vi_count, (unsigned)w_frames, D(gfx_tasks), D(audio_tasks), D(swaps), MS(real), MS(cpu),
         (unsigned)(real ? cpu * 100 / real : 0), MS(slept), D(late_vis), D(gave_up), D(gave_up_us) / 1000);
    if (w_frames) {
        LOGI(LOG_PERF, "CPU per game frame: avg %u.%u ms, min %u.%u, max %u.%u (budget 33.3 at 30 fps); frames <16.7 ms %llu, <33.3 %llu, <50 %llu, >=50 %llu",
             MS(avg), MS(f_min), MS(f_max), (unsigned long long)f_hist[0], (unsigned long long)f_hist[1], (unsigned long long)f_hist[2], (unsigned long long)f_hist[3]);
    }
    char line[400];
    int n = snprintf(line, sizeof(line), "CPU by game thread (ms per game frame):");
    for (int i = 0; i < MAX_IDS && n < (int)sizeof(line) - 24; i++) {
        if (!t_cpu[i]) continue;
        uint64_t per = w_frames ? t_cpu[i] / w_frames : t_cpu[i];
        n += snprintf(line + n, sizeof(line) - n, " T%d %u.%u", i, MS(per));
    }
    LOGI(LOG_PERF, "%s", line);
#ifdef MT_HOST
    n = snprintf(line, sizeof(line), "CPU by game thread (us per game frame):");
    for (int i = 0; i < MAX_IDS && n < (int)sizeof(line) - 24; i++) {
        if (!t_cpu[i]) continue;
        n += snprintf(line + n, sizeof(line) - n, " T%d %u", i, (unsigned)(w_frames ? t_cpu[i] / w_frames : t_cpu[i]));
    }
    LOGI(LOG_PERF, "%s", line);
    n = snprintf(line, sizeof(line), "instructions by game thread (thousands per game frame):");
    for (int i = 0; i < MAX_IDS && n < (int)sizeof(line) - 24; i++) {
        if (!t_tcpu[i]) continue;
        n += snprintf(line + n, sizeof(line) - n, " T%d %u", i, (unsigned)((w_frames ? t_tcpu[i] / w_frames : t_tcpu[i]) / 1000));
    }
    LOGI(LOG_PERF, "%s", line);
#endif
    LOGI(LOG_PERF, "switches %llu, spin yields %llu, TLB slow path %llu, DMA %llu (%llu KB, %llu ms), segment loads %llu (code %llu, %llu ms), dropped events %llu, AI %llu KB, EEPROM r/w %llu/%llu",
         D(switches), D(spins), D(xlat_slow), D(dma_count), D(dma_bytes) / 1024, D(dma_us) / 1000, D(loads), D(code_loads),
         D(load_us) / 1000, D(irq_dropped), D(ai_bytes) / 1024, D(eep_reads), D(eep_writes));
    static uint32_t past_seen;
    if (mt_past_ram != past_seen) {
        LOGW(LOG_PERF, "the game touched memory past its RAM %u times in this window, %u since the start (each sent to a spare page: tlb.c)",
             (unsigned)(mt_past_ram - past_seen), (unsigned)mt_past_ram);
        past_seen = mt_past_ram;
    }
    audio_report();
    gfx_report();
    if (D(rom_hits) + D(rom_misses))
        LOGI(LOG_PERF, "ROM cache: %llu hits, %llu Memory Stick reads (%llu KB, %llu ms)", D(rom_hits), D(rom_misses),
             D(rom_misses) * 16, D(rom_miss_us) / 1000);

    uint64_t th = plat_time_us();
#ifdef MT_NOLOG
    /* No log to write it to: hashed only for an ad hoc session's check (about 40 ms on the PSP). The
     * audio writes are applied as the hash does (audio_sync), so the game's RAM goes exactly as in
     * the builds the gates and the PSP tests ran. */
    uint32_t h32 = 0;
    if (net_in_session()) h32 = rdram_hash32(); else audio_sync();
#else
    uint32_t h32 = rdram_hash32();
#endif
    net_ram_hash(g_vi_count, h32);         /* ad hoc: every PSP of a session compares it */
#ifdef MT_HOST
    { const char* e = getenv("MT_DUMP_RAM_AT"); if (e && vi_listed(e)) { char p[600]; snprintf(p, sizeof p, "%s/ram-%u.bin", plat_dir(), (unsigned)g_vi_count); FILE* f = fopen(p, "wb"); if (f) { fwrite(g_rdram, 1, 0x400000, f); fclose(f); } } }
#endif
    LOGI(LOG_PERF, "RDRAM hash32 at VI %u: %08X (%u ms)", (unsigned)g_vi_count, (unsigned)h32, (unsigned)((plat_time_us() - th) / 1000));
#ifdef MT_HOST
    /* Determinism check (host only: 8 MiB costs too much on the PSP): two runs must print the same hashes. */
    uint64_t h = 1469598103934665603ull;
    const uint32_t* w = (const uint32_t*)g_rdram;
    for (uint32_t i = 0; i < 0x400000u / 4; i++) if (i != 0x318 / 4) h = (h ^ w[i]) * 1099511628211ull;   /* skip osMemSize */   /* first 4 MiB: comparable across sizes */
    LOGI(LOG_PERF, "RDRAM hash at VI %u: %016llX", (unsigned)g_vi_count, (unsigned long long)h);
    if (getenv("MT_DUMP_VI") && (uint32_t)atoi(getenv("MT_DUMP_VI")) == g_vi_count) {
        char fn[300];
        snprintf(fn, sizeof(fn), "%s/rdram-%u.bin", plat_dir(), (unsigned)g_vi_count);
        FILE* df = fopen(fn, "wb");
        if (df) { fwrite(g_rdram, 1, 0x400000, df); fclose(df); }
    }
    uint32_t top = 0;
    for (uint32_t i = RDRAM_SIZE / 4; i-- > 0;) if (w[i]) { top = i * 4 + 4; break; }
    LOGI(LOG_PERF, "RDRAM used up to 0x%06X", (unsigned)top);
#endif
    char s[80];
    snprintf(s, sizeof(s), "Emulated time %u s   game frames %llu", (unsigned)(g_vi_count / 60), (unsigned long long)g_perf.gfx_tasks);
    plat_status(4, s);
    snprintf(s, sizeof(s), "CPU per frame: avg %u.%u ms  max %u.%u ms", MS(avg), MS(f_max));
    plat_status(5, s);
    snprintf(s, sizeof(s), "Budget 33.3 ms (30 fps). Over budget: %llu of %u", (unsigned long long)(f_hist[2] + f_hist[3]), (unsigned)w_frames);
    plat_status(6, s);
    snprintf(s, sizeof(s), "Errors %u  warnings %u", (unsigned)log_errors(), (unsigned)log_warnings());
    plat_status(7, s);
    plat_writer_kick();
}

uint64_t perf_vi(void) {
    if (g_vi_count - w_vi0 < WINDOW_VIS) return 0;
    uint64_t t = plat_time_us();
    report();
    window_reset();
    uint64_t d = plat_time_us() - t;
    g_perf.excl_us += d;
    return d;
}

void perf_final(const char* why) {
    report();
    uint64_t avg = tot_frames ? tot_cpu_sum / tot_frames : 0;
    LOGI(LOG_PERF, "whole run (%s): %u emulated s in %u real s, %llu game frames, CPU per frame avg %u.%u ms, max %u.%u ms",
         why, (unsigned)(g_vi_count / 60), (unsigned)((plat_time_us() - run_real0) / 1000000), (unsigned long long)tot_frames, MS(avg), MS(tot_max));
    sched_dump_threads(LV_INFO);
}

void perf_session_start(void) { window_reset(); }
