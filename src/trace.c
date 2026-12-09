/* Trace builds (`make host-trace`, `make psp-trace`): N64Recomp puts a hook at the start of every
 * game function (MarioTennisRecomp/tools/make_trace_config.py) that calls mt_trace(vram).
 *   - the first call of each function is logged (TRC), in order: shows how far the game got;
 *   - each game thread keeps its last 64 calls, printed with every thread dump (stall, fatal
 *     error, end of run): shows where each thread is.
 * Normal builds have no hooks, so this costs nothing there. */
#include <stdio.h>
#include "rt.h"

#define RING 64
#define MAX_IDS 64
#define SEEN_BITS (1u << 20)               /* one bit per word of 0x80000000-0x803FFFFF + windows */

static uint32_t ring[MAX_IDS][RING];
static uint32_t pos[MAX_IDS];
static uint8_t seen[SEEN_BITS / 8];
static uint32_t n_traced;

static uint32_t seen_index(uint32_t vram) { return ((vram >> 2) ^ (vram >> 22)) & (SEEN_BITS - 1); }

void mt_trace(uint32_t vram) {
    int id = sched_current_id();
    if (id < 0 || id >= MAX_IDS) id = 0;
    ring[id][pos[id]++ % RING] = vram;
    uint32_t i = seen_index(vram);
    if (!(seen[i >> 3] & (1u << (i & 7)))) {
        seen[i >> 3] |= (uint8_t)(1u << (i & 7));
        n_traced++;
        LOGI(LOG_TRACE, "first call 0x%08X (#%u)", (unsigned)vram, (unsigned)n_traced);
    }
}

void trace_dump(int id, int level) {
    if (id < 0 || id >= MAX_IDS || pos[id] == 0) return;
    char line[64 * 9 + 8];
    int n = 0;
    uint32_t k = pos[id] < RING ? pos[id] : RING;
    for (uint32_t j = 0; j < k; j++) n += snprintf(line + n, sizeof(line) - n, " %08X", (unsigned)ring[id][(pos[id] - k + j) % RING]);
    log_write(LOG_TRACE, level, "thread %d last %u calls (oldest first):%s", id, (unsigned)k, line);
}
