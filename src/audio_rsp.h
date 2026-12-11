/* One audio task (src/audio_rsp.cpp, src/audio_hle.c): no OS calls, so it can run on the PSP's
 * Media Engine. What it reads that the game may change while it runs is copied by the main CPU
 * when the task starts (AudSnap); its writes to the game's RAM are kept here, in order, for the
 * main CPU to copy in (src/audio.c). */
#ifndef AUDIO_RSP_H
#define AUDIO_RSP_H
#include <stdint.h>

typedef struct { uint32_t dram, len, at; } AudRange;

#define AUD_MAX_WRITES 256
#define AUD_WRITE_BYTES (32u << 10)
/* Which writes touched each 256-byte piece of RAM: a read looks only at those (a task's DMAs read
 * back what the two tasks before wrote: states, delay lines; scanning every write for each read
 * cost the Media Engine about a third of its time). Entries of an older task are told apart by gen. */
#define AUD_IDX_SLOTS 512
#define AUD_IDX_LIST 7
typedef struct { uint32_t piece, gen; uint8_t cnt, list[AUD_IDX_LIST]; } AudIdx;
typedef struct __attribute__((aligned(64))) {
    uint32_t n, used, bad;                          /* writes, bytes kept, DMAs not done (should be 0) */
    uint32_t gen, many;                             /* this task's index entries; many: look at every write */
    uint32_t seen[32];                              /* pieces written, hashed to 1024 bits: a quick no */
    AudRange w[AUD_MAX_WRITES];
    AudIdx idx[AUD_IDX_SLOTS] __attribute__((aligned(64)));
    uint8_t bytes[AUD_WRITE_BYTES] __attribute__((aligned(64)));   /* in the game RAM's layout */
} AudWrites;

/* Everything the task reads from the game's RAM (but the microcode's own data, which never
 * changes), copied by the main CPU when the task starts: the game changes some of it while the task
 * may still run (it builds the next command list in the same place, resets decoder states, clears
 * delay lines). r[0] is the command list; the others are found by their address (slot). */
#define AUD_SNAP_RANGES 400
#define AUD_SNAP_SLOTS 1024
#define AUD_SNAP_BYTES (40u << 10)
typedef struct __attribute__((aligned(64))) {
    uint32_t n, used, over;                         /* ranges, bytes, ranges that did not fit */
    AudRange r[AUD_SNAP_RANGES];
    uint16_t slot[AUD_SNAP_SLOTS];                  /* start address -> range + 1 (r[1..]) */
    uint8_t bytes[AUD_SNAP_BYTES] __attribute__((aligned(64)));
} AudSnap;
static inline uint32_t aud_snap_hash(uint32_t dram) { return (dram >> 3) * 2654435761u >> 22; }   /* 0..1023 */

/* Work done by a task, for the Media Engine's cost model (tools/psp-sim) and the log. */
typedef struct __attribute__((aligned(64))) {
    uint32_t cmds, adpcm_frames, resample_groups, envmix_groups, mixer_groups, other_groups, dma_bytes;
    uint32_t resample_fast;              /* of resample_groups: by the plain-array path */
    uint32_t envmix_zero;                /* buffer-groups (8 samples into one of the 4 buffers) at gain 0: a range check only */
    uint32_t dma_rows, ovl_scan, ovl_words; /* DMA rows read; pending writes looked at / words taken from them */
    uint32_t envmix_lanes;               /* buffer-groups with a gain per lane (volumes ramping) */
    uint32_t ram_bytes;                  /* read from the RAM: not in the copy, not in an overlay (0) */
    uint32_t resample_wild;              /* of resample_fast: with the table's exact clamps (not tame) */
    uint32_t old_scan, old_words;        /* host, MT_SIM_ME=old: what the overlay before 2026-12-11 looked at / copied */
    uint32_t cyc[8];                     /* Media Engine: CP0 Count ticks, by AUD_CY_* (0 elsewhere) */
} AudStats;
enum { AUD_CY_ADPCM, AUD_CY_RESAMPLE, AUD_CY_ENVMIX, AUD_CY_MIXER, AUD_CY_LOADSAVE, AUD_CY_OTHER, AUD_CY_SETUP, AUD_CY_JOB };

#define AUD_HLE_FALLBACK (-100)
#ifdef __cplusplus
extern "C" {
#endif
extern AudStats aud_stats;               /* the last task's work (reset by aud_setup) */
/* The RSP's DMEM, in the game RAM's layout (byte a at [a ^ 3]): aud_dmem_ram, or on the Media Engine
 * 4 KB of its own memory (aud_use_me_memory). Hot code copies the pointer to a local first. */
typedef struct __attribute__((aligned(64))) { uint8_t* dmem; int timing; } AudCore;   /* written by the job */
extern AudCore aud_core;
extern uint8_t aud_dmem_ram[4096];
#define rsp_dmem (aud_core.dmem)
/* Media Engine only (kernel mode): CP0 Count. Never called on the main CPU (user mode: an exception). */
static inline uint32_t aud_cyc(void) {
#ifdef __PSP__
    uint32_t c; __asm__ volatile ("mfc0 %0, $9" : "=r"(c)); return c;
#else
    return 0;
#endif
}
/* 1 when the caller runs on the Media Engine (its stack is in its own memory, 0x80000000 up) */
static inline int aud_on_me(void) {
#ifdef __PSP__
    return ((uint32_t)(uintptr_t)__builtin_frame_address(0) & 0xF0000000u) == 0x80000000u;
#else
    return 0;
#endif
}
void aud_use_me_memory(int on_me);      /* before aud_setup: DMEM in the ME's memory (first time: a copy) */
int aud_hle_ok(const uint8_t* list, uint32_t len);   /* 0: a command the HLE leaves to the microcode */
void rsp_dma_read(uint32_t mem, uint32_t dram, uint32_t len);
void rsp_dma_write(uint32_t mem, uint32_t dram, uint32_t len);
/* Starts a task as the OS and the boot microcode do: the microcode's data, then the OSTask at
 * 0xFC0 (its 16 words, addresses physical). DMA reads come from snap where it has them, else
 * from ram, then get what prev[AUD_DEPTH_MAX - 2] .. prev[0] (the tasks before, the newest first
 * in the array: their writes are not in ram yet; or NULL) and this task wrote there, in that
 * order; writes go to out. */
#define AUD_DEPTH_MAX 5
void aud_setup(const uint8_t* ram, uint32_t ram_size, const uint32_t task[16], AudWrites* out,
               const AudWrites* const prev[AUD_DEPTH_MAX - 1], const AudSnap* snap);
void aud_set_out(AudWrites* out);
int aud_asp(const uint32_t task[16]);   /* the recompiled microcode: 0 when it ended normally */
int aud_hle_task(const uint32_t task[16]);   /* audio_hle.c: 0, or AUD_HLE_FALLBACK (DMEM then undefined) */
#ifdef __cplusplus
}
#endif
#endif
