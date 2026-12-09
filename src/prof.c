/* Profiling build (make psp-prof / host-prof): where the game's CPU time goes, per game function.
 *
 * The generated code is compiled with -finstrument-functions, so every game function calls
 * __cyg_profile_func_enter/exit; those keep a shadow call stack per game thread (a few
 * instructions, no table lookups). A sampler thread above the game wakes every millisecond and
 * credits the function on top of the running game thread's stack (self time) and every function
 * below it (inclusive time). Time in runtime code (libultra replacements, TLB, ROM reads) and in
 * libgcc (soft double-precision float, 64-bit division) counts for the game function that called
 * it. Pacing sleep is not sampled.
 *
 * A second table covers only VI WIN_LO..WIN_HI, the first match of the title demo (the slowest
 * windows; the same game work in every run where nobody touches the controls), so two builds can be
 * compared function by function. It also counts calls, to get the time per call.
 *
 * prof.txt (next to log.txt) is written at exit; tools/prof_report.py turns addresses into names. */
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "gfx.h"

#if MT_PROF

#define NOI __attribute__((no_instrument_function))
#define MAX_TID   32
#define MAX_DEPTH 256
#define TABLE     8192                    /* power of two, > number of functions */
#define WIN_LO    1500                    /* VI range of the second table */
#define WIN_HI    2100

volatile int g_prof_tid = -1;            /* game thread running now (sched.c) */
volatile int g_prof_sleeping;            /* pacing sleep (sched.c) */

static struct { uint32_t fn[MAX_DEPTH]; volatile int depth; } stk[MAX_TID];
typedef struct { uintptr_t addr; uint32_t self, incl, calls; } Entry;
static Entry tab[TABLE], wtab[TABLE];     /* whole run; VI WIN_LO..WIN_HI */
static Entry ctab[TABLE];                 /* calls in the window: game threads only (one runs at a time) */
static uint32_t n_samples, n_sleep, n_outside, n_thread[MAX_TID];
static uint32_t w_samples, w_sleep, w_outside, w_thread[MAX_TID];
static volatile int stop;

NOI void __cyg_profile_func_enter(void* fn, void* site) {
    (void)site;
    int t = g_prof_tid;
    if ((unsigned)t >= MAX_TID) return;
    int d = stk[t].depth;
    if (d < MAX_DEPTH) stk[t].fn[d] = (uint32_t)(uintptr_t)fn;
    stk[t].depth = d + 1;
    if (g_vi_count - WIN_LO < WIN_HI - WIN_LO) {
        uint32_t a = (uint32_t)(uintptr_t)fn, h = ((a >> 2) * 2654435761u) & (TABLE - 1);
        for (int i = 0; i < 64; i++, h = (h + 1) & (TABLE - 1)) {
            if (ctab[h].addr == (uintptr_t)fn) { ctab[h].calls++; break; }
            if (!ctab[h].addr) { ctab[h].addr = (uintptr_t)fn; ctab[h].calls = 1; break; }
        }
    }
}

NOI void __cyg_profile_func_exit(void* fn, void* site) {
    (void)fn; (void)site;
    int t = g_prof_tid;
    if ((unsigned)t >= MAX_TID) return;
    if (stk[t].depth > 0) stk[t].depth--;
}

/* Function addresses are 32-bit on the PSP; the host keeps the low 32 bits plus a common high part. */
static uintptr_t high;
NOI static uint32_t* slot(Entry* tb, uint32_t a, int incl) {
    uint32_t h = (a >> 2) * 2654435761u;
    for (int i = 0; i < TABLE; i++) {
        uint32_t k = (h + i) & (TABLE - 1);
        if (tb[k].addr == (high | a)) return incl ? &tb[k].incl : &tb[k].self;
        if (!tb[k].addr) { tb[k].addr = high | a; return incl ? &tb[k].incl : &tb[k].self; }
    }
    return NULL;
}

NOI static void sampler(void* arg) {
    (void)arg;
    uint32_t seen[MAX_DEPTH];
    while (!stop) {
        plat_sleep_us(1000);
        int win = g_vi_count - WIN_LO < WIN_HI - WIN_LO;
        Entry* wt = win ? wtab : NULL;
        n_samples++; w_samples += win;
        if (g_prof_sleeping) { n_sleep++; w_sleep += win; continue; }
        if (g_gfx_phase < GPH_N) g_gfx_phase_samples[g_gfx_phase]++;
        int t = g_prof_tid;
        if ((unsigned)t >= MAX_TID || stk[t].depth <= 0) { n_outside++; w_outside += win; continue; }
        n_thread[t]++; w_thread[t] += win;
        int d = stk[t].depth;
        if (d > MAX_DEPTH) d = MAX_DEPTH;
        uint32_t* p = slot(tab, stk[t].fn[d - 1], 0);
        if (p) (*p)++;
        if (wt && (p = slot(wt, stk[t].fn[d - 1], 0))) (*p)++;
        int ns = 0;
        for (int i = 0; i < d; i++) {                /* inclusive: each function once per sample */
            uint32_t f = stk[t].fn[i];
            int dup = 0;
            for (int k = 0; k < ns; k++) if (seen[k] == f) { dup = 1; break; }
            if (dup) continue;
            seen[ns++] = f;
            uint32_t* q = slot(tab, f, 1);
            if (q) (*q)++;
            if (wt && (q = slot(wt, f, 1))) (*q)++;
        }
    }
}

void prof_start(void) {
    high = (uintptr_t)(void*)&prof_start & ~(uintptr_t)0xFFFFFFFFu;
    plat_sampler_start(sampler);
    LOGI(LOG_PERF, "profiling build: sampling the running game function every 1 ms, prof.txt at exit");
}

/* Caller holds plat_io_lock (exit path). */
void prof_write(void) {
    stop = 1;
    char path[300];
    snprintf(path, sizeof(path), "%s/prof.txt", plat_dir());
    FILE* f = fopen(path, "w");
    if (!f) return;
    static char buf[32 * 1024];               /* few, large Memory Stick writes */
    setvbuf(f, buf, _IOFBF, sizeof(buf));
    uint32_t used = n_samples - n_sleep - n_outside;
    fprintf(f, "# Mario Tennis PSP profile, build %s\n", MT_BUILD_ID);
    fprintf(f, "# samples %u (1 ms each): game %u, pacing sleep %u, outside game code %u\n",
            (unsigned)n_samples, (unsigned)used, (unsigned)n_sleep, (unsigned)n_outside);
    fprintf(f, "# threads:");
    for (int i = 0; i < MAX_TID; i++) if (n_thread[i]) fprintf(f, " T%d %u", i, (unsigned)n_thread[i]);
    fprintf(f, "\n# anchor prof_start %p\n# section all\n# addr self incl\n", (void*)&prof_start);
    for (int i = 0; i < TABLE; i++)
        if (tab[i].addr) fprintf(f, "%p %u %u\n", (void*)tab[i].addr, (unsigned)tab[i].self, (unsigned)tab[i].incl);
    /* window: merge the call counts into the sample table */
    for (int i = 0; i < TABLE; i++) {
        if (!ctab[i].addr) continue;
        uint32_t a = (uint32_t)ctab[i].addr, h = (a >> 2) * 2654435761u;
        for (int k = 0; k < TABLE; k++) {
            Entry* e = &wtab[(h + k) & (TABLE - 1)];
            if (e->addr == ctab[i].addr) { e->calls = ctab[i].calls; break; }
            if (!e->addr) { e->addr = ctab[i].addr; e->calls = ctab[i].calls; break; }
        }
    }
    fprintf(f, "# section window VI %u-%u: samples %u: game %u, pacing sleep %u, outside game code %u\n# window threads:",
            WIN_LO, WIN_HI, (unsigned)w_samples, (unsigned)(w_samples - w_sleep - w_outside), (unsigned)w_sleep, (unsigned)w_outside);
    for (int i = 0; i < MAX_TID; i++) if (w_thread[i]) fprintf(f, " T%d %u", i, (unsigned)w_thread[i]);
    fprintf(f, "\n# addr self incl calls\n");
    for (int i = 0; i < TABLE; i++)
        if (wtab[i].addr) fprintf(f, "%p %u %u %u\n", (void*)wtab[i].addr, (unsigned)wtab[i].self, (unsigned)wtab[i].incl, (unsigned)wtab[i].calls);
    fclose(f);
}

#else
void prof_start(void) {}
void prof_write(void) {}
#endif
