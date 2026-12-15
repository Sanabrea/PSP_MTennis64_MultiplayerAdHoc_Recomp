/* The game's whole state on one machine, to make another identical (the start of an ad hoc
 * session: the host's state goes to the PSP that joins; docs/ADHOC.md). */
#ifndef SNAP_H
#define SNAP_H

#include <stdint.h>

/* One routine per piece of state both saves and loads it: s->load says which. s->p NULL with
 * save: only the size is counted. A load that finds the state does not fit sets s->bad and a
 * reason, and changes nothing. */
typedef struct {
    uint8_t* p;
    uint32_t n, cap;
    int load, bad;                     /* load: 0 save, 2 check (reads only into temporaries), 1 copy */
    char why[160];
} Ser;
void ser_bytes(Ser* s, void* v, uint32_t n);   /* live state: a load copies only in its second pass */
void ser_tmp(Ser* s, void* v, uint32_t n);     /* a temporary: both load passes read it (for checks) */
void ser_fail(Ser* s, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#define SER(s, v) ser_bytes((s), &(v), (uint32_t)sizeof(v))

/* Each piece of the runtime (load: after every check passed, so a refused state changes nothing;
 * sched_ser checks first, so it runs first). */
void sched_ser(Ser* s);
void os_ser(Ser* s);
void overlays_ser(Ser* s);
void tlb_ser(Ser* s);
void tlb_rebuild(void);                /* the page table from the entries, as a load leaves it */
void audio_session_reset(void);        /* every audio task's writes in the RAM, then the copy-skipping maps empty */
void perf_session_start(void);         /* a PERF window starts now (the same VIs on both machines from here) */
void sched_repace(void);               /* real time starts again from this VI (after a wait) */

/* 1 when every game thread waits inside a call, or busy-waits in one of the game's two loops,
 * which reload the RAM each turn (nothing in C locals). Only at a VI, from session_vi(). */
int  sched_sync_ready(void);
void sched_sync_normalize(void);       /* on both machines at that VI, before saving or loading */

/* The runtime's state (not the RAM): save into buf (returns the size, 0 if cap is too small), load
 * from it (0, or -1 with the reason in why). The RAM itself travels apart (block by block). */
uint32_t snap_save_runtime(uint8_t* buf, uint32_t cap);
int snap_load_runtime(const uint8_t* buf, uint32_t n, char* why, int why_n);
/* Would the state load here, now? (0, or -1 and why.) A joiner runs its game until it does. */
int snap_check_runtime(const uint8_t* buf, uint32_t n, char* why, int why_n);

/* Mac test (MT_SNAP_SAVE / MT_SNAP_LOAD): from session_vi (net.c) at every VI. */
void snap_file_test_vi(void);
void os_eeprom_hold(void);             /* a joiner: the session's EEPROM is the host's, never written here */

#endif
