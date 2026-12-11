/* The line the EBOOT (src/plat_psp.c, main CPU, user mode) shares with mt_me.prx (tools/me/mek.c,
 * kernel mode), whose loop runs on the Media Engine: one 64-byte cache line, only ever used through
 * the uncached alias (address | 0x40000000) on both sides, so it needs no cache maintenance.
 *
 * Jobs are queued: the CPU fills slot (seq & 3) and then sets req = seq; the Media Engine runs them in
 * order and sets done = seq after each (at most 3 waiting). Plain C, no SDK types: both builds use it. */
#ifndef ME_SHARE_H
#define ME_SHARE_H

struct MeCtl {
    volatile unsigned int init;         /* the Media Engine's loop runs while this is set */
    volatile unsigned int req;          /* CPU: jobs queued so far */
    volatile unsigned int done;         /* ME: jobs finished so far */
    volatile unsigned int func[4];      /* void (*)(void*): EBOOT code the ME calls */
    volatile unsigned int arg[4];
    volatile unsigned int boot_status;  /* PRX: 1 booted */
    volatile unsigned int spins;        /* ME: +1 per 1024 idle polls */
    volatile unsigned int reboot_req;   /* CPU -> PRX: boot the ME again (after a resume) */
    volatile unsigned int reboot_done;  /* PRX: reboot_req served */
};

/* What mt_me.prx looks for in the EBOOT's memory (ARK passes a kernel module no arguments): these
 * four words, 16-byte aligned, then the uncached address of the MeCtl and its complement (a copy
 * of the block made before the EBOOT filled it in is skipped). */
#define ME_MAGIC0 0x4D54454Du   /* "MTEM" */
#define ME_MAGIC1 0x4C494E45u
#define ME_MAGIC2 0x5F4D4554u
#define ME_MAGIC3 0x21544D21u

#endif
