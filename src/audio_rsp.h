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
#define AUD_WMAP_SHIFT 8                            /* 256-byte pieces of the 8 MB of RAM */
typedef struct __attribute__((aligned(64))) {
    uint32_t n, used, bad;                          /* writes, bytes kept, DMAs not done (should be 0) */
    AudRange w[AUD_MAX_WRITES];
    uint32_t wmap[(8u << 20 >> AUD_WMAP_SHIFT) / 32] __attribute__((aligned(64)));   /* pieces written */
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
} AudStats;

#define AUD_HLE_FALLBACK (-100)
#ifdef __cplusplus
extern "C" {
#endif
extern AudStats aud_stats;               /* the last task's work (reset by aud_setup) */
extern uint8_t rsp_dmem[4096];          /* the RSP's DMEM, in the game RAM's layout (byte a at [a ^ 3]) */
void rsp_dma_read(uint32_t mem, uint32_t dram, uint32_t len);
void rsp_dma_write(uint32_t mem, uint32_t dram, uint32_t len);
/* Starts a task as the OS and the boot microcode do: the microcode's data, then the OSTask at
 * 0xFC0 (its 16 words, addresses physical). DMA reads come from snap where it has them, else
 * from ram, then get what prev2 and prev (the tasks two before and one before: their writes are
 * not in ram yet; or NULL) and this task wrote there, in that order; writes go to out. */
void aud_setup(const uint8_t* ram, uint32_t ram_size, const uint32_t task[16], AudWrites* out,
               const AudWrites* prev, const AudWrites* prev2, const AudSnap* snap);
void aud_set_out(AudWrites* out);
int aud_asp(const uint32_t task[16]);   /* the recompiled microcode: 0 when it ended normally */
int aud_hle_task(const uint32_t task[16]);   /* audio_hle.c: 0, or AUD_HLE_FALLBACK (DMEM then undefined) */
#ifdef __cplusplus
}
#endif
#endif
