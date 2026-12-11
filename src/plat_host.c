/* Desktop test build (macOS/Linux): same runtime and game code, no screen. Environment:
 *   MT_DIR       folder for log.txt and eeprom.bin (default: run-host)
 *   MT_ROM       ROM file (default: the first .z64/.n64/.v64 in MT_DIR)
 *   MT_SECONDS   stop after this many emulated seconds (default 30)
 *   MT_PACED     pace to 60 Hz like the PSP (default: as fast as possible)
 *   MT_PRESS     "vi:buttons,vi:buttons,..." scripted controller 1 input, e.g. "600:1000,610:0";
 *                "vi:buttons/x/y" sets the stick too (-80 .. 80; y up) */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "rt.h"

static const char* dir;

uint64_t plat_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000;
}
void plat_sleep_us(uint32_t us) { usleep(us); }

struct plat_baton { pthread_mutex_t m; pthread_cond_t c; int v; };
plat_baton* plat_baton_new(const char* name) {
    (void)name;
    plat_baton* b = calloc(1, sizeof(*b));
    pthread_mutex_init(&b->m, NULL);
    pthread_cond_init(&b->c, NULL);
    return b;
}
void plat_baton_wait(plat_baton* b) {
    pthread_mutex_lock(&b->m);
    while (!b->v) pthread_cond_wait(&b->c, &b->m);
    b->v = 0;
    pthread_mutex_unlock(&b->m);
}
void plat_baton_post(plat_baton* b) {
    pthread_mutex_lock(&b->m);
    b->v = 1;
    pthread_cond_signal(&b->c);
    pthread_mutex_unlock(&b->m);
}

typedef struct { void (*fn)(void*); void* arg; } Start;
static void* tramp(void* p) { Start s = *(Start*)p; free(p); s.fn(s.arg); return NULL; }
int plat_thread_start(const char* name, void (*fn)(void*), void* arg, int stack_kb) {
    (void)name;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, (size_t)stack_kb * 1024 * 4);   /* desktop frames are bigger */
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    Start* s = malloc(sizeof(*s));
    s->fn = fn; s->arg = arg;
    pthread_t t;
    return pthread_create(&t, &a, tramp, s) == 0 ? 0 : -1;
}

void eeprom_flush(void);
static pthread_mutex_t wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t iolock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
void plat_io_lock(void) { pthread_mutex_lock(&iolock); }
void plat_io_unlock(void) { pthread_mutex_unlock(&iolock); }
static __thread int in_writer;           /* eeprom_flush logs, which kicks the writer again */
void plat_writer_init(void) {}
void plat_mem_log(const char* when) { LOGI(LOG_MEM, "%s: (host build, no limit)", when); }
void* plat_alloc_big(uint32_t size, const char* name) {
    void* p = getenv("MT_STREAM") && !strcmp(name, "ROM") ? NULL : calloc(1, size);   /* MT_STREAM: test the fallback */
    if (p) LOGI(LOG_MEM, "%s: %u KB at %p", name, (unsigned)(size / 1024), p);
    return p;
}
void plat_writer_kick(void) {
    if (in_writer) return;
    in_writer = 1;
    pthread_mutex_lock(&wlock);
    eeprom_flush();
    log_drain();
    pthread_mutex_unlock(&wlock);
    in_writer = 0;
}
void plat_writer_sync(void) { plat_writer_kick(); }

const char* plat_dir(void) { return dir; }
const char* plat_eboot_path(void) { return getenv("MT_EBOOT"); }
/* MT_PACED=n: real time from VI n on (1: all of it), as fast as possible before (tests that skip
 * the menus quickly, then measure pacing). */
int plat_unpaced(void) {
    static long from = -2;
    if (from == -2) { const char* e = getenv("MT_PACED"); from = e ? atol(e) : -1; if (from == 0) from = 1; }
    return from < 0 || g_vi_count < (uint32_t)from;
}
void plat_status(int line, const char* text) { fprintf(stderr, "[screen %d] %s\n", line, text); }

uint32_t plat_pad(int8_t* sx, int8_t* sy) {
    *sx = *sy = 0;
    const char* p = getenv("MT_PRESS");
    uint32_t b = 0;
    while (p && *p) {             /* the last entry at or before now wins */
        unsigned vi, buttons;
        int x = 0, y = 0;
        if (sscanf(p, "%u:%x", &vi, &buttons) != 2) break;
        const char* e = strchr(p, ','), *sl = strchr(p, '/');
        if (sl && (!e || sl < e)) sscanf(sl, "/%d/%d", &x, &y);    /* "vi:buttons/x/y": the stick too */
        if (vi <= g_vi_count) { b = buttons; *sx = (int8_t)x; *sy = (int8_t)y; }
        p = strchr(p, ',');
        if (p) p++;
    }
    return b;
}

void plat_sysinfo(void) { LOGI(LOG_BOOT, "host test build, folder %s", dir); }
struct plat_file { FILE* f; };
plat_file* plat_file_open(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    plat_file* p = malloc(sizeof(*p));
    p->f = f;
    return p;
}
int plat_file_read_at(plat_file* f, uint32_t off, void* buf, uint32_t n) {
    if (fseek(f->f, off, SEEK_SET) != 0) return -1;
    return (int)fread(buf, 1, n, f->f);
}
void plat_file_close(plat_file* f) { fclose(f->f); free(f); }

void plat_exit(int code) { prof_write(); rom_close(); exit(code); }
void plat_watchdog_start(void) {}
void plat_sampler_start(void (*fn)(void*)) {
    pthread_t t;
    pthread_create(&t, NULL, (void* (*)(void*))(void*)fn, NULL);
}
void plat_wait_exit(const char* msg) { fprintf(stderr, "FATAL: %s\n", msg); exit(1); }

void rt_main(const char* dir);

int main(void) {
    dir = getenv("MT_DIR") ? getenv("MT_DIR") : "run-host";
    mkdir(dir, 0755);
    unsigned seconds = getenv("MT_SECONDS") ? (unsigned)atoi(getenv("MT_SECONDS")) : 30;
    g_stop_vi = seconds * 60;            /* sched.c ends the run from inside the game loop */
    rt_main(dir);
    for (;;) pause();
}
