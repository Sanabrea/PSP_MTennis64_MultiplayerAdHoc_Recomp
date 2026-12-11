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


extern "C" { uint8_t rsp_dmem[4096] __attribute__((aligned(64))); AudStats aud_stats; }

static struct __attribute__((aligned(64))) {
    const uint8_t* ram;               /* the game's RAM (g_rdram), same layout as DMEM */
    uint32_t ram_size;
    AudWrites* out;
    const AudWrites* prev;
    const AudWrites* prev2;
    const AudSnap* snap;
} ctx;
#define a_ram ctx.ram
#define a_ram_size ctx.ram_size
#define a_out ctx.out
static inline int wmap_any(const AudWrites* o, uint32_t lo, uint32_t hi) {   /* [lo, hi) */
    for (uint32_t b = lo >> AUD_WMAP_SHIFT, e = (hi - 1) >> AUD_WMAP_SHIFT; b <= e; b++)
        if (o->wmap[(b >> 5) & 1023] & (1u << (b & 31))) return 1;
    return 0;
}
/* DMEM mem..mem+n (from RAM dram..dram+n) gets the bytes o wrote there, in write order */
static void overlay(const AudWrites* o, uint32_t mem, uint32_t dram, uint32_t n) {
    for (uint32_t k = 0; k < o->n; k++) {
        uint32_t wd = o->w[k].dram, we = wd + o->w[k].len;
        uint32_t lo = wd > dram ? wd : dram, hi = we < dram + n ? we : dram + n;
        if (lo >= hi) continue;
        const uint8_t* src = o->bytes + o->w[k].at + (lo - wd);
        for (uint32_t i = 0; i < hi - lo; i += 4)
            *(uint32_t*)(void*)(rsp_dmem + ((mem + (lo - dram) + i) & 0xFFC)) = *(const uint32_t*)(const void*)(src + i);
    }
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
#define DMW(a) (*(uint32_t*)(void*)(rsp_dmem + ((a) & 0xFFC)))
extern "C" void rsp_dma_read(uint32_t mem, uint32_t dram, uint32_t len) {
    uint32_t n = ((len & 0xFFF) | 7) + 1, rows = ((len >> 12) & 0xFF) + 1, skip = len >> 20;
    mem &= 0xFF8; dram &= 0xFFFFF8;
    if (mem & 0x1000) { a_out->bad++; return; }   /* IMEM: the recompiled code has no overlays */
    aud_stats.dma_bytes += n * rows;
    for (uint32_t r = 0; r < rows; r++) {
#ifdef MT_HOST
        if (!snap_find(dram, n)) { extern void race_note(const uint8_t* ram, uint32_t dram, uint32_t n); race_note(a_ram, dram, n); }
#endif
        const uint8_t* sn = snap_find(dram, n);
        if (sn) for (uint32_t i = 0; i < n; i += 4) DMW(mem + i) = *(const uint32_t*)(const void*)(sn + i);
        else for (uint32_t i = 0; i < n; i += 4) DMW(mem + i) = ram32(dram + i);
        if (ctx.prev2 && ctx.prev2->n && wmap_any(ctx.prev2, dram, dram + n)) overlay(ctx.prev2, mem, dram, n);
        if (ctx.prev && ctx.prev->n && wmap_any(ctx.prev, dram, dram + n)) overlay(ctx.prev, mem, dram, n);
        if (a_out->n && wmap_any(a_out, dram, dram + n)) overlay(a_out, mem, dram, n);
        mem += n; dram += n + skip;
    }
}
extern "C" void rsp_dma_write(uint32_t mem, uint32_t dram, uint32_t len) {
    uint32_t n = ((len & 0xFFF) | 7) + 1, rows = ((len >> 12) & 0xFF) + 1, skip = len >> 20;
    mem &= 0xFF8; dram &= 0xFFFFF8;
    if (mem & 0x1000) { a_out->bad++; return; }
    for (uint32_t r = 0; r < rows; r++) {
        AudWrites* o = a_out;
        if (o->n == AUD_MAX_WRITES || o->used + n > AUD_WRITE_BYTES) { o->bad++; return; }
        o->w[o->n].dram = dram; o->w[o->n].len = n; o->w[o->n].at = o->used; o->n++;
        for (uint32_t i = 0; i < n; i += 4) *(uint32_t*)(void*)(o->bytes + o->used + i) = DMW(mem + i);
        o->used += n;
        for (uint32_t b = dram >> AUD_WMAP_SHIFT, e = (dram + n - 1) >> AUD_WMAP_SHIFT; b <= e; b++) o->wmap[(b >> 5) & 1023] |= 1u << (b & 31);
        mem += n; dram += n + skip;
    }
}

extern "C" void aud_set_out(AudWrites* out) { a_out = out; out->n = 0; out->used = 0; out->bad = 0; memset(out->wmap, 0, sizeof(out->wmap)); }

extern "C" void aud_setup(const uint8_t* ram, uint32_t ram_size, const uint32_t task[16], AudWrites* out,
                          const AudWrites* prev, const AudWrites* prev2, const AudSnap* snap) {
    a_ram = ram; a_ram_size = ram_size; ctx.prev = prev; ctx.prev2 = prev2; ctx.snap = snap;
    aud_set_out(out);
    memset(&aud_stats, 0, sizeof(aud_stats));
    uint32_t data = task[6], data_size = task[7];
    rsp_dma_read(0, data, (data_size ? (data_size < 0xF80 ? data_size : 0xF80) : 0xF80) - 1);
    for (int i = 0; i < 16; i++) RSP_MEM_W_STORE(0xFC0 + 4 * i, 0, task[i]);
}

extern "C" int aud_asp(const uint32_t task[16]) {
    RspExitReason r = aspMain(const_cast<uint8_t*>(a_ram), task[4]);
    return r == RspExitReason::Broke ? 0 : (int)r;
}
