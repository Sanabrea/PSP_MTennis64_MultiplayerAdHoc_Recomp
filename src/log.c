/* log.txt writer. See log.h for the line format and docs/LOG.md for what each category reports. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"

#define RING_SIZE (256 * 1024)
#define IO_CHUNK  (64 * 1024)

static char ring[RING_SIZE];
static volatile uint32_t head, tail;     /* producer advances head, writer advances tail */
static char path[256];
static uint64_t t0;
static int ready;
static uint32_t n_errors, n_warnings, n_dropped;
static const char* const cat_names[LOG_NUM_CATS] = {
    "BOOT", "ROM", "MEM", "OS", "THR", "MQ", "EVT", "PI", "LOAD", "TLB",
    "VI", "SP", "AI", "SI", "EEP", "PERF", "NET", "INPT", "SAVE", "TRC", "ERR",
};

/* Sites whose repeats were suppressed (LOG_N), listed by log_close. */
#define MAX_SUPP 64
static struct { const char* where; uint32_t n; } supp[MAX_SUPP];

void log_suppressed(const char* where, uint32_t n) {
    for (int i = 0; i < MAX_SUPP; i++) {
        if (supp[i].where == where || supp[i].where == NULL) { supp[i].where = where; supp[i].n = n; return; }
    }
}

void log_init(const char* dir) {
    char prev[256];
    snprintf(path, sizeof(path), "%s/log.txt", dir);
    snprintf(prev, sizeof(prev), "%s/log_prev.txt", dir);
    remove(prev);
    rename(path, prev);
    FILE* f = fopen(path, "w");
    if (f) fclose(f);
    t0 = plat_time_us();
    ready = 1;
}

static void ring_put(const char* s, uint32_t n) {
    uint32_t used = head - tail;
    if (used + n > RING_SIZE) { n_dropped++; return; }    /* the writer fell behind: count, never block */
    for (uint32_t i = 0; i < n; i++) ring[(head + i) % RING_SIZE] = s[i];
    head += n;
}

void log_write(int cat, int level, const char* fmt, ...) {
    char line[1024];
    uint64_t us = plat_time_us() - t0;
    int tid = sched_current_id();
    char tname[4];
    if (tid >= 0 && tid < 100) snprintf(tname, sizeof(tname), "T%d", tid); else snprintf(tname, sizeof(tname), "--");
    int n = snprintf(line, sizeof(line), "%5u.%03u f%06u %-3s %-4s %s", (unsigned)(us / 1000000), (unsigned)(us / 1000 % 1000),
                     (unsigned)g_vi_count, tname, cat_names[cat < LOG_NUM_CATS ? cat : LOG_ERR],
                     level == LV_ERROR ? "!E " : level == LV_WARN ? "!W " : "");
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m;
    if (n > (int)sizeof(line) - 3) n = sizeof(line) - 3;   /* truncated: drop vsnprintf's terminator */
    line[n++] = '\n';
    if (level == LV_ERROR) n_errors++;
    if (level == LV_WARN) n_warnings++;
    if (!ready) { fwrite(line, 1, n, stderr); return; }
#ifdef MT_HOST
    if (level != LV_INFO || cat == LOG_PERF || cat == LOG_BOOT) fwrite(line, 1, n, stderr);
#endif
    ring_put(line, n);
    /* Errors and the boot phase go out at once (a crash then loses nothing); the rest in batches. */
    if (level == LV_ERROR || g_vi_count < 120 || head - tail > RING_SIZE / 4) plat_writer_kick();
}

/* Writer side: copy what is there, free the ring, then do the slow file I/O. */
void log_drain(void) {
    static char io[IO_CHUNK];
    while (ready && head != tail) {
        uint32_t h = head, n = h - tail;
        if (n > IO_CHUNK) n = IO_CHUNK;
        for (uint32_t i = 0; i < n; i++) io[i] = ring[(tail + i) % RING_SIZE];
        tail += n;
        /* Open, append, close: the file stays valid on the Memory Stick if the game crashes later. */
        FILE* f = fopen(path, "a");
        if (!f) return;
        fwrite(io, 1, n, f);
        if (n_dropped) { fprintf(f, "(log: %u lines dropped, the writer fell behind)\n", (unsigned)n_dropped); n_dropped = 0; }
        fclose(f);
    }
}

uint32_t log_errors(void) { return n_errors; }
uint32_t log_warnings(void) { return n_warnings; }

void log_close(const char* why) {
    LOGI(LOG_BOOT, "---- end: %s", why);
    for (int i = 0; i < MAX_SUPP && supp[i].where; i++) LOGI(LOG_BOOT, "suppressed repeats: %u from %s", (unsigned)supp[i].n, supp[i].where);
    LOGI(LOG_BOOT, "totals: %u errors, %u warnings", (unsigned)n_errors, (unsigned)n_warnings);
    plat_writer_sync();
}
