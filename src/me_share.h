/* The line the EBOOT (src/plat_psp.c, main CPU, user mode) shares with mt_me.prx (tools/me/mek.c,
 * kernel mode), whose loop runs on the Media Engine: one 64-byte cache line, only ever used through
 * the uncached alias (address | 0x40000000) on both sides, so it needs no cache maintenance.
 *
 * Jobs are queued: the CPU fills slot (seq & 7) and then sets req = seq; the Media Engine runs them in
 * order, calling func(arg[slot]), and sets done = seq after each (at most 7 waiting: audio.c keeps up
 * to 5 tasks in flight). Plain C, no SDK types: both builds use it. */
#ifndef ME_SHARE_H
#define ME_SHARE_H

struct MeCtl {
    volatile unsigned int init;         /* the Media Engine's loop runs while this is set */
    volatile unsigned int req;          /* CPU: jobs queued so far */
    volatile unsigned int done;         /* ME: jobs finished so far */
    volatile unsigned int func;         /* void (*)(void*): EBOOT code the ME calls for every job */
    volatile unsigned int arg[8];       /* job seq's argument in slot seq & 7 */
    volatile unsigned int boot_status;  /* PRX: ME_PRX_VERSION once booted */
    volatile unsigned int reboot_req;   /* CPU -> PRX: boot the ME again (after a resume) */
    volatile unsigned int reboot_done;  /* PRX: reboot_req served */
    volatile unsigned int parked;       /* ME: 1 once it left the EBOOT's code for good (init cleared) */
};                                      /* 16 words: a whole 64-byte line, nothing else in it */

/* Crash reports (2026-12-14: the PSP froze and switched itself off with nothing in log.txt, twice).
 * mt_me.prx registers the system's default exception handler (tools/me/exc.S): a CPU exception in
 * a user-mode thread (a bad address, a bus error, a reserved instruction...) saves the registers
 * here and sends that thread to `entry` (EBOOT code) on its own stack, which writes the cause, the
 * address and the registers to log.txt and shows the error screen. Kernel-mode exceptions, and a
 * second one while a report is in progress, go to the handler that was there before. The offsets
 * are the assembler's (exc.S): keep them. */
struct MtCrash {
    volatile unsigned int state;        /* 0 armed, 1 a report in progress, 2 off (the EBOOT ends) */
    unsigned int entry;                 /* +4  EBOOT code the faulting thread is sent to */
    unsigned int stack;                 /* +8  top of the stack it runs on */
    volatile int registered;            /* +12 PRX: what registering the handler returned (1: not yet) */
    unsigned int r[32];                 /* +16 the registers, r[0] .. r[31] */
    unsigned int status, cause, epc, badvaddr, lo, hi;   /* +144 .. +164 */
    unsigned int pad[2];
};                                      /* 176 bytes */
#define MT_CRASH_R 16
#define MT_CRASH_STATUS 144

/* What mt_me.prx looks for in the EBOOT's memory (ARK passes a kernel module no arguments): these
 * four words, 16-byte aligned, then the uncached address of the MeCtl and its complement (a copy
 * of the block made before the EBOOT filled it in is skipped), then the MtCrash's address and its
 * complement. */
/* boot_status once mt_me.prx started the ME: the layout above (2: 8 slots, func, parked). An
 * mt_me.prx from another build writes another value and the EBOOT does not use it. */
/* 3: the block also gives the crash block (its address and complement after the MeCtl's). */
#define ME_PRX_VERSION 3u
#define ME_MAGIC0 0x4D54454Du   /* "MTEM" */
#define ME_MAGIC1 0x4C494E45u
#define ME_MAGIC2 0x5F4D4554u
#define ME_MAGIC3 0x21544D21u

#endif
