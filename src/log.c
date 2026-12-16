/* log.txt writer. See log.h for the line format and docs/LOG.md for what each category reports. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"

#ifdef MT_NOLOG
#define RING_SIZE 16                     /* no log.txt: the 320 KB of buffers are left free */
#define IO_CHUNK  16
#else
#define RING_SIZE (256 * 1024)
#define IO_CHUNK  (64 * 1024)
#endif

static char ring[RING_SIZE];
static volatile uint32_t head, tail;     /* producer advances head, writer advances tail */
static char path[256];
static uint64_t t0;
static int ready;
static uint32_t n_errors, n_warnings, n_dropped, n_open_fail, n_file_writes;
static char last_error[160];
static const char* const cat_names[LOG_NUM_CATS] = {
    "BOOT", "ROM", "MEM", "OS", "THR", "MQ", "EVT", "PI", "LOAD", "TLB",
    "VI", "SP", "AI", "SI", "EEP", "PERF", "NET", "INPT", "SAVE", "TRC", "GFX", "ERR",
};

/* Sites whose repeats were suppressed (LOG_N), listed by log_close. */
#define MAX_SUPP 64
static struct { const char* where; const uint32_t* count; uint32_t limit; } supp[MAX_SUPP];

/* Called once per site, when it starts suppressing; log_close reads its counter. */
void log_suppressed(const char* where, const uint32_t* count, uint32_t limit) {
    for (int i = 0; i < MAX_SUPP; i++) {
        if (supp[i].where == NULL) { supp[i].where = where; supp[i].count = count; supp[i].limit = limit; return; }
    }
}

void log_init(const char* dir) {
#ifdef MT_NOLOG
    (void)dir;                     /* the released build: no log.txt (make release, LOG=0) */
    t0 = plat_time_us();
    return;
#endif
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
#ifdef MT_NOLOG
    /* The released build writes no log: nothing is formatted, but an error's text is still kept for
     * the error screen (plat_wait_exit). */
    if (level == LV_WARN) n_warnings++;
    if (level != LV_ERROR) return;
#endif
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
    if (level == LV_ERROR) {
        n_errors++;
        int k = 0, sp = 0;                 /* keep the message part (after the 5 header fields) for the screen */
        for (int q = 0; q < n && sp < 5; q++) { if (line[q] != ' ' && (q == 0 || line[q - 1] == ' ')) sp++; k = q; }
        snprintf(last_error, sizeof(last_error), "%.*s", n - 1 - k > 0 ? n - 1 - k : 0, line + k);
    }
#ifdef MT_NOLOG
    return;
#endif
    if (level == LV_WARN) n_warnings++;
    if (!ready) { fwrite(line, 1, n, stderr); return; }
#ifdef MT_HOST
    if (level != LV_INFO || cat == LOG_PERF || cat == LOG_BOOT) fwrite(line, 1, n, stderr);
#endif
    ring_put(line, n);
    /* Errors go out at once; everything else in batches, at most once a second (the writer thread's
     * timer), so log.txt is opened and closed rarely: each close rewrites FAT and directory entries
     * on the Memory Stick. */
    if (level == LV_ERROR || head - tail > RING_SIZE / 4) plat_writer_kick();
}

/* Writer side: copy what is there, free the ring, then do the slow file I/O. */
/* One drainer at a time (the writer thread, or a fatal error / exit on another thread): two open
 * "a" handles would each write at the old end of file and overwrite each other. The ring is freed
 * only after the lines reached the file, so a failed open loses nothing. */
void log_drain_locked(void) {
    static char io[IO_CHUNK];
    if (!ready) return;
    while (head != tail) {
        uint32_t n = head - tail;
        if (n > IO_CHUNK) n = IO_CHUNK;
        for (uint32_t i = 0; i < n; i++) io[i] = ring[(tail + i) % RING_SIZE];
        /* Open, append, close: the file stays valid on the Memory Stick if the game crashes later. */
        FILE* f = fopen(path, "a");
        if (!f) { n_open_fail++; break; }
        fwrite(io, 1, n, f);
        if (n_dropped) { fprintf(f, "(log: %u lines dropped, the writer fell behind)\n", (unsigned)n_dropped); n_dropped = 0; }
        if (n_open_fail) { fprintf(f, "(log: the file could not be opened %u times, lines were kept)\n", (unsigned)n_open_fail); n_open_fail = 0; }
        fclose(f);
        n_file_writes++;
        tail += n;
    }
}

void log_drain(void) {
    if (!ready || head == tail) return;
    plat_io_lock();
    log_drain_locked();
    plat_io_unlock();
}

int log_pending(void) { return ready && head != tail; }

const char* log_last_error(void) { return last_error; }

uint32_t log_errors(void) { return n_errors; }
uint32_t log_warnings(void) { return n_warnings; }

void log_close(const char* why) {
    LOGI(LOG_BOOT, "---- end: %s", why);
    for (int i = 0; i < MAX_SUPP && supp[i].where; i++)
        LOGI(LOG_BOOT, "suppressed repeats: %u from %s", (unsigned)(*supp[i].count - supp[i].limit - 1), supp[i].where);
    LOGI(LOG_BOOT, "totals: %u errors, %u warnings, log.txt written %u times", (unsigned)n_errors, (unsigned)n_warnings,
         (unsigned)n_file_writes + 1);
    plat_writer_sync();
}
