/* PSP platform layer. */
#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psppower.h>
#include <psputils.h>
#include <pspsysmem.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"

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

/* ---- background writer ---- */
static SceUID writer_sema = -1;
static SceUID io_sema = -1;          /* created in main, before anything logs */
void plat_io_lock(void) { if (io_sema >= 0) sceKernelWaitSema(io_sema, 1, NULL); }
void plat_io_unlock(void) { if (io_sema >= 0) sceKernelSignalSema(io_sema, 1); }
void eeprom_flush(void);
static void writer(void* arg) {
    (void)arg;
    for (;;) {
        sceKernelWaitSema(writer_sema, 1, NULL);
        log_drain();
        eeprom_flush();
    }
}
void plat_writer_init(void) {
    writer_sema = sceKernelCreateSema("mt_writer", 0, 0, 1, NULL);
    start_thread("mt_writer", writer, NULL, 32, WRITER_PRIO);
}
void plat_writer_kick(void) { if (writer_sema >= 0) sceKernelSignalSema(writer_sema, 1); }
void plat_writer_sync(void) { log_drain(); eeprom_flush(); }

const char* plat_dir(void) { return dir; }
const char* plat_eboot_path(void) { return eboot[0] ? eboot : NULL; }
int plat_unpaced(void) { return 0; }

void plat_status(int line, const char* text) {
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

void plat_exit(int code) { (void)code; sceKernelExitGame(); for (;;) sceKernelSleepThread(); }

void plat_wait_exit(const char* msg) {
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
    perf_final("HOME -> exit");
    log_close("the player quit from the HOME menu");
    sceKernelExitGame();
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
