/* The RSP side of an audio task: DMEM, SP DMA, and the game's own audio microcode recompiled
 * (rsp/aspMain.cpp) on the vector unit of src/rsp/librecomp/rsp.hpp. audio_hle.c does the same work
 * faster; this one is the reference (MT_AUDIO=check) and the fallback for anything it does not do.
 * Pure computation, no OS calls: on the PSP this runs on the Media Engine.
 *
 * Reads of the game's RAM come straight from it (the main CPU wrote its cache back before the
 * task). Writes are kept aside (AudWrites), in order, for the main CPU to copy into the game's
 * RAM (audio.c): the Media Engine never writes a cache line the main CPU may hold. Everything it
 * writes is here, in 64-byte lines of its own. A read sees the task's own earlier writes, as on
 * the RSP: the game's audio library works in chunks of 184 samples, several per task, and each
 * chunk reloads the state (decoder history, pitch position, volumes) the one before saved. */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "librecomp/rsp.hpp"
#include "audio_rsp.h"

RspExitReason aspMain(uint8_t* rdram, uint32_t ucode_addr);


extern "C" {
uint8_t aud_dmem_ram[4096] __attribute__((aligned(64)));
AudCore aud_core = { aud_dmem_ram, 0 };
AudStats aud_stats;
/* On the Media Engine, DMEM lives in its own 2 MB (0x80000000 up, cached; the stack is at the top):
 * every command reads and writes it, and the main CPU never needs it. A word after it says it holds
 * DMEM already (after a reset it does not: then it starts from aud_dmem_ram, zeros at boot). */
#define ME_DMEM ((uint8_t*)0x80100000u)
#define ME_DMEM_MAGIC (*(volatile uint32_t*)0x80101000u)
void aud_use_me_memory(int on_me) {
    aud_core.timing = on_me;
    if (!on_me) { aud_core.dmem = aud_dmem_ram; return; }
    if (ME_DMEM_MAGIC != 0x444D454Du) { memcpy(ME_DMEM, aud_dmem_ram, 4096); ME_DMEM_MAGIC = 0x444D454Du; }
    aud_core.dmem = ME_DMEM;
}
}

static struct __attribute__((aligned(64))) {
    const uint8_t* ram;               /* the game's RAM (g_rdram), same layout as DMEM */
    uint32_t ram_size;
    AudWrites* out;
    const AudWrites* src[AUD_DEPTH_MAX];   /* this task's writes, then the tasks before's (newest first; NULL past the last) */
    const AudSnap* snap;
} ctx;
#define a_ram ctx.ram
#define a_ram_size ctx.ram_size
#define a_out ctx.out
#ifdef MT_HOST
extern "C" { int aud_sim_old; }
#endif
static inline uint32_t idx_hash(uint32_t piece) { return (piece * 2654435761u) >> 23; }   /* 0..511 */
static inline uint32_t seen_bit(uint32_t piece) { return (piece * 2654435761u) >> 22; }      /* 0..1023 */
static void idx_add(AudWrites* o, uint32_t k, uint32_t dram, uint32_t n) {
    for (uint32_t p = dram >> 8, e = (dram + n - 1) >> 8; p <= e; p++) {
        uint32_t sb = seen_bit(p);
        o->seen[sb >> 5] |= 1u << (sb & 31);
        uint32_t h = idx_hash(p), probe = 0;
        for (; probe < 16; probe++, h = (h + 1) & (AUD_IDX_SLOTS - 1)) {
            AudIdx* x = &o->idx[h];
            if (x->gen != o->gen) { x->gen = o->gen; x->piece = p; x->cnt = 0; }
            if (x->piece != p) continue;
            if (x->cnt < AUD_IDX_LIST) x->list[x->cnt++] = (uint8_t)k; else o->many = 1;
            break;
        }
        if (probe == 16) o->many = 1;
    }
}
/* the writes of o that may touch [dram, dram + n), as bits */
static int idx_find(const AudWrites* o, uint32_t dram, uint32_t n, uint32_t m[8]) {
    uint32_t p0 = dram >> 8, p1 = (dram + n - 1) >> 8, hit = 0;
    for (uint32_t p = p0; p <= p1 && !hit; p++) { uint32_t sb = seen_bit(p); hit = o->seen[sb >> 5] & (1u << (sb & 31)); }
    if (!hit) return 0;
    for (int i = 0; i < 8; i++) m[i] = 0;
    if (o->many) {
        for (uint32_t k = 0; k < o->n; k += 32) m[k >> 5] = o->n - k >= 32 ? ~0u : (1u << (o->n - k)) - 1;
        return 1;
    }
    int any = 0;
    for (uint32_t p = p0; p <= p1; p++) {
        for (uint32_t h = idx_hash(p), probe = 0; probe < 16; probe++, h = (h + 1) & (AUD_IDX_SLOTS - 1)) {
            const AudIdx* x = &o->idx[h];
            if (x->gen != o->gen) break;
            if (x->piece != p) continue;
            for (uint32_t i = 0; i < x->cnt; i++) m[x->list[i] >> 5] |= 1u << (x->list[i] & 31);
            any = 1;
            break;
        }
    }
    return any;
}
/* the copy of dram..dram+n made when the task started, if any */
static const uint8_t* snap_find(uint32_t dram, uint32_t n) {
    const AudSnap* s = ctx.snap;
    if (!s || !s->n) return 0;
    if (dram >= s->r[0].dram && dram + n <= s->r[0].dram + s->r[0].len) return s->bytes + s->r[0].at + (dram - s->r[0].dram);
    for (uint32_t h = aud_snap_hash(dram), i = 0; i < AUD_SNAP_SLOTS && s->slot[h]; i++, h = (h + 1) & (AUD_SNAP_SLOTS - 1)) {
        const AudRange* r = &s->r[s->slot[h] - 1];
        if (r->dram == dram && n <= r->len) return s->bytes + r->at;
    }
    return 0;
}

/* SP DMA. len: the SP_RD_LEN / SP_WR_LEN value (bytes - 1 in bits 0-11, rows - 1 in 12-19, skip
 * in 20-31). Lengths go up to a multiple of 8 and addresses down to one, as on the RSP; both
 * memories hold 32-bit words in the same order, so a DMA copies words. */
static inline uint32_t ram32(uint32_t p) { return p + 4 <= a_ram_size ? *(const uint32_t*)(const void*)(a_ram + p) : 0; }
#define DMW(a) (*(uint32_t*)(void*)(dm + ((a) & 0xFFC)))
/* n bytes into DMEM at mem (wrapping as the RSP's DMA does) */
static inline void dm_put(uint8_t* dm, uint32_t mem, const uint8_t* src, uint32_t n) {
    if (mem + n <= 4096) { uint32_t* d = (uint32_t*)(void*)(dm + mem); const uint32_t* q = (const uint32_t*)(const void*)src; for (uint32_t i = 0; i < n / 4; i++) d[i] = q[i]; }
    else for (uint32_t i = 0; i < n; i += 4) DMW(mem + i) = *(const uint32_t*)(const void*)(src + i);
}
extern "C" void rsp_dma_read(uint32_t mem, uint32_t dram, uint32_t len) {
    uint8_t* const dm = rsp_dmem;
    uint32_t n = ((len & 0xFFF) | 7) + 1, rows = ((len >> 12) & 0xFF) + 1, skip = len >> 20;
    mem &= 0xFF8; dram &= 0xFFFFF8;
    if (mem & 0x1000) { a_out->bad++; return; }   /* IMEM: the recompiled code has no overlays */
    aud_stats.dma_bytes += n * rows; aud_stats.dma_rows += rows;
    for (uint32_t r = 0; r < rows; r++) {
        /* Each 8 bytes from the newest write that has them (this task's, the task before's, the one
         * before that: not in the RAM yet), else from the copy made at the start, else the RAM. */
        const uint32_t units = n >> 3;
        uint32_t left = units, cov[16];
        int cov_on = 0;
#ifdef MT_HOST
        if (aud_sim_old) {                         /* the old overlay: every write of each task with a write in a 256-byte piece of the row */
            for (int s3 = 0; s3 < AUD_DEPTH_MAX && ctx.src[s3]; s3++) {
                const AudWrites* o = ctx.src[s3];
                uint32_t m[8];
                if (!o || !o->n || !idx_find(o, dram, n, m)) continue;
                aud_stats.old_scan += o->n;
                for (uint32_t k = 0; k < o->n; k++) {
                    uint32_t wd = o->w[k].dram, we = wd + o->w[k].len;
                    uint32_t lo = wd > dram ? wd : dram, hi = we < dram + n ? we : dram + n;
                    if (lo < hi) aud_stats.old_words += (hi - lo) / 4;
                }
            }
        }
#endif
        for (int s3 = 0; s3 < AUD_DEPTH_MAX && ctx.src[s3] && left; s3++) {
            const AudWrites* o = ctx.src[s3];
            uint32_t m[8];
            if (!o || !o->n || !idx_find(o, dram, n, m)) continue;
            for (int wi = 7; wi >= 0 && left; wi--) {
                while (m[wi] && left) {
                    uint32_t b = 31 - (uint32_t)__builtin_clz(m[wi]), k = (uint32_t)wi * 32 + b;
                    m[wi] &= ~(1u << b);
                    if (k >= o->n) continue;
                    uint32_t wd = o->w[k].dram, we = wd + o->w[k].len;
                    uint32_t lo = wd > dram ? wd : dram, hi = we < dram + n ? we : dram + n;
                    if (lo >= hi) continue;
                    aud_stats.ovl_scan++;
                    const uint8_t* wsrc = o->bytes + o->w[k].at + (lo - wd);
                    if (left == units && lo == dram && hi == dram + n) {   /* all of it */
                        dm_put(dm, mem, wsrc, n);
                        aud_stats.ovl_words += n / 4;
                        left = 0;
                        break;
                    }
                    if (!cov_on) { for (uint32_t i = 0; i < (units + 31) / 32; i++) cov[i] = 0; cov_on = 1; }
                    for (uint32_t u = (lo - dram) >> 3, ue = (hi - dram) >> 3; u < ue; u++, wsrc += 8) {
                        if (cov[u >> 5] & (1u << (u & 31))) continue;
                        cov[u >> 5] |= 1u << (u & 31);
                        DMW(mem + 8 * u) = *(const uint32_t*)(const void*)wsrc;
                        DMW(mem + 8 * u + 4) = *(const uint32_t*)(const void*)(wsrc + 4);
                        aud_stats.ovl_words += 2;
                        left--;
                    }
                }
            }
        }
        if (left) {
            const uint8_t* sn = snap_find(dram, n);
            if (!sn && ctx.snap) aud_stats.ram_bytes += left * 8;
#ifdef MT_HOST
            if (!sn) { extern void race_note(const uint8_t* ram, uint32_t dram, uint32_t n); race_note(a_ram, dram, n); }
#endif
            if (left == units) {
                if (sn) dm_put(dm, mem, sn, n);
                else for (uint32_t i = 0; i < n; i += 4) DMW(mem + i) = ram32(dram + i);
            } else {
                for (uint32_t u = 0; u < units; u++) {
                    if (cov[u >> 5] & (1u << (u & 31))) continue;
                    DMW(mem + 8 * u) = sn ? *(const uint32_t*)(const void*)(sn + 8 * u) : ram32(dram + 8 * u);
                    DMW(mem + 8 * u + 4) = sn ? *(const uint32_t*)(const void*)(sn + 8 * u + 4) : ram32(dram + 8 * u + 4);
                }
            }
        }
        mem += n; dram += n + skip;
    }
}
extern "C" void rsp_dma_write(uint32_t mem, uint32_t dram, uint32_t len) {
    uint8_t* const dm = rsp_dmem;
    uint32_t n = ((len & 0xFFF) | 7) + 1, rows = ((len >> 12) & 0xFF) + 1, skip = len >> 20;
    mem &= 0xFF8; dram &= 0xFFFFF8;
    if (mem & 0x1000) { a_out->bad++; return; }
    for (uint32_t r = 0; r < rows; r++) {
        AudWrites* o = a_out;
        if (o->n == AUD_MAX_WRITES || o->used + n > AUD_WRITE_BYTES) { o->bad++; return; }
        o->w[o->n].dram = dram; o->w[o->n].len = n; o->w[o->n].at = o->used;
        idx_add(o, o->n, dram, n);
        o->n++;
        if (mem + n <= 4096) { const uint32_t* q = (const uint32_t*)(const void*)(dm + mem); uint32_t* d = (uint32_t*)(void*)(o->bytes + o->used); for (uint32_t i = 0; i < n / 4; i++) d[i] = q[i]; }
        else for (uint32_t i = 0; i < n; i += 4) *(uint32_t*)(void*)(o->bytes + o->used + i) = DMW(mem + i);
        o->used += n;
        mem += n; dram += n + skip;
    }
}

extern "C" void aud_set_out(AudWrites* out) {
    a_out = out; ctx.src[0] = out; out->n = 0; out->used = 0; out->bad = 0; out->many = 0;
    for (int i = 0; i < 32; i++) out->seen[i] = 0;
    if (++out->gen == 0) { memset(out->idx, 0, sizeof(out->idx)); out->gen = 1; }
}

extern "C" void aud_setup(const uint8_t* ram, uint32_t ram_size, const uint32_t task[16], AudWrites* out,
                          const AudWrites* const prev[AUD_DEPTH_MAX - 1], const AudSnap* snap) {
    a_ram = ram; a_ram_size = ram_size; ctx.snap = snap;
    int k = 0;
    for (; k < AUD_DEPTH_MAX - 1 && prev[k]; k++) ctx.src[k + 1] = prev[k];
    for (; k < AUD_DEPTH_MAX - 1; k++) ctx.src[k + 1] = NULL;
    aud_set_out(out);
    memset(&aud_stats, 0, sizeof(aud_stats));
    uint32_t data = task[6], data_size = task[7];
    rsp_dma_read(0, data, (data_size ? (data_size < 0xF80 ? data_size : 0xF80) : 0xF80) - 1);
    aud_stats.ram_bytes = 0;                    /* that one from the RAM: the microcode's data, constant since boot */
    for (int i = 0; i < 16; i++) RSP_MEM_W_STORE(0xFC0 + 4 * i, 0, task[i]);
}

extern "C" int aud_asp(const uint32_t task[16]) {
    RspExitReason r = aspMain(const_cast<uint8_t*>(a_ram), task[4]);
    return r == RspExitReason::Broke ? 0 : (int)r;
}
