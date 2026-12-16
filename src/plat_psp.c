/* PSP platform layer. */
#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psppower.h>
#include <psputils.h>
#include <pspsysmem.h>
#include <pspiofilemgr.h>
#include <pspaudio.h>
#include <psputility.h>
#include <psputility_netmodules.h>
#include <pspnet.h>
#include <pspnet_adhoc.h>
#include <pspnet_adhocctl.h>
#include <pspwlan.h>
#include <malloc.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "gfx.h"
#include "gfx_be.h"
#include "me_share.h"
#include "aout.h"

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

/* The PSP starts every thread with the FPU's overflow, divide-by-zero and invalid-operation traps
 * on (FCR31 0x00000E00, as PPSSPP's thread reset has it); the N64's games run with the invalid
 * one only, and Mario Tennis does divide floats by zero (the Mac logs where: make host-divchk). On
 * the PSP such a division stopped the console then and there with nothing logged, both PSPs of an
 * ad hoc game at once (the same game, the same division): the Ring Shot / doubles freezes since
 * the first builds. Off in every thread of the port, as on the Media Engine (mek.c): the results
 * are the N64's and the Mac's (inf), so the two PSPs and the Mac stay the same. */
static uint32_t fcr31_seen = 0xFFFFFFFFu;
static void fpu_no_traps(void) {
    uint32_t f;
    __asm__ volatile ("cfc1 %0, $31" : "=r"(f));
    if (fcr31_seen == 0xFFFFFFFFu) fcr31_seen = f;
    f &= ~0x0003FF80u;                       /* enables (bits 7-11) and causes (12-17); rounding, flush kept */
    __asm__ volatile ("ctc1 %0, $31" : : "r"(f));
}
typedef struct { void (*fn)(void*); void* arg; } Start;
static int tramp(SceSize args, void* argp) { (void)args; Start* s = (Start*)argp; fpu_no_traps(); s->fn(s->arg); return 0; }

/* The threads made here and their stacks (the watchdog logs how much of each was ever used, so
 * THREAD_STACK_KB in sched.c is kept to what the PSP needs). */
static struct { SceUID th; int kb; char name[12]; } stk[24];
static int n_stk;
/* The game threads' priority: GAME_PRIO, and GAME_PRIO_NET while the network modules are loaded.
 * The second PSP test's thread list: the WLAN driver's threads (SceWlanMac, SceWlanHal) run at
 * 0x27 and the ad hoc authentication's (SceNetAdhocAuth) at 0x30, kernel threads a game cannot
 * move. Below a game that keeps the CPU 99% busy in a match they ran only while it slept: round
 * trips of 300-500 ms, waits of 1-4 s in every 6-9 s, and a HOME exit that took until the PSP
 * almost switched itself off (the modules' stop waits for them). With the game under them they run
 * as soon as a packet comes or goes; nothing else of the system's is between 0x20 and 0x31 (the
 * battery's thread is at 0x40), and every other thread of this port is above the game anyway. */
#define GAME_PRIO_NET 0x31
static SceUID game_th[32];
static int n_game_th;
static volatile int game_prio = GAME_PRIO;
static SceUID last_th;
static int start_thread(const char* name, void (*fn)(void*), void* arg, int stack_kb, int prio) {
    SceUID th = sceKernelCreateThread(name, tramp, prio, stack_kb * 1024, PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, NULL);
    last_th = th;
    if (th < 0) { LOGE(LOG_THR, "sceKernelCreateThread(%s, %d KB) failed: %08X (free %u KB)", name, stack_kb, (unsigned)th, (unsigned)(sceKernelMaxFreeMemSize() / 1024)); return -1; }
    if (n_stk < (int)(sizeof(stk) / sizeof(stk[0]))) {
        stk[n_stk].th = th; stk[n_stk].kb = stack_kb;
        snprintf(stk[n_stk].name, sizeof(stk[n_stk].name), "%s", name);
        n_stk++;
    }
    Start s = { fn, arg };
    sceKernelStartThread(th, sizeof(s), &s);   /* the kernel copies s onto the new thread's stack */
    return 0;
}
int plat_thread_start(const char* name, void (*fn)(void*), void* arg, int stack_kb) {
    int p = game_prio;
    int r = start_thread(name, fn, arg, stack_kb, p);
    if (r == 0 && n_game_th < (int)(sizeof(game_th) / sizeof(game_th[0]))) {
        game_th[n_game_th++] = last_th;
        if (p != game_prio) sceKernelChangeThreadPriority(last_th, game_prio);   /* the net thread changed it meanwhile */
    }
    return r;
}
static int game_prio_set(int p, SceUID except) {
    int ok = 0;
    if (except < 0) game_prio = p;
    for (int i = 0; i < n_game_th; i++)
        if (game_th[i] != except && sceKernelChangeThreadPriority(game_th[i], p) >= 0) ok++;
    return ok;
}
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


/* ---- Media Engine (mt_me.prx starts it; the audio tasks run there: src/audio.c) ----
 * Jobs are queued on the shared line (me_share.h): the CPU writes the job, writes its whole data
 * cache back (the job's inputs reach RAM) and bumps req; the Media Engine runs jobs in order and
 * bumps done. A job writes only its own memory, in 64-byte lines the CPU does not touch until it is
 * done; then the CPU invalidates those lines and reads them. Without the Media Engine (an emulator,
 * no mt_me.prx, no answer, a job that never ends) jobs run on the main CPU as they are started. */
static struct MeCtl me_ctl_mem __attribute__((aligned(64)));
_Static_assert(sizeof(struct MeCtl) == 64, "the control line is one whole cache line");
static volatile struct MeCtl* me;                 /* the uncached alias: the only pointer used */
static struct { uint32_t magic[4]; volatile struct MeCtl* ctl; uint32_t check; volatile struct MtCrash* crash; uint32_t crash_check; } me_block __attribute__((aligned(16), used)) =
    { { ME_MAGIC0, ME_MAGIC1, ME_MAGIC2, ME_MAGIC3 }, NULL, 0, NULL, 0 };

/* ---- crash reports (me_share.h: mt_me.prx's exception handler sends a faulting thread here) ----
 * The thread comes back from the exception into mt_crash_entry with its registers in mt_crash_blk,
 * on mt_crash_stack (its own stack may be what broke), and writes them to log.txt, then the error
 * screen. Map an address to the code: subtract the logged run-time address of main, add main's
 * address in build/psp/mt.elf (psp-nm), then psp-addr2line -f -e build/psp/mt.elf. */
_Static_assert(__builtin_offsetof(struct MtCrash, r) == MT_CRASH_R && __builtin_offsetof(struct MtCrash, status) == MT_CRASH_STATUS,
               "the crash block's layout is exc.S's");
volatile struct MtCrash mt_crash_blk __attribute__((aligned(64), used));
static uint8_t mt_crash_stack[24 * 1024] __attribute__((aligned(16)));
int main(int argc, char** argv);
void mt_crash_report(volatile struct MtCrash* c) __attribute__((used, noinline, noreturn));
__asm__(
    "    .text\n"
    "    .globl mt_crash_entry\n"
    "    .ent mt_crash_entry\n"
    "mt_crash_entry:\n"
    "    .set push\n"
    "    .set noreorder\n"
    "    lui   $a0, %hi(mt_crash_blk)\n"
    "    addiu $a0, $a0, %lo(mt_crash_blk)\n"
    "    lw    $sp, 8($a0)\n"
    "    jal   mt_crash_report\n"
    "    addiu $sp, $sp, -64\n"
    "1:  b     1b\n"
    "    nop\n"
    "    .set pop\n"
    "    .end mt_crash_entry\n");
void mt_crash_entry(void);
static const char* crash_kind(unsigned code) {
    switch (code) {
        case 1: return "TLB modification"; case 2: return "TLB miss (load or fetch)"; case 3: return "TLB miss (store)";
        case 4: return "address error (load or fetch)"; case 5: return "address error (store)";
        case 6: return "bus error (fetch)"; case 7: return "bus error (data)"; case 9: return "break";
        case 10: return "reserved instruction"; case 11: return "coprocessor unusable"; case 12: return "overflow";
        case 13: return "trap"; case 15: return "floating point";
        default: return "other";
    }
}
void mt_crash_report(volatile struct MtCrash* c) {
    unsigned code = (c->cause >> 2) & 31;
    SceKernelThreadInfo ti;
    memset(&ti, 0, sizeof(ti));
    ti.size = sizeof(ti);
    const char* tname = sceKernelReferThreadStatus(sceKernelGetThreadId(), &ti) >= 0 ? ti.name : "?";
    static char where[200];
    gfx_where(where, sizeof(where));
    LOGE(LOG_ERR, "CRASH: CPU exception %u (%s) at 0x%08X, bad address 0x%08X, in thread %s (game thread T%d); ra 0x%08X sp 0x%08X; main() at 0x%08X; renderer: %s",
         code, crash_kind(code), (unsigned)c->epc, (unsigned)c->badvaddr, tname, sched_current_id(),
         (unsigned)c->r[31], (unsigned)c->r[29], (unsigned)(uintptr_t)&main, where);
    static const char* const rn[32] = { "zr", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra" };
    for (int h = 0; h < 2; h++) {
        char line[400];
        int n = 0;
        for (int i = h * 16; i < h * 16 + 16; i++) n += snprintf(line + n, sizeof(line) - n, " %s %08X", rn[i], (unsigned)c->r[i]);
        LOGE(LOG_ERR, "CRASH registers:%s", line);
    }
    LOGE(LOG_ERR, "CRASH status %08X cause %08X lo %08X hi %08X", (unsigned)c->status, (unsigned)c->cause, (unsigned)c->lo, (unsigned)c->hi);
    rt_fatal("CPU fault (%s) at 0x%08X", crash_kind(code), (unsigned)c->epc);
}
typedef struct __attribute__((aligned(64))) { void (*fn)(void*); void* arg; uint32_t seq, size; uint32_t pad[12]; } MeTicket;  /* CPU writes */
typedef struct __attribute__((aligned(64))) { uint32_t seq; uint32_t pad[15]; } MeStamp;                                         /* ME writes */
static MeTicket me_ticket[8];                     /* slot seq & 7, as the ME's (me_share.h) */
static MeStamp me_stamp[8];
static uint32_t me_seq;                           /* jobs started */
static uint32_t me_finished;                      /* the last job collected by me_finish */
static int me_ok;
static const char* me_why = "not started yet";
static uint32_t me_sample_us, me_lost, me_reboots_seen;
static void me_tramp(void* p) { MeTicket* t = (MeTicket*)p; t->fn(t->arg); me_stamp[t->seq & 7].seq = t->seq; }
static void me_ping(void* p) { *(volatile uint32_t*)p = 0x600DF00Du; }
static uint32_t me_ping_word[16] __attribute__((aligned(64)));

static void me_disable(const char* why) {
    if (me_ok) LOGE(LOG_SP, "Media Engine: %s (done %u of %u): audio tasks on the main CPU from now on",
                    why, (unsigned)me->done, (unsigned)me->req);
    me_ok = 0; me_why = why;
    sceKernelDcacheWritebackInvalidateAll();
}
static uint32_t me_finish(uint32_t seq);
static uint32_t me_queue(void (*fn)(void*), void* arg, uint32_t size) {
    uint32_t seq = ++me_seq;
    /* 8 slots: job seq - 8's is free once it is done (the ME read it) and collected (me_finish; audio.c
     * collects a task before it starts the one 5 later, so it never waits here) */
    while ((int32_t)(seq - me->done) > 7) sceKernelDelayThread(100);
    if ((int32_t)(seq - me_finished) > 8) me_finish(seq - 8);
    MeTicket* t = &me_ticket[seq & 7];
    t->fn = fn; t->arg = arg; t->seq = seq; t->size = size;
    sceKernelDcacheWritebackAll();
    __asm__ volatile ("sync");
    me->func = (uint32_t)me_tramp;
    me->arg[seq & 7] = (uint32_t)t;
    __asm__ volatile ("sync");
    me->req = seq;
    return seq;
}
/* us waited; 0 if done already. Then arg's lines are fresh in the CPU's cache. */
static volatile int me_parking;          /* the EBOOT is ending: me_park */
static uint32_t me_finish(uint32_t seq) {
    uint64_t t0 = 0;
    uint32_t waited = 0;
    /* Exiting: the ME has left (or is leaving) its jobs; a job still queued is dropped, nothing will be
     * heard any more (the PSP test of 82702ad waited 500 ms for one and logged six warnings). */
    if (me_parking) return 0;
    if (me_ok && (int32_t)(me->done - seq) < 0) {
        t0 = plat_time_us();
        int polls = 0;
        while ((int32_t)(me->done - seq) < 0) {
            if (plat_time_us() - t0 > 500000) { me_disable("a job did not end in 500 ms"); break; }
            if (++polls > 100) sceKernelDelayThread(20);
        }
        waited = (uint32_t)(plat_time_us() - t0);
    }
    MeTicket* t = &me_ticket[seq & 7];
    sceKernelDcacheInvalidateRange(&me_stamp[seq & 7], sizeof(MeStamp));
    sceKernelDcacheInvalidateRange(t->arg, (t->size + 63) & ~63u);
    if (me_stamp[seq & 7].seq != seq) {                /* lost (the ME was reset by a suspend) */
        me_lost++;
        LOG_N(5, LV_WARN, LOG_SP, "Media Engine: job %u lost (the PSP slept?): done on the main CPU", (unsigned)seq);
        t->fn(t->arg);
        sceKernelDcacheWritebackInvalidateAll();        /* nothing the CPU now holds may land on the ME's data later */
    }
    if ((int32_t)(seq - me_finished) > 0) me_finished = seq;
    return waited;
}
/* On the Media Engine a job counts its own time (CP0 Count, audio.c): the main CPU never waits to
 * measure it. */
void plat_me_start(void (*fn)(void*), void* arg, uint32_t size) {
    if (!me_ok) { uint64_t t0 = plat_time_us(); fn(arg); me_sample_us = (uint32_t)(plat_time_us() - t0); return; }
    me_queue(fn, arg, size);
    me_sample_us = 0;
}
/* Also after the Media Engine was given up: a job queued before then is finished here (by the
 * main CPU if the Media Engine did not finish it). */
int plat_me_leaving(void) { return me_parking; }
uint32_t plat_me_wait(void* arg, uint32_t size) {
    (void)size;
    for (uint32_t s = me_seq; (int32_t)(s - me_finished) > 0; s--)
        if (me_ticket[s & 7].arg == arg && me_ticket[s & 7].seq == s) return me_finish(s);
    return 0;
}
/* Done already? The jobs before it finish first (the ME runs them in order): each one done is
 * collected here as plat_me_wait would (its lines fresh; a lost one run now), up to this one. */
int plat_me_poll(void* arg, uint32_t size) {
    (void)size;
    for (uint32_t s = me_finished + 1; (int32_t)(s - me_seq) <= 0; s++) {
        if (me_ok && (int32_t)(me->done - s) < 0) return 0;
        me_finish(s);
        if (me_ticket[s & 7].arg == arg) return 1;
    }
    return 1;
}
uint32_t plat_me_last_us(void) { return me_sample_us; }
static uint32_t me_ticks_ms;                      /* CP0 Count ticks per ms on the ME (the bench) */
uint32_t plat_me_ticks_per_ms(void) { return me_ok ? me_ticks_ms : 0; }

/* ---- a measurement of the Media Engine at start, for the log: how fast its CP0 Count runs (against
 * the system clock), an instruction, a multiply, a load from main RAM (cached hit / miss, uncached) and
 * from its own memory. Runs once, ~25 ms. Every pointer it follows is masked into its own ring. ---- */
typedef struct __attribute__((aligned(64))) {
    uint32_t started, stop, pad0[14];               /* uncached handshake (both sides use the 0x40000000 alias) */
    uint32_t base_ram, base_sp, c_wait, c_alu, c_mul, c_madd, c_ram_hit, c_ram_miss, c_ram_unc, c_sp_hit, c_sp_miss, c_sp_unc, c_loop,
             c_ram_st, c_sp_st, c_st_loop;
} MeBench;
static inline uint32_t me_cp0_count(void) { uint32_t c; __asm__ volatile ("mfc0 %0, $9" : "=r"(c)); return c; }
/* n loads, each the next node's offset (multiple of 64) in a ring at base */
static uint32_t me_chase(uint32_t base, uint32_t mask, int n) {
    uint32_t p = base;
    for (int i = 0; i < n; i++) p = base + (*(volatile uint32_t*)p & mask);
    return p;
}
/* n stores into 2 KB at base (one word each, 4 a line), the loop as me_chase's */
static __attribute__((noinline)) void me_stores(uint32_t base, int n) {
    for (int i = 0; i < n; i++) *(volatile uint32_t*)(base + ((uint32_t)i * 4 & 0x7FC)) = (uint32_t)i;
}
static void me_ring(uint32_t base, uint32_t nodes, uint32_t step) {   /* written uncached (the K1/KU1 alias of base) */
    uint32_t ub = (base & 0x1FFFFFFFu) | ((base & 0x80000000u) ? 0xA0000000u : 0x40000000u);
    for (uint32_t i = 0; i < nodes; i++) *(volatile uint32_t*)(ub + 64 * i) = 64 * ((i + step) % nodes);
}
static void me_bench_job(void* arg) {
    MeBench* b = (MeBench*)arg;
    volatile MeBench* u = (volatile MeBench*)((uint32_t)b | 0x40000000u);
    uint32_t c0, c1;
    u->started = 1;
    c0 = me_cp0_count();
    while (!u->stop) { }
    c1 = me_cp0_count(); b->c_wait = c1 - c0;
    c0 = me_cp0_count();
    __asm__ volatile (".set push\n.set noreorder\nli $t0, 1000\n1:\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addiu $t0,$t0,-1\nbnez $t0,1b\nnop\n.set pop" ::: "t0", "t1", "t2");
    c1 = me_cp0_count(); b->c_alu = c1 - c0;              /* 19000 instructions */
    c0 = me_cp0_count();
    __asm__ volatile (".set push\n.set noreorder\nli $t0, 1000\nli $t2, 3\n1:\n"
                      "mult $t1,$t2\nmflo $t1\nmult $t1,$t2\nmflo $t1\nmult $t1,$t2\nmflo $t1\nmult $t1,$t2\nmflo $t1\n"
                      "addiu $t0,$t0,-1\nbnez $t0,1b\nnop\n.set pop" ::: "t0", "t1", "t2", "hi", "lo");
    c1 = me_cp0_count(); b->c_mul = c1 - c0;              /* 4000 dependent mult + mflo */
    c0 = me_cp0_count();
    __asm__ volatile (".set push\n.set noreorder\nli $t0, 1000\nli $t2, 3\n1:\n"
                      "madd $t1,$t2\nmadd $t1,$t2\nmadd $t1,$t2\nmadd $t1,$t2\nmadd $t1,$t2\nmadd $t1,$t2\nmadd $t1,$t2\nmadd $t1,$t2\n"
                      "addiu $t0,$t0,-1\nbnez $t0,1b\nnop\n.set pop" ::: "t0", "t1", "t2", "hi", "lo");
    c1 = me_cp0_count(); b->c_madd = c1 - c0;             /* 8000 madd in a row */
    const uint32_t ram = b->base_ram, sp = b->base_sp;   /* ram: 160 KB the CPU lent; sp: the ME's own memory */
    me_ring(ram, 32, 1);                                  /* 2 KB: stays in the cache */
    me_ring(ram + 0x1000, 2048, 37);                      /* 128 KB, in a scattered order: every load a miss */
    me_ring(ram + 0x21000, 32, 1);                        /* read through the uncached alias */
    me_ring(sp, 32, 1); me_ring(sp + 0x1000, 2048, 37); me_ring(sp + 0x21000, 32, 1);
    c0 = me_cp0_count(); me_chase(ram, 0x7C0, 0); c1 = me_cp0_count(); b->c_loop = c1 - c0;
    me_chase(ram, 0x7C0, 64);
    c0 = me_cp0_count(); me_chase(ram, 0x7C0, 2048); c1 = me_cp0_count(); b->c_ram_hit = c1 - c0;
    c0 = me_cp0_count(); me_chase(ram + 0x1000, 0x1FFC0, 2048); c1 = me_cp0_count(); b->c_ram_miss = c1 - c0;
    c0 = me_cp0_count(); me_chase((ram + 0x21000) | 0x40000000u, 0x7C0, 2048); c1 = me_cp0_count(); b->c_ram_unc = c1 - c0;
    me_chase(sp, 0x7C0, 64);
    c0 = me_cp0_count(); me_chase(sp, 0x7C0, 2048); c1 = me_cp0_count(); b->c_sp_hit = c1 - c0;
    c0 = me_cp0_count(); me_chase(sp + 0x1000, 0x1FFC0, 2048); c1 = me_cp0_count(); b->c_sp_miss = c1 - c0;
    c0 = me_cp0_count(); me_chase((sp + 0x21000) | 0x20000000u, 0x7C0, 2048); c1 = me_cp0_count(); b->c_sp_unc = c1 - c0;
    /* stores (the audio's kernels store a word per two samples): into lines already in the cache */
    c0 = me_cp0_count(); me_stores(ram, 0); c1 = me_cp0_count(); b->c_st_loop = c1 - c0;
    me_stores(ram, 512);
    c0 = me_cp0_count(); me_stores(ram, 4096); c1 = me_cp0_count(); b->c_ram_st = c1 - c0;
    me_stores(sp, 512);
    c0 = me_cp0_count(); me_stores(sp, 4096); c1 = me_cp0_count(); b->c_sp_st = c1 - c0;
}
static MeBench me_bench_mem;
static void me_bench(void) {
    uint8_t* raw = malloc(0x22000 + 64);
    if (!raw) { LOGW(LOG_BOOT, "Media Engine bench: no memory"); return; }
    uint32_t ram = ((uint32_t)raw + 63) & ~63u;
    MeBench* b = &me_bench_mem;
    memset(b, 0, sizeof(*b));
    b->base_ram = ram; b->base_sp = 0x80110000u;          /* past DMEM (audio_rsp.cpp: 0x80100000), far below the stack */
    sceKernelDcacheWritebackInvalidateRange(raw, 0x22000 + 64);   /* none of it in the CPU's cache while the ME writes it */
    sceKernelDcacheWritebackInvalidateRange(b, sizeof(*b));
    volatile MeBench* u = (volatile MeBench*)((uint32_t)b | 0x40000000u);
    uint32_t seq = me_queue(me_bench_job, b, sizeof(*b));
    uint64_t t0 = plat_time_us();
    while (!u->started && plat_time_us() - t0 < 200000) { }
    if (!u->started) { u->stop = 1; me_finish(seq); LOGW(LOG_BOOT, "Media Engine bench: did not start"); return; }
    t0 = plat_time_us();
    while (plat_time_us() - t0 < 20000) { }
    u->stop = 1;
    uint64_t wall = plat_time_us() - t0;
    me_finish(seq);
    sceKernelDcacheWritebackInvalidateRange(raw, 0x22000 + 64);
    free(raw);
    if (!me_ok) return;
    me_ticks_ms = (uint32_t)((uint64_t)b->c_wait * 1000 / (wall ? wall : 1));
    /* the main CPU's own speed: the same 19-instruction loop, 100000 times, by the clock */
    uint64_t c = plat_time_us();
    __asm__ volatile (".set push\n.set noreorder\nli $t0, 100000\n1:\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\naddu $t1,$t1,$t2\n"
                      "addiu $t0,$t0,-1\nbnez $t0,1b\nnop\n.set pop" ::: "t0", "t1", "t2");
    uint64_t cpu_us = plat_time_us() - c;
    float tpus = me_ticks_ms / 1000.0f;
    #define PER(v, n) ((float)(v) / (float)(n))
    LOGI(LOG_BOOT, "Media Engine bench: Count %u per ms (%u in %u us); in Count ticks: instruction %.3f (main CPU: %.1f M instructions/s), mult+mflo %.2f, madd %.2f; load (loop %.1f): main RAM cached %.2f, miss %.2f, uncached %.2f; ME memory cached %.2f, miss %.2f, uncached %.2f; store and loop (loop %.1f): main RAM %.2f, ME memory %.2f; %.2f ticks per us",
         (unsigned)me_ticks_ms, (unsigned)b->c_wait, (unsigned)wall, PER(b->c_alu, 19000), 1900000.0f / (float)(cpu_us ? cpu_us : 1),
         PER(b->c_mul, 4000), PER(b->c_madd, 8000), PER(b->c_loop, 1),
         PER(b->c_ram_hit, 2048), PER(b->c_ram_miss, 2048), PER(b->c_ram_unc, 2048), PER(b->c_sp_hit, 2048), PER(b->c_sp_miss, 2048), PER(b->c_sp_unc, 2048),
         PER(b->c_st_loop, 1), PER(b->c_ram_st, 4096), PER(b->c_sp_st, 4096), tpus);
    #undef PER
}
int plat_me_async(void) { return me_ok; }
const char* plat_me_name(void) { return me_ok ? "Media Engine" : "main CPU"; }

/* mt_me.prx is inside EBOOT.PBP (DATA.PSAR entry MEK1, tools/make_psar.py): the EBOOT is the only
 * file to copy. Loaded from the open EBOOT at the entry's offset; if the firmware refuses that, from a
 * copy in memory; if that is refused too, from a file next to the EBOOT, written from the entry only
 * when it is missing or different (one Memory Stick write, the first time). Called with the I/O lock. */
static SceUID me_load_module(const char** how) {
    uint32_t off = 0, size = 0;
    char path[300];
    snprintf(path, sizeof(path), "%s/mt_me.prx", dir);
    if (!rom_psar_entry("MEK1", &off, &size) || size == 0 || size > 256 * 1024) {
        *how = "from the file next to EBOOT.PBP (none inside it)";
        return sceKernelLoadModule(path, 0, NULL);
    }
    SceUID mod = -1;
    SceUID fd = sceIoOpen(eboot, PSP_O_RDONLY, 0);
    if (fd >= 0) {
        if (sceIoLseek(fd, off, PSP_SEEK_SET) == (SceOff)off) mod = sceKernelLoadModuleByID(fd, 0, NULL);
        sceIoClose(fd);
    }
    *how = "from inside EBOOT.PBP";
    if (mod >= 0) return mod;
    LOGI(LOG_BOOT, "Media Engine: mt_me.prx from inside EBOOT.PBP (offset 0x%X, %u bytes) refused (%08X): from memory",
         (unsigned)off, (unsigned)size, (unsigned)mod);
    uint8_t* buf = (uint8_t*)memalign(64, size);
    int got = -1;
    if (buf && (fd = sceIoOpen(eboot, PSP_O_RDONLY, 0)) >= 0) {
        if (sceIoLseek(fd, off, PSP_SEEK_SET) == (SceOff)off) got = sceIoRead(fd, buf, size);
        sceIoClose(fd);
    }
    if (got == (int)size) {
        mod = sceKernelLoadModuleBufferUsbWlan(size, buf, 0, NULL);
        *how = "from inside EBOOT.PBP, through memory";
        if (mod < 0) {
            LOGI(LOG_BOOT, "Media Engine: mt_me.prx from memory refused (%08X): from a file next to EBOOT.PBP", (unsigned)mod);
            uint8_t* old = (uint8_t*)memalign(64, size + 1);
            int same = 0;
            if (old && (fd = sceIoOpen(path, PSP_O_RDONLY, 0)) >= 0) {
                same = sceIoRead(fd, old, size + 1) == (int)size && memcmp(old, buf, size) == 0;
                sceIoClose(fd);
            }
            free(old);
            if (!same && (fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777)) >= 0) {
                int w = sceIoWrite(fd, buf, size);
                sceIoClose(fd);
                LOGI(LOG_BOOT, "Media Engine: %s written from inside EBOOT.PBP (%d of %u bytes)", path, w, (unsigned)size);
            }
            mod = sceKernelLoadModule(path, 0, NULL);
            *how = same ? "from the file next to EBOOT.PBP (the same as inside it)" : "from the file next to EBOOT.PBP, written from inside it";
        }
    }
    free(buf);
    return mod;
}

void plat_me_init(void) {
    sceKernelDcacheWritebackInvalidateAll();           /* no cached copy of the line, ever */
    me = (volatile struct MeCtl*)((uint32_t)&me_ctl_mem | 0x40000000u);
    memset((void*)me, 0, sizeof(*me));
    me->init = 1;
    me_block.ctl = me;
    me_block.check = ~(uint32_t)me;                    /* a stale copy of the block (zeros) is not taken */
    mt_crash_blk.entry = (uint32_t)(uintptr_t)mt_crash_entry;
    mt_crash_blk.stack = (uint32_t)(uintptr_t)(mt_crash_stack + sizeof(mt_crash_stack));
    mt_crash_blk.registered = 1;
    mt_crash_blk.state = 0;
    me_block.crash = &mt_crash_blk;
    me_block.crash_check = ~(uint32_t)(uintptr_t)&mt_crash_blk;
    sceKernelDcacheWritebackAll();                     /* mt_me.prx looks for the block in RAM */
    if (sceIoDevctl("kemulator:", 3, NULL, 0, NULL, 0) >= 0) {   /* it would hang starting a kernel module */
        me_why = "an emulator";
        LOGI(LOG_BOOT, "Media Engine: none in an emulator: audio tasks on the main CPU");
        return;
    }
    plat_io_lock();
    const char* how = NULL;
    SceUID mod = me_load_module(&how);
    int status = 0, r = mod;
    if (mod >= 0) r = sceKernelStartModule(mod, 0, NULL, &status, NULL);
    plat_io_unlock();
    if (mod < 0 || r < 0) {
        me_why = "mt_me.prx not loaded";
        LOGW(LOG_BOOT, "Media Engine: mt_me.prx not loaded (%08X, start %08X): audio tasks on the main CPU", (unsigned)mod, (unsigned)r);
        return;
    }
    if (me->boot_status != ME_PRX_VERSION) {
        me_why = me->boot_status ? "mt_me.prx from another build" : "mt_me.prx did not start it";
        LOGW(LOG_BOOT, "Media Engine: %s (%s; status %u, this EBOOT needs %u): audio tasks on the main CPU",
             me_why, how, (unsigned)me->boot_status, (unsigned)ME_PRX_VERSION);
        return;
    }
    LOGI(LOG_BOOT, "Media Engine: mt_me.prx loaded %s", how);
    me_ok = 1;
    uint64_t t0 = plat_time_us();
    me_ping_word[0] = 0;
    uint32_t seq = me_queue(me_ping, me_ping_word, sizeof(me_ping_word));
    me_finish(seq);
    if (!me_ok || me_ping_word[0] != 0x600DF00Du) {
        me_disable("no answer to the ping");
        return;
    }
    LOGI(LOG_BOOT, "Media Engine: running (mt_me.prx; answered in %u us)", (unsigned)(plat_time_us() - t0));
    if (mt_crash_blk.registered == 0) LOGI(LOG_BOOT, "crash reports on: a CPU fault writes its address to log.txt (main() at 0x%08X)", (unsigned)(uintptr_t)&main);
    else LOGW(LOG_BOOT, "crash reports off: the exception handler was not registered (%08X)", (unsigned)mt_crash_blk.registered);
    me_bench();
}
/* After a resume the ME was reset: mt_me.prx starts it again (its kernel thread) */
static void me_resumed(void) { if (me && me_ok) me->reboot_req = me->reboot_req + 1; me_reboots_seen++; }
/* Before the EBOOT ends: the ME leaves its code (a job in progress ends first) for a loop in its own
 * memory. Exiting while it still ran the EBOOT's code froze the whole PSP after the HOME menu. */
static void me_park(void) {
    if (!me) return;
    me_parking = 1;
    me->init = 0;
    __asm__ volatile ("sync");
    if (!me_ok && me->boot_status == 0) return;
    uint64_t t0 = plat_time_us();
    while (!me->parked && plat_time_us() - t0 < 300000) sceKernelDelayThread(1000);
}

/* ---- sound out: an SRC channel at 32 kHz, fed by its own thread from aout.c (the game's sound
 * stretched to real time) ---- */
#define AO_BLOCK 512
static int16_t ao_buf[2][AO_BLOCK * 2] __attribute__((aligned(64)));
static int ao_ch = -1;
static void audio_out(void* arg) {
    (void)arg;
    for (int k = 0;; k ^= 1) {
        aout_pull(ao_buf[k], AO_BLOCK);
        sceKernelDcacheWritebackRange(ao_buf[k], sizeof(ao_buf[0]));
        if (ao_ch >= 0) sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, ao_buf[k]);
        else sceKernelDelayThread(16000);
    }
}
void plat_audio_rate(uint32_t hz) { if (hz != 32000) LOGW(LOG_AI, "sound: the game asked for %u Hz; played at 32000 Hz", (unsigned)hz); }
void plat_audio_push(const uint32_t* frames, uint32_t n) { aout_push(frames, n); }
void plat_audio_init(void) {
    ao_ch = sceAudioSRCChReserve(AO_BLOCK, 32000, 2);
    if (ao_ch < 0) LOGE(LOG_AI, "sound: sceAudioSRCChReserve failed (%08X): no sound", (unsigned)ao_ch);
    start_thread("mt_audio", audio_out, NULL, 16, 0x14);
}
void plat_audio_report(void) {
    if (me_lost || me_reboots_seen)
        LOGI(LOG_PERF, "Media Engine: %u jobs lost and done again on the main CPU, %u resumes", (unsigned)me_lost, (unsigned)me_reboots_seen);
}

/* ---- watchdog ---- */
/* A thread above everything but the HOME callback looks four times a second. A GE that has not
 * finished for 1.5 s is reported and its queue cancelled (frozen GE = frozen HOME menu: the PSP had
 * to be switched off); a game that has not moved for 4 s is reported once (which thread, what the
 * renderer and the Memory Stick are doing), so log.txt says where a freeze happened. */
static volatile int halted;             /* the fatal error screen or the exit: nothing to watch */
static volatile uint64_t io_since;      /* a ROM read in progress started then (0: none) */
static volatile uint32_t io_off, io_len;
/* The freeze on the screen too, over the game's last picture: with the Memory Stick stuck nothing
 * reaches log.txt, and twice (c71bcea in a cup doubles match, c311852 at a Bowser doubles start)
 * the PSP stopped with nothing in it and switched itself off. This text means its threads still ran
 * 4 s after the game stopped; a frozen picture without it, that the whole PSP had stopped. */
static void freeze_screen(const char* l1, const char* l2, const char* l3) {
    void* top = NULL;
    int bw = 0, fmt = 0;
    if (sceDisplayGetFrameBuf(&top, &bw, &fmt, PSP_DISPLAY_SETBUF_IMMEDIATE) < 0 || !top || bw != 512) return;
    pspDebugScreenInitEx(top, fmt, 0);
    pspDebugScreenSetBackColor(0xFF000000);
    pspDebugScreenSetTextColor(0xFF60FFFF);
    pspDebugScreenSetXY(0, 1);
    pspDebugScreenPrintf("%.200s\n%.200s\n%.200s\n", l1, l2, l3);
    pspDebugScreenSetTextColor(0xFFFFFFFF);
    pspDebugScreenPrintf("log.txt may not get this: a photo of this screen tells where it stopped.");
}
extern volatile int g_net_waiting;   /* net.c */
static void watchdog(void* arg) {
    (void)arg;
    uint32_t vi = g_vi_count;
    uint64_t last = plat_time_us(), vi_t = last;
    int told = 0, ticks = 0;
    uint32_t low_kb = ~0u;
    for (;;) {
        sceKernelDelayThread(250000);
        if (halted) { sceKernelSleepThread(); continue; }
        uint64_t t = plat_time_us();
        /* Every 30 s: free memory and the battery (2026-12-14 the PSP switched itself off in a cup
         * match after 9 matches loaded, with nothing in the log: a leak or the power would show here). */
        if (++ticks % 120 == 0) {
            uint32_t kb = (uint32_t)(sceKernelTotalFreeMemSize() / 1024);
            if (kb < low_kb) low_kb = kb;
            LOGI(LOG_MEM, "PSP: free memory %u KB (largest block %u KB, lowest %u KB), battery %d%%%s, %d C",
                 (unsigned)kb, (unsigned)(sceKernelMaxFreeMemSize() / 1024), (unsigned)low_kb,
                 scePowerGetBatteryLifePercent(), scePowerIsPowerOnline() ? " (on the charger)" : "", scePowerGetBatteryTemp());
        }
        /* From 60 s, every 2 minutes: the most each thread's stack ever used (the kernel reads the
         * stack's untouched fill from its end: ~0.3 ms for a 64 KB stack, and this thread is above
         * the game's, so one thread a tick), then one line. */
        static int stk_used[24];
        int ph = ticks % 480 - 240;
        if (ticks >= 240 && ph >= 0 && ph < n_stk) {
            int fr = sceKernelGetThreadStackFreeSize(stk[ph].th);
            stk_used[ph] = fr < 0 ? -1 : (stk[ph].kb * 1024 - fr + 1023) / 1024;   /* -1: that thread is gone */
        } else if (ticks >= 240 && ph == n_stk) {
            char b[400]; int o = 0;
            for (int i = 0; i < n_stk && o < (int)sizeof(b) - 40; i++)
                if (stk_used[i] >= 0) o += snprintf(b + o, sizeof(b) - (size_t)o, "%s%s %d/%d", o ? ", " : "", stk[i].name, stk_used[i], stk[i].kb);
            LOGI(LOG_MEM, "PSP: stack used at most (KB used/KB of each thread's stack): %s", o ? b : "none");
        }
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
        if (g_vi_count != vi || g_net_waiting) { vi = g_vi_count; vi_t = t; told = 0; continue; }   /* a wait for the other PSP: net.c's own limits */
        if (!told && t - vi_t > 4000000) {
            told = 1;
            static char where[200];
            gfx_where(where, sizeof(where));
            uint64_t is = io_since, ws = gb_sync_since;
            static char l1[120], l3[200];
            snprintf(l1, sizeof(l1), "The game has not moved for %u s (VI %u), game thread T%d.", (unsigned)((t - vi_t) / 1000000), (unsigned)vi, sched_current_id());
            snprintf(l3, sizeof(l3), "%s%u ms; ROM read: %s%u ms (offset 0x%X, %u bytes); Media Engine: %u of %u jobs done%s",
                     ws ? "Waiting for the GE for " : "Not waiting for the GE ", (unsigned)(ws && t > ws ? (t - ws) / 1000 : 0),
                     is ? "in progress for " : "none, ", (unsigned)(is && t > is ? (t - is) / 1000 : 0), (unsigned)io_off, (unsigned)io_len,
                     me ? (unsigned)me->done : 0u, me ? (unsigned)me->req : 0u, me_ok ? "" : " (not in use)");
            LOGE(LOG_THR, "%s Renderer: %s. %s", l1, where, l3);
            plat_writer_kick();
            static char l2[220];
            snprintf(l2, sizeof(l2), "Renderer: %s", where);
            freeze_screen(l1, l2, l3);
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
static void net_down_for_exit(int moved);
static void __attribute__((noreturn)) safe_exit(const char* perf_why, const char* log_why) {
    static volatile int once;
    if (once++) { for (;;) sceKernelSleepThread(); }
    mt_crash_blk.state = 2;             /* exiting: the PSP's own handling again */
    halted = 1;
    me_park();
    /* The game threads under everything (they still run if nothing else wants the CPU), so the
     * system's threads the network's and the PSP's stop need are not held up by a busy game. */
    int moved = game_prio_set(0x70, sceKernelGetThreadId());
    SceUInt timeout = 5000000;
    int locked = io_sema < 0 || sceKernelWaitSema(io_sema, 1, &timeout) >= 0;
    exit_holds_io = 1;
    net_down_for_exit(moved);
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
    LOGI(LOG_BOOT, "FPU: threads start with FCR31 %08X (exception traps on:%s%s%s%s%s): off in every thread of the port, as on the N64 for these",
         (unsigned)fcr31_seen, fcr31_seen & 0x800 ? " invalid" : "", fcr31_seen & 0x400 ? " divide-by-zero" : "", fcr31_seen & 0x200 ? " overflow" : "",
         fcr31_seen & 0x100 ? " underflow" : "", fcr31_seen & 0x80 ? " inexact" : "");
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
#ifdef MT_NOLOG
    pspDebugScreenPrintf("Press X to quit.");
#else
    pspDebugScreenPrintf("Details in log.txt. Press X to quit.");
#endif
    SceCtrlData c;
    do { sceKernelDelayThread(50000); sceCtrlPeekBufferPositive(&c, 1); } while (!(c.Buttons & PSP_CTRL_CROSS));
    plat_exit(1);
}

static int exit_cb(int a, int b, void* c) {
    (void)a; (void)b; (void)c;
    safe_exit("HOME -> exit", "the player quit from the HOME menu");
    return 0;
}
static int power_cb(int a, int flags, void* c) {
    (void)a; (void)c;
    if (flags & PSP_POWER_CB_RESUME_COMPLETE) me_resumed();
    /* Low battery, once (the PSP turns itself off soon after); nothing while it suspends: no
     * Memory Stick writes then. */
    static int told_low;
    if ((flags & PSP_POWER_CB_BATTERY_LOW) && !told_low &&
        !(flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_POWER_SWITCH | PSP_POWER_CB_STANDBY))) {
        told_low = 1;
        LOGW(LOG_BOOT, "the PSP says its battery is low (%d%%): it turns itself off soon", flags & PSP_POWER_CB_BATTPOWER);
    }
    return 0;
}
static int cb_thread(SceSize args, void* argp) {
    (void)args; (void)argp;
    sceKernelRegisterExitCallback(sceKernelCreateCallback("mt_exit", exit_cb, NULL));
    SceUID pcb = sceKernelCreateCallback("mt_power", power_cb, NULL);
    if (scePowerRegisterCallback(-1, pcb) < 0) scePowerRegisterCallback(0, pcb);
    sceKernelSleepThreadCB();
    return 0;
}

void rt_main(const char* dir);

int main(int argc, char** argv) {
    fpu_no_traps();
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

/* ---- blocks for a while (the session's start: net.c), from the memory the heap leaves ---- */
static struct { void* p; SceUID id; } tmp_blk[16];
void* plat_alloc_tmp(uint32_t size, const char* name) {
    for (int i = 0; i < 16; i++) {
        if (tmp_blk[i].p) continue;
        SceUID id = sceKernelAllocPartitionMemory(2, name, PSP_SMEM_Low, size + 64, NULL);
        if (id < 0) {
            LOGW(LOG_MEM, "%s: %u KB not available (error %08X, largest free block %u KB)", name, (unsigned)(size / 1024),
                 (unsigned)id, (unsigned)(sceKernelMaxFreeMemSize() / 1024));
            return NULL;
        }
        uint8_t* p = (uint8_t*)(((uintptr_t)sceKernelGetBlockHeadAddr(id) + 63) & ~(uintptr_t)63);
        memset(p, 0, size);
        tmp_blk[i].p = p; tmp_blk[i].id = id;
        return p;
    }
    LOGW(LOG_MEM, "%s: no room in the table of blocks", name);
    return NULL;
}
void plat_free_tmp(void* p) {
    if (!p) return;
    for (int i = 0; i < 16; i++)
        if (tmp_blk[i].p == p) { sceKernelFreePartitionMemory(tmp_blk[i].id); tmp_blk[i].p = NULL; return; }
}

/* ---- ad hoc: one PDP socket in the group "MTENNIS" ----
 * Joining the group takes seconds, so a thread of its own brings the network up and down while
 * the game (and the window) go on. Its stack threads run above the game (0x18: FrogGBA, packets
 * in bursts otherwise). Every step logs the free memory (MK64 Portable did the same). */
#define ADHOC_PORT  0x4D54           /* "MT" */
#define ADHOC_GROUP "MTENNIS"
#define NET_PRIO    0x18
static volatile int net_want, net_st;   /* net_st: 0 down, 1 going up, 2 up, 3 going down, -1 failed, -2 the switch is off */
static int pdp = -1, ok_common, ok_adhoc, ok_net, ok_adhocinit, ok_ctl;
static uint8_t self_mac[6];
static SceUID net_sema = -1;
static uint32_t net_tx_err, net_rx_err, net_last_err, net_rejoins;
static volatile int ctl_state = -1;      /* sceNetAdhocctlGetState, as the net thread last read it (1: in the group) */
static uint64_t link_bad_since;
static int rejoin_try;                   /* tries since this PSP left the group (link_check) */
static volatile int net_seek;            /* net.c: looking for a host that has not been heard (plat_net_seek) */
static uint64_t alone_since;
static uint32_t net_regroups;
static struct productStruct adhoc_product;

static void net_mem(const char* when) {
    LOGI(LOG_NET, "PSP: %s: free memory %u KB, largest block %u KB", when, (unsigned)(sceKernelTotalFreeMemSize() / 1024),
         (unsigned)(sceKernelMaxFreeMemSize() / 1024));
}
static void adhoc_down(void) {
    if (pdp >= 0) { sceNetAdhocPdpDelete(pdp, 0); pdp = -1; }
    if (ok_ctl) { sceNetAdhocctlDisconnect(); sceNetAdhocctlTerm(); ok_ctl = 0; }
    if (ok_adhocinit) { sceNetAdhocTerm(); ok_adhocinit = 0; }
    if (ok_net) { sceNetTerm(); ok_net = 0; }
    if (ok_adhoc) { sceUtilityUnloadNetModule(PSP_NET_MODULE_ADHOC); ok_adhoc = 0; }
    if (ok_common) { sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON); ok_common = 0; }
}
static int adhoc_fail(const char* what, int rc) {
    LOGE(LOG_NET, "PSP: %s failed (%08X)", what, (unsigned)rc);
    adhoc_down();
    return -1;
}
/* The network stack's threads, once in the group: every thread's name and priority goes to the log,
 * and those of the stack ("SceNet...") that run at or below the game's priority are put at
 * NET_PRIO. In the first PSP test the stack's packets waited 300-500 ms in matches while the game
 * kept the CPU 99% busy: some of its helpers are below the game (FrogGBA Multiplayer WiFi found the
 * same with its stack threads at 0x18). net.c also sleeps 100 us at every VI of a session for the
 * ones this cannot see or move (kernel threads). */
static SceUID stack_th[16];
static int n_stack_th;
/* The CPU time of the network's threads (WLAN driver, sceNet, ad hoc), in microseconds since they
 * started: net.c logs it per window. */
uint32_t plat_net_stack_us(void) {
    uint32_t us = 0;
    for (int i = 0; i < n_stack_th; i++) {
        SceKernelThreadInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.size = sizeof ti;
        if (sceKernelReferThreadStatus(stack_th[i], &ti) >= 0) us += ti.runClocks.low;
    }
    return us;
}
static void net_threads(void) {
    static SceUID ids[96];
    int n = 0, moved = 0;
    n_stack_th = 0;
    if (sceKernelGetThreadmanIdList(SCE_KERNEL_TMID_Thread, ids, 96, &n) < 0) { LOGW(LOG_NET, "PSP: the thread list is not readable"); return; }
    if (n > 96) n = 96;
    for (int i = 0; i < n; i++) {
        SceKernelThreadInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.size = sizeof ti;
        if (sceKernelReferThreadStatus(ids[i], &ti) < 0) continue;
        int pr = ti.currentPriority, to = pr;
        if ((!strncmp(ti.name, "SceNet", 6) || !strncmp(ti.name, "SceWlan", 7)) && n_stack_th < 16) stack_th[n_stack_th++] = ids[i];
        if (!strncmp(ti.name, "SceNet", 6) && pr >= GAME_PRIO && sceKernelChangeThreadPriority(ids[i], NET_PRIO) >= 0) { to = NET_PRIO; moved++; }
        if (to != pr) LOGI(LOG_NET, "PSP: thread %s: priority 0x%02X -> 0x%02X (above the game's 0x%02X)", ti.name, pr, to, GAME_PRIO);
        else LOGI(LOG_NET, "PSP: thread %s: priority 0x%02X", ti.name, pr);
    }
    LOGI(LOG_NET, "PSP: %d threads seen, %d of the network stack's moved above the game; the game's threads at 0x%02X", n, moved, game_prio);
}
static int ctl_join(int ms) {            /* 1 once in the group */
    for (int i = 0; i < ms / 50 && net_want; i++) {
        int st = 0;
        if (sceNetAdhocctlGetState(&st) < 0) st = -1;
        ctl_state = st;
        if (st == 1) return 1;
        sceKernelDelayThread(50000);
    }
    return 0;
}
/* Leaves the group and waits until the PSP says so (the state is not 1 at once after a Disconnect:
 * a Connect too early may find the old group half closed). */
static void ctl_leave(int ms) {
    sceNetAdhocctlDisconnect();
    for (int i = 0; i < ms / 50; i++) {
        int st = 0;
        if (sceNetAdhocctlGetState(&st) < 0 || st == 0) break;
        sceKernelDelayThread(50000);
    }
    sceKernelDelayThread(100000);
}
/* Into the group again with a new socket: leave and connect; from the second try, the ad hoc control
 * itself is restarted first (Term/Init, as at the start). 8.5 s at most per try. */
static int rejoin(void) {
    if (pdp >= 0) { sceNetAdhocPdpDelete(pdp, 0); pdp = -1; }
    ctl_leave(1500);
    if (rejoin_try >= 2 && ok_ctl) {
        sceNetAdhocctlTerm();
        int rc = sceNetAdhocctlInit(0x2000, NET_PRIO, &adhoc_product);
        LOGI(LOG_NET, "PSP: ad hoc control restarted (%08X)", (unsigned)rc);
        if (rc < 0) { ok_ctl = 0; return 0; }
    }
    if (!ok_ctl) return 0;
    int ok = sceNetAdhocctlConnect(ADHOC_GROUP) >= 0 && ctl_join(7000);
    if (ok) pdp = sceNetAdhocPdpCreate(self_mac, ADHOC_PORT, 0x8000, 0);
    if (ok && pdp >= 0) net_threads();
    return ok && pdp >= 0;
}
/* While up, every 200 ms: still in the group? Out of it for 1 s: join again (net.c shows "waiting"
 * meanwhile, and ends the session after 20 s without a word: room for two tries). In the PSP test of
 * 82702ad one PSP left the group in a match and two plain rejoins (Disconnect, 200 ms, Connect) failed;
 * another time one worked in 4.5 s. */
static void link_check(void) {
    int st = 0;
    if (sceNetAdhocctlGetState(&st) < 0) st = -1;
    ctl_state = st;
    if (st == 1 && pdp >= 0) { link_bad_since = 0; rejoin_try = 0; return; }
    uint64_t t = plat_time_us();
    if (!link_bad_since) { link_bad_since = t; LOGW(LOG_NET, "PSP: out of the ad hoc group (state %d)", st); return; }
    if (t - link_bad_since < 1000000) return;
    net_rejoins++;
    rejoin_try++;
    int ok = rejoin();
    LOGW(LOG_NET, "PSP: joining the ad hoc group again (%u, try %d): %s, %u ms after leaving it", (unsigned)net_rejoins, rejoin_try,
         ok ? "in it" : "failed", (unsigned)((plat_time_us() - link_bad_since) / 1000));
    if (ok) { link_bad_since = 0; rejoin_try = 0; ctl_state = 1; }
}
/* The other PSPs in this one's group (-1: not readable). */
static int ctl_peers(void) {
    static SceNetAdhocctlPeerInfo pl[8];
    int len = (int)sizeof pl;
    if (sceNetAdhocctlGetPeerList(&len, pl) < 0) return -1;
    return len / (int)sizeof(SceNetAdhocctlPeerInfo);
}
/* While net.c looks for a host it has not heard: two PSPs that connect at the same moment can each
 * make a group of the same name, and those never merged (PSP test of 82702ad: 53 s apart, the window
 * closed with no session). Alone in the group for 4 s (plus up to 2 s from this PSP's address, so two
 * that look at once do not leave together), this one leaves and connects again, which joins the
 * other's group when there is one. */
static void seek_check(void) {
    if (!net_seek || ctl_state != 1 || pdp < 0) { alone_since = 0; return; }
    int n = ctl_peers();
    uint64_t t = plat_time_us();
    if (n > 0) { alone_since = 0; return; }
    if (!alone_since) { alone_since = t; return; }
    if (t - alone_since < 4000000u + (uint64_t)(self_mac[5] % 9u) * 250000u) return;
    net_regroups++;
    LOGW(LOG_NET, "PSP: looking for a host, alone in the ad hoc group for %u ms (peer list %d): connecting again (%u)",
         (unsigned)((t - alone_since) / 1000), n, (unsigned)net_regroups);
    rejoin_try = 0;
    int ok = rejoin();
    LOGI(LOG_NET, "PSP: connected again: %s, %d other PSPs in the group, %u ms", ok ? "in a group" : "failed", ok ? ctl_peers() : -1,
         (unsigned)((plat_time_us() - t) / 1000));
    if (!ok) link_bad_since = plat_time_us();     /* link_check tries again */
    alone_since = 0;
}
void plat_net_seek(int on) { net_seek = on; }
static int adhoc_up(void) {
    uint64_t t0 = plat_time_us();
    net_mem("before the network");
    if (sceWlanGetSwitchState() != 1) { LOGW(LOG_NET, "PSP: the wireless switch is off"); return -2; }
    int rc = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    if (rc < 0) return adhoc_fail("loading NET_COMMON", rc);
    ok_common = 1;
    rc = sceUtilityLoadNetModule(PSP_NET_MODULE_ADHOC);
    if (rc < 0) return adhoc_fail("loading NET_ADHOC", rc);
    ok_adhoc = 1;
    rc = sceNetInit(0x20000, NET_PRIO, 0x1000, NET_PRIO, 0x1000);
    if (rc < 0) return adhoc_fail("sceNetInit", rc);
    ok_net = 1;
    rc = sceNetAdhocInit();
    if (rc < 0) return adhoc_fail("sceNetAdhocInit", rc);
    ok_adhocinit = 1;
    memset(&adhoc_product, 0, sizeof adhoc_product);
    memcpy(adhoc_product.product, "MTENNIS64", 9);
    rc = sceNetAdhocctlInit(0x2000, NET_PRIO, &adhoc_product);
    if (rc < 0) return adhoc_fail("sceNetAdhocctlInit", rc);
    ok_ctl = 1;
    /* The first PSP test: one try stayed out of the group for 15 s, the next joined in 4 s. */
    int joined = 0;
    for (int attempt = 1; attempt <= 3 && net_want && !joined; attempt++) {
        if (attempt > 1) {
            LOGW(LOG_NET, "PSP: not in the ad hoc group after 10 s: trying again (%d of 3)", attempt);
            sceNetAdhocctlDisconnect();
            sceKernelDelayThread(300000);
        }
        rc = sceNetAdhocctlConnect(ADHOC_GROUP);
        if (rc < 0) return adhoc_fail("sceNetAdhocctlConnect", rc);
        joined = ctl_join(10000);
    }
    if (!joined) return adhoc_fail(net_want ? "joining the ad hoc group (3 tries of 10 s)" : "joining the ad hoc group (cancelled)", ctl_state);
    link_bad_since = 0; rejoin_try = 0; alone_since = 0;
    sceWlanGetEtherAddr(self_mac);
    pdp = sceNetAdhocPdpCreate(self_mac, ADHOC_PORT, 0x8000, 0);
    if (pdp < 0) return adhoc_fail("sceNetAdhocPdpCreate", pdp);
    net_mem("network up");
    LOGI(LOG_NET, "PSP: ad hoc group %s joined in %u ms", ADHOC_GROUP, (unsigned)((plat_time_us() - t0) / 1000));
    net_threads();
    return 0;
}
static void net_thread(void* arg) {
    (void)arg;
    for (;;) {
        int want = net_want;
        if (want && net_st == 0) {
            int k = game_prio_set(GAME_PRIO_NET, -1);
            LOGI(LOG_NET, "PSP: the game's %d threads at 0x%02X while the network is up (WLAN driver 0x27, ad hoc auth 0x30)", k, GAME_PRIO_NET);
            net_st = 1;
            int r = adhoc_up();
            if (r < 0) game_prio_set(GAME_PRIO, -1);
            net_st = r < 0 ? r : 2;
            continue;
        }
        if (!want && net_st != 0) {
            uint64_t t0 = plat_time_us();
            net_st = 3;                  /* before the game thread runs again (this thread is above it) */
            adhoc_down();
            if (!exit_holds_io) game_prio_set(GAME_PRIO, -1);
            net_st = 0;
            LOGI(LOG_NET, "PSP: network down in %u ms (send errors %u, receive errors %u, last %08X)", (unsigned)((plat_time_us() - t0) / 1000),
                 (unsigned)net_tx_err, (unsigned)net_rx_err, (unsigned)net_last_err);
            net_mem("network down");
            continue;
        }
        if (net_st == 2) {
            SceUInt to = 200000;
            sceKernelWaitSema(net_sema, 1, &to);
            if (net_want && net_st == 2) link_check();
            if (net_want && net_st == 2) seek_check();
            continue;
        }
        sceKernelWaitSema(net_sema, 1, NULL);
    }
}
int plat_net_start(void) {
    if (net_sema < 0) {
        net_sema = sceKernelCreateSema("mt_net", 0, 0, 100, NULL);
        if (net_sema < 0 || start_thread("mt_net", net_thread, NULL, 16, NET_PRIO) < 0) return -1;
    }
    net_tx_err = net_rx_err = net_rejoins = net_regroups = 0; net_last_err = 0; ctl_state = -1; net_seek = 0;
    net_want = 1;
    sceKernelSignalSema(net_sema, 1);
    return 0;
}
/* safe_exit: the network down before the PSP's own stop (it waits for the same threads); the game
 * threads are already under everything. 3 s at most. */
static void net_down_for_exit(int moved) {
    if (net_sema < 0 || net_st == 0) { LOGI(LOG_BOOT, "exit: %d game threads put under the system's", moved); return; }
    uint64_t t0 = plat_time_us();
    net_want = 0;
    sceKernelSignalSema(net_sema, 1);
    while (net_st != 0 && plat_time_us() - t0 < 3000000) sceKernelDelayThread(10000);
    LOGI(LOG_BOOT, "exit: %d game threads put under the system's; network %s in %u ms", moved, net_st == 0 ? "down" : "NOT down",
         (unsigned)((plat_time_us() - t0) / 1000));
}
int plat_net_ready(uint8_t self[6]) {
    int st = net_st;
    if (!net_want) return -1;
    if (st == 2) { memcpy(self, self_mac, 6); return 1; }
    return st < 0 ? st : 0;              /* 3: going down, then up again (the thread does both in turn) */
}
int plat_net_send(const uint8_t* to, const void* p, int n) {
    static uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    if (net_st != 2 || pdp < 0) return -1;
    int rc = sceNetAdhocPdpSend(pdp, to ? (unsigned char*)to : bcast, ADHOC_PORT, (void*)p, (unsigned)n, 0, 1);
    if (rc < 0) { net_tx_err++; net_last_err = (uint32_t)rc; return -1; }
    return n;
}
int plat_net_recv(uint8_t from[6], void* p, int cap) {
    if (net_st != 2 || pdp < 0) return 0;
    unsigned short port = 0;
    int len = cap;
    int rc = sceNetAdhocPdpRecv(pdp, from, &port, p, &len, 0, 1);
    if (rc < 0) {
        if ((uint32_t)rc != 0x80410709u) { net_rx_err++; net_last_err = (uint32_t)rc; }   /* anything but "nothing yet" */
        return 0;
    }
    return len;
}
const char* plat_net_status(void) {
    static char b[160];
    char st[16];
    if (ctl_state == 1) snprintf(st, sizeof st, "joined"); else snprintf(st, sizeof st, "state %d", ctl_state);
    snprintf(b, sizeof b, "group %s, radio send errors %u (last %08X), receive errors %u, joined again %u, connected again alone %u",
             st, (unsigned)net_tx_err, (unsigned)net_last_err, (unsigned)net_rx_err, (unsigned)net_rejoins, (unsigned)net_regroups);
    return b;
}
void plat_net_stop(void) {
    net_want = 0;
    if (net_sema >= 0) sceKernelSignalSema(net_sema, 1);
}
