/* The game's whole state on one machine, to make another identical: the start of an ad hoc
 * session (docs/ADHOC.md). Two PSPs that played their own way up to the main menu differ in the
 * RAM (the RNG, counters, the save loaded, sound in progress) and in the runtime's own state:
 * game threads, timers, emulated hardware, the code sections loaded, the TLB. The host's goes to
 * the PSP that joins at one VI, where every game thread waits inside a call: then a thread's whole
 * state is its context and the RAM (the recompiled code keeps nothing in C locals across a call),
 * and both PSPs run the same code to the same call, which the check of each thread's stack depth
 * confirms. From that VI on both run the same game with the same inputs. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "snap.h"
#include "gfx.h"

void ser_bytes(Ser* s, void* v, uint32_t n) {
    if (s->bad) return;
    if (s->n + n > s->cap) { ser_fail(s, "state ends early (%u bytes, %u more needed)", (unsigned)s->cap, (unsigned)n); return; }
    if (s->load == 1) memcpy(v, s->p + s->n, n);
    else if (!s->load && s->p) memcpy(s->p + s->n, v, n);
    s->n += n;
}

void ser_tmp(Ser* s, void* v, uint32_t n) {
    if (s->bad) return;
    if (s->n + n > s->cap) { ser_fail(s, "state ends early (%u bytes, %u more needed)", (unsigned)s->cap, (unsigned)n); return; }
    if (s->load) memcpy(v, s->p + s->n, n);
    else if (s->p) memcpy(s->p + s->n, v, n);
    s->n += n;
}

void ser_fail(Ser* s, const char* fmt, ...) {
    if (s->bad) return;
    s->bad = 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->why, sizeof(s->why), fmt, ap);
    va_end(ap);
}

#define SNAP_MAGIC 0x4D54534Eu          /* "MTSN" */
#define SNAP_VERSION 1u

static void ser_all(Ser* s) {
    uint32_t h[3] = { SNAP_MAGIC, SNAP_VERSION, RDRAM_SIZE };
    ser_tmp(s, h, sizeof(h));
    if (s->load && !s->bad && (h[0] != SNAP_MAGIC || h[1] != SNAP_VERSION || h[2] != RDRAM_SIZE)) {
        ser_fail(s, "not a state of this build (magic %08X version %u RAM %u KB)", (unsigned)h[0], (unsigned)h[1], (unsigned)(h[2] / 1024));
        return;
    }
    sched_ser(s);
    os_ser(s);
    overlays_ser(s);
    tlb_ser(s);
}

uint32_t snap_save_runtime(uint8_t* buf, uint32_t cap) {
    tlb_rebuild();                      /* the page table as a load leaves it, on this machine too */
    Ser s = { 0 };
    s.p = buf; s.cap = cap;
    ser_all(&s);
    if (s.bad) { LOGE(LOG_THR, "saving the game state: %s", s.why); return 0; }
    return s.n;
}

int snap_check_runtime(const uint8_t* buf, uint32_t n, char* why, int why_n) {
    Ser s = { 0 };
    s.p = (uint8_t*)buf; s.cap = n; s.load = 2;          /* the checks only: nothing changes */
    ser_all(&s);
    if (!s.bad && s.n != n) ser_fail(&s, "%u bytes left over", (unsigned)(n - s.n));
    if (s.bad) { snprintf(why, (size_t)why_n, "%s", s.why); return -1; }
    return 0;
}

int snap_load_runtime(const uint8_t* buf, uint32_t n, char* why, int why_n) {
    Ser s = { 0 };
    s.p = (uint8_t*)buf; s.cap = n; s.load = 2;          /* every check first: nothing changes */
    ser_all(&s);
    if (!s.bad && s.n != n) ser_fail(&s, "%u bytes left over", (unsigned)(n - s.n));
    if (s.bad) { snprintf(why, (size_t)why_n, "%s", s.why); return -1; }
    memset(&s, 0, sizeof(s));
    s.p = (uint8_t*)buf; s.cap = n; s.load = 1;
    ser_all(&s);
    if (s.bad) { snprintf(why, (size_t)why_n, "%s (after the checks passed)", s.why); return -1; }
    return 0;
}

/* ---- the Mac's test of it: MT_SNAP_SAVE / MT_SNAP_LOAD = "vi:file" ----
 * One run saves its state at the first VI from vi on where every thread waits; another, which got
 * there its own way, loads it at its own VI. From then on both get the same input (the second
 * run's MT_PRESS carries the first's presses after that VI) and must keep the same RAM. */
#ifdef MT_HOST
static int snap_vi(const char* env, uint32_t* vi, char* path, int n) {
    const char* e = getenv(env);
    if (!e) return 0;
    unsigned v;
    const char* c = strchr(e, ':');
    if (!c || sscanf(e, "%u", &v) != 1) return 0;
    *vi = v;
    snprintf(path, (size_t)n, "%s", c + 1);
    return 1;
}

static void after_sync(const char* what) {
    perf_session_start();
    sched_repace();
    LOGI(LOG_BOOT, "%s at VI %u", what, (unsigned)g_vi_count);
}

void snap_file_test_vi(void) {
    static int init, save_on, load_on, done;
    static uint32_t save_vi, load_vi;
    static char save_path[512], load_path[512];
    if (!init) {
        init = 1;
        save_on = snap_vi("MT_SNAP_SAVE", &save_vi, save_path, sizeof(save_path));
        load_on = snap_vi("MT_SNAP_LOAD", &load_vi, load_path, sizeof(load_path));
    }
    if (done || (!save_on && !load_on)) return;
    if ((save_on && g_vi_count < save_vi) || (load_on && g_vi_count < load_vi)) return;
    if (!sched_sync_ready()) { LOG_N(20, LV_INFO, LOG_BOOT, "state at VI %u: a thread is busy-waiting, one VI later", (unsigned)g_vi_count); return; }
    done = 1;
    sched_sync_normalize();
    static uint8_t rt[64 * 1024];
    if (save_on) {
        audio_session_reset();
        uint32_t n = snap_save_runtime(rt, sizeof(rt));
        FILE* f = fopen(save_path, "wb");
        if (!f || !n) rt_fatal("cannot save the state to %s", save_path);
        fwrite(&n, 4, 1, f);
        fwrite(rt, 1, n, f);
        fwrite(g_rdram, 1, RDRAM_SIZE + RDRAM_EXTRA, f);
        fclose(f);
        after_sync("state saved");
        return;
    }
    FILE* f = fopen(load_path, "rb");
    uint32_t n = 0;
    if (!f || fread(&n, 4, 1, f) != 1 || n > sizeof(rt) || fread(rt, 1, n, f) != n) rt_fatal("cannot read the state in %s", load_path);
    static uint8_t* ram;
    if (!ram) ram = malloc(RDRAM_SIZE + RDRAM_EXTRA);
    if (fread(ram, 1, RDRAM_SIZE + RDRAM_EXTRA, f) != RDRAM_SIZE + RDRAM_EXTRA) rt_fatal("state file %s: RAM incomplete", load_path);
    fclose(f);
    audio_session_reset();
    char why[200];
    uint32_t vi0 = g_vi_count;
    if (snap_load_runtime(rt, n, why, sizeof(why)) < 0) rt_fatal("the state does not fit this run: %s", why);
    memcpy(g_rdram, ram, RDRAM_SIZE + RDRAM_EXTRA);
    gfx_note_dma(0, RDRAM_SIZE);        /* the renderer's copies of textures and images: from the RAM again */
    LOGI(LOG_BOOT, "state loaded at this run's VI %u", (unsigned)vi0);
    after_sync("now the other run's");
}
#endif
