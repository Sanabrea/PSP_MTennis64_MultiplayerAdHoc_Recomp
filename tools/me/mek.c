/* mt_me.prx: a kernel-mode helper that starts the PSP's Media Engine (the second Allegrex core) for
 * the EBOOT, which runs the game's audio tasks there (src/audio.c, src/plat_psp.c). A user module
 * cannot drive the ME's reset lines; this one does, at module start and again after a resume.
 * The recipe (stub, cache handling, sysreg sequence, finding the EBOOT's line by a magic signature
 * since ARK-4 passes no module arguments) follows psp_mk64_portable's mk64k.prx (MIT); the queue
 * of jobs is this port's.
 *
 * On the ME: no OS. The loop and the functions it calls must never touch the kernel. The ME's data
 * cache is written back and invalidated around every job: it sees what the CPU wrote back, and its
 * results reach RAM. Packed inside EBOOT.PBP (DATA.PSAR entry MEK1, tools/make_psar.py) and written
 * next to it on first start: the firmware loads a kernel module only from a file of its own. */
#include <pspkernel.h>
#include <pspsysreg.h>
#include <pspexception.h>
#include "../../src/me_share.h"

PSP_MODULE_INFO("mt_me", 0x1000, 1, 0);

extern unsigned char me_stub[], me_stub_end[], me_park[], me_park_end[];

static void me_dcache_wbinv_all(void) {
    for (int i = 0; i < 8192; i += 64) {
        __builtin_allegrex_cache(0x14, i);
        __builtin_allegrex_cache(0x14, i);
    }
}

/* Runs on the ME until the EBOOT clears init. */
static void me_loop(volatile struct MeCtl* m) __attribute__((noinline, noreturn));
static void me_loop(volatile struct MeCtl* m) {
    unsigned int fcsr;
    __asm__ volatile ("cfc1 %0, $31" : "=r"(fcsr));          /* no FPU exception traps */
    fcsr &= ~0x00000F80u;
    __asm__ volatile ("ctc1 %0, $31" : : "r"(fcsr));
    while (m->init) {
        unsigned int d = m->done;
        if (m->req == d) {
            for (int i = 0; i < 64; i++) __asm__ volatile ("nop");
            continue;
        }
        unsigned int s = (d + 1) & 7;
        me_dcache_wbinv_all();
        ((void (*)(void*))m->func)((void*)m->arg[s]);
        me_dcache_wbinv_all();
        __asm__ volatile ("sync");
        m->done = d + 1;
    }
    m->parked = 1;                                            /* the EBOOT may exit now */
    __asm__ volatile ("sync");
    ((void (*)(void))0xbfc00700u)();                          /* park in the ME's own memory */
    for (;;) { }
}

static void cpu_dcache_wbinv_all(void) {
    for (int i = 0; i < 16384; i += 64) {
        __builtin_allegrex_cache(0x14, i);
        __builtin_allegrex_cache(0x14, i);
    }
}

static volatile struct MeCtl* sMe;

/* Crash reports (me_share.h, exc.S): the EBOOT's crash block and the default exception handler
 * that was there before ours (a kernel-mode exception, or a second one, goes to it). */
extern void mt_exc_handler(void);
volatile struct MtCrash* mt_crash_blk_k;
void* mt_prev_handler;
static void crash_handler_on(volatile struct MtCrash* c) {
    if ((unsigned int)c & 3u) return;
    mt_prev_handler = sceKernelGetActiveDefaultExceptionHandler();
    mt_crash_blk_k = c;
    cpu_dcache_wbinv_all();
    __asm__ volatile ("sync");
    int r = sceKernelRegisterDefaultExceptionHandler((void*)((unsigned int)mt_exc_handler | 0x80000000u));
    if (r < 0) mt_crash_blk_k = 0;
    c->registered = r;
}

static void me_boot(volatile struct MeCtl* m) {
    volatile unsigned int* dst = (volatile unsigned int*)0xbfc00040u;
    const unsigned int* src = (const unsigned int*)me_stub;
    int n = (int)((me_stub_end - me_stub + 3) / 4);
    for (int i = 0; i < n; i++) dst[i] = src[i];
    dst = (volatile unsigned int*)0xbfc00700u;
    src = (const unsigned int*)me_park;
    n = (int)((me_park_end - me_park + 3) / 4);
    for (int i = 0; i < n; i++) dst[i] = src[i];
    m->done = m->req;                       /* jobs queued before a reset are lost: the EBOOT redoes them */
    m->parked = 0;
    *(volatile unsigned int*)0xbfc00600u = (unsigned int)me_loop;
    *(volatile unsigned int*)0xbfc00604u = (unsigned int)m;
    cpu_dcache_wbinv_all();
    __asm__ volatile ("sync");
    sceSysregMeResetEnable();
    sceSysregMeBusClockEnable();
    sceSysregMeResetDisable();
    sceSysregVmeResetDisable();
    m->boot_status = ME_PRX_VERSION;
}

/* A resume resets the ME (RAM is kept). The EBOOT asks from user mode; this kernel thread obeys. */
static int me_watch(SceSize args, void* argp) {
    (void)args; (void)argp;
    for (;;) {
        sceKernelDelayThread(100 * 1000);
        if (sMe && sMe->reboot_req != sMe->reboot_done) {
            unsigned int r = sMe->reboot_req;
            if (sMe->init) me_boot(sMe);
            sMe->reboot_done = r;
        }
    }
    return 0;
}

int module_start(SceSize args, void* argp) {
    const unsigned int* p = (const unsigned int*)0x08804000u;
    const unsigned int* end = (const unsigned int*)0x09F00000u;
    (void)args; (void)argp;
    for (; p < end; p += 4) {
        if (p[0] == ME_MAGIC0 && p[1] == ME_MAGIC1 && p[2] == ME_MAGIC2 && p[3] == ME_MAGIC3
            && p[4] && p[5] == ~p[4] && (p[4] & 0xF0000000u) == 0x40000000u) {
            sMe = (volatile struct MeCtl*)p[4];
            if (p[6] && p[7] == ~p[6] && (p[6] & 0xF0000000u) == 0x00000000u) crash_handler_on((volatile struct MtCrash*)p[6]);
            break;
        }
    }
    if (sMe) {
        me_boot(sMe);
        int th = sceKernelCreateThread("mt_me_watch", me_watch, 0x30, 0x1000, 0, NULL);
        if (th >= 0) sceKernelStartThread(th, 0, NULL);
    }
    return 0;
}

int module_stop(SceSize args, void* argp) { (void)args; (void)argp; return 0; }
