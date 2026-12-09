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
 * prof.txt (next to log.txt) is written at exit; tools/prof_report.py turns addresses into names. */
#include <stdio.h>
#include <string.h>
#include "rt.h"

#if MT_PROF

#define NOI __attribute__((no_instrument_function))
#define MAX_TID   32
#define MAX_DEPTH 256
#define TABLE     8192                    /* power of two, > number of functions */

volatile int g_prof_tid = -1;            /* game thread running now (sched.c) */
volatile int g_prof_sleeping;            /* pacing sleep (sched.c) */

static struct { uint32_t fn[MAX_DEPTH]; volatile int depth; } stk[MAX_TID];
static struct { uintptr_t addr; uint32_t self, incl; } tab[TABLE];
static uint32_t n_samples, n_sleep, n_outside, n_thread[MAX_TID];
static volatile int stop;

NOI void __cyg_profile_func_enter(void* fn, void* site) {
    (void)site;
    int t = g_prof_tid;
    if ((unsigned)t >= MAX_TID) return;
    int d = stk[t].depth;
    if (d < MAX_DEPTH) stk[t].fn[d] = (uint32_t)(uintptr_t)fn;
    stk[t].depth = d + 1;
}

NOI void __cyg_profile_func_exit(void* fn, void* site) {
    (void)fn; (void)site;
    int t = g_prof_tid;
    if ((unsigned)t >= MAX_TID) return;
    if (stk[t].depth > 0) stk[t].depth--;
}

/* Function addresses are 32-bit on the PSP; the host keeps the low 32 bits plus a common high part. */
static uintptr_t high;
NOI static uint32_t* slot(uint32_t a, int incl) {
    uint32_t h = (a >> 2) * 2654435761u;
    for (int i = 0; i < TABLE; i++) {
        uint32_t k = (h + i) & (TABLE - 1);
        if (tab[k].addr == (high | a)) return incl ? &tab[k].incl : &tab[k].self;
        if (!tab[k].addr) { tab[k].addr = high | a; return incl ? &tab[k].incl : &tab[k].self; }
    }
    return NULL;
}

NOI static void sampler(void* arg) {
    (void)arg;
    uint32_t seen[MAX_DEPTH];
    while (!stop) {
        plat_sleep_us(1000);
        n_samples++;
        if (g_prof_sleeping) { n_sleep++; continue; }
        int t = g_prof_tid;
        if ((unsigned)t >= MAX_TID || stk[t].depth <= 0) { n_outside++; continue; }
        n_thread[t]++;
        int d = stk[t].depth;
        if (d > MAX_DEPTH) d = MAX_DEPTH;
        uint32_t* p = slot(stk[t].fn[d - 1], 0);
        if (p) (*p)++;
        int ns = 0;
        for (int i = 0; i < d; i++) {                /* inclusive: each function once per sample */
            uint32_t f = stk[t].fn[i];
            int dup = 0;
            for (int k = 0; k < ns; k++) if (seen[k] == f) { dup = 1; break; }
            if (dup) continue;
            seen[ns++] = f;
            uint32_t* q = slot(f, 1);
            if (q) (*q)++;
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
    fprintf(f, "\n# anchor prof_start %p\n# addr self incl\n", (void*)&prof_start);
    for (int i = 0; i < TABLE; i++)
        if (tab[i].addr) fprintf(f, "%p %u %u\n", (void*)tab[i].addr, (unsigned)tab[i].self, (unsigned)tab[i].incl);
    fclose(f);
}

#else
void prof_start(void) {}
void prof_write(void) {}
#endif
