/* PSP platform layer. */
#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psppower.h>
#include <psputils.h>
#include <pspsysmem.h>
#include <pspiofilemgr.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "gfx.h"
#include "gfx_be.h"

PSP_MODULE_INFO("MarioTennis", PSP_MODULE_USER, 0, 1);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU);
/* Small C heap: stdio and small tables. The big blocks (N64 RAM 8 MiB, ROM 16 MiB) come from
 * plat_alloc_big; the first PSP test showed a heap of "all memory but 8 MiB" leaving 764 KB free
 * and refusing 16 MiB. */
PSP_HEAP_SIZE_KB(1024);

#define GAME_PRIO   0x20
#define WRITER_PRIO 0x18   /* above the game: wakes at once, then blocks in Memory Stick I/O while the game runs */

static char dir[256] = "ms0:/PSP/GAME/MarioTennis";
static char eboot[300];

uint64_t plat_time_us(void) { return sceKernelGetSystemTimeWide(); }
void plat_sleep_us(uint32_t us) { sceKernelDelayThread(us); }

struct plat_baton { SceUID sema; };
plat_baton* plat_baton_new(const char* name) {
    static struct plat_baton pool[64];
    static int n;
    if (n == 64) rt_fatal("out of batons");
    pool[n].sema = sceKernelCreateSema(name, 0, 0, 1, NULL);
    if (pool[n].sema < 0) rt_fatal("sceKernelCreateSema failed: %08X", (unsigned)pool[n].sema);
    return &pool[n++];
}
void plat_baton_wait(plat_baton* b) { sceKernelWaitSema(b->sema, 1, NULL); }
void plat_baton_post(plat_baton* b) { sceKernelSignalSema(b->sema, 1); }

typedef struct { void (*fn)(void*); void* arg; } Start;
static int tramp(SceSize args, void* argp) { (void)args; Start* s = (Start*)argp; s->fn(s->arg); return 0; }

static int start_thread(const char* name, void (*fn)(void*), void* arg, int stack_kb, int prio) {
    SceUID th = sceKernelCreateThread(name, tramp, prio, stack_kb * 1024, PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, NULL);
    if (th < 0) { LOGE(LOG_THR, "sceKernelCreateThread(%s, %d KB) failed: %08X (free %u KB)", name, stack_kb, (unsigned)th, (unsigned)(sceKernelMaxFreeMemSize() / 1024)); return -1; }
    Start s = { fn, arg };
    sceKernelStartThread(th, sizeof(s), &s);   /* the kernel copies s onto the new thread's stack */
    return 0;
}
int plat_thread_start(const char* name, void (*fn)(void*), void* arg, int stack_kb) { return start_thread(name, fn, arg, stack_kb, GAME_PRIO); }
void plat_sampler_start(void (*fn)(void*)) { start_thread("mt_prof", fn, NULL, 16, 0x12); }

/* ---- background writer ---- */
static SceUID writer_sema = -1;
static SceUID io_sema = -1;          /* created in main, before anything logs */
static volatile int exit_holds_io;  /* the exit path holds io_sema from here on */
void plat_io_lock(void) { if (io_sema >= 0) sceKernelWaitSema(io_sema, 1, NULL); }
void plat_io_unlock(void) { if (io_sema >= 0) sceKernelSignalSema(io_sema, 1); }

/* Wakes on a kick (an error, a full log, a save) or once a second; writes at most 4 times a second. */
static void writer(void* arg) {
    (void)arg;
    for (;;) {
        SceUInt timeout = 1000000;
        sceKernelWaitSema(writer_sema, 1, &timeout);
        if (exit_holds_io) { sceKernelSleepThread(); continue; }
        log_drain();
        eeprom_flush();
        sceKernelDelayThread(250000);
    }
}

/* ---- watchdog ---- */
/* A thread above everything but the HOME callback looks four times a second. A GE that has not
 * finished for 1.5 s is reported and its queue cancelled (frozen GE = frozen HOME menu: the PSP had
 * to be switched off); a game that has not moved for 4 s is reported once (which thread, what the
 * renderer and the Memory Stick are doing), so log.txt says where a freeze happened. */
static volatile int halted;             /* the fatal error screen or the exit: nothing to watch */
static volatile uint64_t io_since;      /* a ROM read in progress started then (0: none) */
static volatile uint32_t io_off, io_len;
static void watchdog(void* arg) {
    (void)arg;
    uint32_t vi = g_vi_count;
    uint64_t last = plat_time_us(), vi_t = last;
    int told = 0;
    for (;;) {
        sceKernelDelayThread(250000);
        if (halted) { sceKernelSleepThread(); continue; }
        uint64_t t = plat_time_us();
        if (t - last > 2000000) vi_t = t;              /* the PSP was asleep: not the game's time */
        last = t;
        uint64_t gs = gb_sync_since;
        if (gs && t > gs && t - gs > 1500000) {
            static char ge[320], where[200];
            gfx_where(where, sizeof(where));
            gb_ge_unstick(ge, sizeof(ge));
            LOG_N(10, LV_ERROR, LOG_GFX, "the GE did not finish in %u ms: its queue cancelled so the game goes on (%s; renderer: %s)",
                 (unsigned)((t - gs) / 1000), ge, where);
        }
        if (g_vi_count != vi) { vi = g_vi_count; vi_t = t; told = 0; continue; }
        if (!told && t - vi_t > 4000000) {
            told = 1;
            static char where[200];
            gfx_where(where, sizeof(where));
            uint64_t is = io_since, ws = gb_sync_since;
            LOGE(LOG_THR, "the game has not moved for %u s (VI %u): game thread T%d; renderer: %s; %s%u ms; ROM read: %s%u ms (offset 0x%X, %u bytes)",
                 (unsigned)((t - vi_t) / 1000000), (unsigned)vi, sched_current_id(), where,
                 ws ? "waiting for the GE for " : "not waiting for the GE ", (unsigned)(ws && t > ws ? (t - ws) / 1000 : 0),
                 is ? "in progress for " : "none, ", (unsigned)(is && t > is ? (t - is) / 1000 : 0), (unsigned)io_off, (unsigned)io_len);
            plat_writer_kick();
        }
    }
}
void plat_watchdog_start(void) { start_thread("mt_watch", watchdog, NULL, 16, 0x11); }
int plat_flipper_start(void (*fn)(void*)) { return start_thread("mt_flip", fn, NULL, 8, 0x10); }

/* ---- ROM file: direct sceIo, exact sizes (stdio refilled 32 KB for every 4 KB random read) ---- */
struct plat_file { SceUID fd; };
plat_file* plat_file_open(const char* path) {
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) { LOGE(LOG_ROM, "sceIoOpen(%s) failed: %08X", path, (unsigned)fd); return NULL; }
    plat_file* f = (plat_file*)malloc(sizeof(*f));
    f->fd = fd;
    return f;
}
static int read_at(plat_file* f, uint32_t off, void* buf, uint32_t n) {
    int pos = sceIoLseek32(f->fd, (int)off, PSP_SEEK_SET);
    if (pos != (int)off) return pos < 0 ? pos : -1;
    uint32_t done = 0;
    while (done < n) {
        int r = sceIoRead(f->fd, (uint8_t*)buf + done, n - done);
        if (r <= 0) return done ? (int)done : r;
        done += (uint32_t)r;
    }
    return (int)done;
}
int plat_file_read_at(plat_file* f, uint32_t off, void* buf, uint32_t n) {
    io_off = off; io_len = n; io_since = plat_time_us() | 1;
    int r = read_at(f, off, buf, n);
    io_since = 0;
    return r;
}
void plat_file_close(plat_file* f) { sceIoClose(f->fd); free(f); }

/* Every way out goes through here. It first waits for the Memory Stick operation in progress
 * (a ROM read, a log or save write) and keeps the others out, then writes the save and the log
 * and closes the ROM: a thread killed in the middle of Memory Stick I/O can leave the driver
 * stuck until the PSP is restarted. */
static void safe_exit(const char* perf_why, const char* log_why) {
    static volatile int once;
    if (once++) { for (;;) sceKernelSleepThread(); }
    halted = 1;
    SceUInt timeout = 5000000;
    int locked = io_sema < 0 || sceKernelWaitSema(io_sema, 1, &timeout) >= 0;
    exit_holds_io = 1;
    if (perf_why) perf_final(perf_why);
    if (log_why) log_close(log_why);
    if (locked) {
        eeprom_flush_locked();
        prof_write();
        log_drain_locked();
        rom_close();
    }
    sceKernelExitGame();
    for (;;) sceKernelSleepThread();
}
void plat_writer_init(void) {
    writer_sema = sceKernelCreateSema("mt_writer", 0, 0, 1, NULL);
    start_thread("mt_writer", writer, NULL, 32, WRITER_PRIO);
}
void plat_writer_kick(void) { if (writer_sema >= 0) sceKernelSignalSema(writer_sema, 1); }
void plat_writer_sync(void) {
    if (exit_holds_io) return;          /* safe_exit writes everything itself */
    log_drain();
    eeprom_flush();
}

const char* plat_dir(void) { return dir; }
const char* plat_eboot_path(void) { return eboot[0] ? eboot : NULL; }
int plat_unpaced(void) { return 0; }

void plat_status(int line, const char* text) {
    if (gfx_active()) return;           /* the screen shows the game */
    char buf[69];
    snprintf(buf, sizeof(buf), "%-67s", text);
    pspDebugScreenSetXY(0, line * 2);
    pspDebugScreenPrintf("%s", buf);
}

uint32_t plat_pad(int8_t* sx, int8_t* sy) {
    SceCtrlData c;
    sceCtrlPeekBufferPositive(&c, 1);
    uint32_t b = 0, p = c.Buttons;
    if (p & PSP_CTRL_CROSS) b |= 0x8000;      /* A */
    if (p & PSP_CTRL_SQUARE) b |= 0x4000;     /* B */
    if (p & PSP_CTRL_LTRIGGER) b |= 0x2000;   /* Z */
    if (p & PSP_CTRL_START) b |= 0x1000;      /* START */
    if (p & PSP_CTRL_UP) b |= 0x0800;
    if (p & PSP_CTRL_DOWN) b |= 0x0400;
    if (p & PSP_CTRL_LEFT) b |= 0x0200;
    if (p & PSP_CTRL_RIGHT) b |= 0x0100;
    if (p & PSP_CTRL_RTRIGGER) b |= 0x0010;   /* R */
    if (p & PSP_CTRL_TRIANGLE) b |= 0x0008;   /* C-up */
    if (p & PSP_CTRL_CIRCLE) b |= 0x0001;     /* C-right */
    int x = (int)c.Lx - 128, y = 128 - (int)c.Ly;
    if (x > -24 && x < 24) x = 0;
    if (y > -24 && y < 24) y = 0;
    *sx = (int8_t)(x * 80 / 128);
    *sy = (int8_t)(y * 80 / 128);
    return b;
}

void plat_sysinfo(void) {
    LOGI(LOG_BOOT, "PSP firmware 0x%08X, CPU %d MHz, bus %d MHz, battery %d%%", (unsigned)sceKernelDevkitVersion(),
         scePowerGetCpuClockFrequencyInt(), scePowerGetBusClockFrequencyInt(), scePowerGetBatteryLifePercent());
    plat_mem_log("at start");
    LOGI(LOG_BOOT, "folder %s, EBOOT %s", dir, eboot);
}

void plat_mem_log(const char* when) {
    LOGI(LOG_MEM, "%s: free memory %u KB, largest block %u KB", when, (unsigned)(sceKernelTotalFreeMemSize() / 1024),
         (unsigned)(sceKernelMaxFreeMemSize() / 1024));
}

void* plat_alloc_big(uint32_t size, const char* name) {
    SceUID id = sceKernelAllocPartitionMemory(2, name, PSP_SMEM_Low, size + 64, NULL);
    if (id < 0) {
        LOGW(LOG_MEM, "%s: %u KB not available (error %08X, largest free block %u KB)", name, (unsigned)(size / 1024),
             (unsigned)id, (unsigned)(sceKernelMaxFreeMemSize() / 1024));
        return NULL;
    }
    uint8_t* p = (uint8_t*)(((uintptr_t)sceKernelGetBlockHeadAddr(id) + 63) & ~(uintptr_t)63);
    memset(p, 0, size);
    LOGI(LOG_MEM, "%s: %u KB at %p", name, (unsigned)(size / 1024), (void*)p);
    return p;
}

void plat_exit(int code) { (void)code; safe_exit(NULL, NULL); }

void plat_wait_exit(const char* msg) {
    if (gfx_active()) gb_text_mode();   /* stop the GE and give the screen back to the text */
    halted = 1;
    pspDebugScreenSetTextColor(0xFF6060FF);
    pspDebugScreenSetXY(0, 22);
    pspDebugScreenPrintf("Error: %.60s\n", msg);
    const char* why = log_last_error();
    if (why[0] && !strstr(why, msg)) pspDebugScreenPrintf("%.130s\n", why);
    pspDebugScreenSetTextColor(0xFFFFFFFF);
    pspDebugScreenPrintf("Details in log.txt. Press X to quit.");
    SceCtrlData c;
    do { sceKernelDelayThread(50000); sceCtrlPeekBufferPositive(&c, 1); } while (!(c.Buttons & PSP_CTRL_CROSS));
    plat_exit(1);
}

static int exit_cb(int a, int b, void* c) {
    (void)a; (void)b; (void)c;
    safe_exit("HOME -> exit", "the player quit from the HOME menu");
    return 0;
}
static int cb_thread(SceSize args, void* argp) {
    (void)args; (void)argp;
    sceKernelRegisterExitCallback(sceKernelCreateCallback("mt_exit", exit_cb, NULL));
    sceKernelSleepThreadCB();
    return 0;
}

void rt_main(const char* dir);

int main(int argc, char** argv) {
    if (argc > 0 && argv[0]) {
        snprintf(eboot, sizeof(eboot), "%s", argv[0]);
        snprintf(dir, sizeof(dir), "%s", argv[0]);
        char* slash = strrchr(dir, '/');
        if (slash) *slash = 0;
    }
    io_sema = sceKernelCreateSema("mt_io", 0, 1, 1, NULL);
    SceUID cb = sceKernelCreateThread("mt_cb", cb_thread, 0x11, 0x1000, PSP_THREAD_ATTR_USER, NULL);
    if (cb >= 0) sceKernelStartThread(cb, 0, NULL);
    scePowerSetClockFrequency(333, 333, 166);
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
    pspDebugScreenInit();
    rt_main(dir);
    sceKernelSleepThreadCB();
    return 0;
}
