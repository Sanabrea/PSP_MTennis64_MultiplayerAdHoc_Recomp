/* Software TLB (port of upstream src/game/mt_tlb.cpp).
 *
 * Mario Tennis maps data (segment 2 at 0x02000000) and code (0x10000000 windows, 0x50000000)
 * through the CPU TLB and dereferences those addresses. Every memory access in the recompiled
 * code goes through mt_xlat (include/recomp.h); KSEG0 stays a single compare, the rest lands here. */
#include <stdint.h>
#include <string.h>
#include "rt.h"
#include "snap.h"

#define PAGE_SHIFT 12
#define KUSEG_PAGES (0x80000000u >> PAGE_SHIFT)
#define UNMAPPED 0xFFFFFFFFu
#define TLB_ENTRIES 32

/* virtual page -> 0x80000000 | physical page, or UNMAPPED (2 MiB). Read by src/xlat_psp.S too. */
uint32_t mt_page_table[KUSEG_PAGES];
uint32_t mt_xlat_count;                        /* slow-path translations (PERF "TLB slow path") */
static struct { uint32_t vaddr, size, pagemask, even, odd; } entries[TLB_ENTRIES];

void tlb_reset(void) {
    memset(mt_page_table, 0xFF, sizeof(mt_page_table));
    memset(entries, 0, sizeof(entries));
}

static void map_range(uint32_t vaddr, uint32_t size, uint32_t phys) {
    for (uint32_t off = 0; off < size; off += 1u << PAGE_SHIFT) {
        uint32_t page = (vaddr + off) >> PAGE_SHIFT;
        if (page < KUSEG_PAGES) mt_page_table[page] = 0x80000000u | ((phys + off) & ~((1u << PAGE_SHIFT) - 1));
    }
}

static void unmap_range(uint32_t vaddr, uint32_t size) {
    for (uint32_t off = 0; off < size; off += 1u << PAGE_SHIFT) {
        uint32_t page = (vaddr + off) >> PAGE_SHIFT;
        if (page < KUSEG_PAGES) mt_page_table[page] = UNMAPPED;
    }
}

/* Unmapped KUSEG pages and 0xC0000000 and up (never seen so far). Called by mt_xlat_slow and by
 * src/xlat_psp.S, which has saved every register. */
/* MT_SP_CHECK (include/recomp.h): $sp-relative accesses rely on the stack being in KSEG0. */
void mt_bad_sp(uint32_t sp) {
    rt_fatal("game stack pointer %08X is not a word-aligned KSEG0 address (in the function that called from %p)",
             (unsigned)sp, __builtin_return_address(0));
}

/* KSEG0 past the game's RAM comes here too (include/recomp.h). The port's area after it (cartridge
 * handle, lobby display list) is used as it is. Past that there is no RAM on the N64 and only a bug of
 * the game goes there (recomp/hooks.toml has one): the access goes to the trash page and is logged with
 * the game code that made it. Before, on the PSP, it reached whatever memory follows the N64 RAM
 * (2026-12-15: both PSPs stopped and switched off together in a 2P Ring Shot doubles match, nothing
 * logged). `from`: the return address into the game function (xlat_psp.S passes the caller's $ra). */
uint32_t mt_past_ram;                          /* such accesses (PERF line) */
gpr mt_xlat_rare(gpr address, uintptr_t from) {
    uint32_t a = (uint32_t)address;
    if (a - 0x80000000u < RDRAM_SIZE + RDRAM_EXTRA) return address;
    if (a - 0x80000000u < 0x20000000u) {
        mt_past_ram++;
        LOG_N(12, LV_WARN, LOG_TLB, "the game touched 0x%08X, past its RAM, at VI %u (code at %p, mt_xlat_rare%+ld): sent to a spare page",
              (unsigned)a, (unsigned)g_vi_count, (void*)from, (long)((intptr_t)from - (intptr_t)(uintptr_t)mt_xlat_rare));
        return A(0x80000000u | TRASH_PHYS | (a & ((1u << PAGE_SHIFT) - 1)));
    }
    LOG_N(32, LV_ERROR, LOG_TLB, "access to unmapped address 0x%08X (redirected to a spare page)", (unsigned)a);
    return A(0x80000000u | TRASH_PHYS | (a & ((1u << PAGE_SHIFT) - 1)));
}

gpr mt_xlat_slow(gpr address) {
    uint32_t a = (uint32_t)address;
    mt_xlat_count++;
    if ((a & 0xE0000000u) == 0xA0000000u) {                                  /* KSEG1 -> KSEG0 */
        a -= 0x20000000u;
        if ((a & MT_RAM_MASK) == 0x80000000u) return A(a);
        return mt_xlat_rare(A(a), (uintptr_t)__builtin_return_address(0));
    }
    if (a < 0x80000000u) {
        uint32_t p = mt_page_table[a >> PAGE_SHIFT];
        if (p != UNMAPPED) return A(p | (a & ((1u << PAGE_SHIFT) - 1)));
    }
    return mt_xlat_rare(address, (uintptr_t)__builtin_return_address(0));
}

gpr mt_xlat_func_slow(gpr address) {
    gpr out = mt_xlat_slow(address);
    LOG_N(20, LV_INFO, LOG_TLB, "call through mapped address 0x%08X -> 0x%08X", (unsigned)address, (unsigned)out);
    return out;
}

/* osMapTLB(index, pagemask, vaddr, evenpaddr, oddpaddr, asid): an entry maps an even and an odd
 * page of (pagemask + 0x2000) / 2 bytes each; -1 leaves that half invalid. */
void osMapTLB_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t index = (uint32_t)ctx->r4 & (TLB_ENTRIES - 1);
    uint32_t pagemask = (uint32_t)ctx->r5, vaddr = (uint32_t)ctx->r6, even = (uint32_t)ctx->r7, odd = stack_arg(ctx, 0);
    uint32_t page_size = (pagemask + 0x2000u) >> 1;
    LOG_N(64, LV_INFO, LOG_TLB, "osMapTLB(%u, mask 0x%X, 0x%08X -> 0x%08X / 0x%08X)", (unsigned)index, (unsigned)pagemask,
          (unsigned)vaddr, (unsigned)even, (unsigned)odd);
    /* The game remaps the same entries every frame; most calls change nothing (69% in a match). */
    if (entries[index].size == page_size * 2 && entries[index].vaddr == vaddr && entries[index].pagemask == pagemask &&
        entries[index].even == even && entries[index].odd == odd) return;
    if (entries[index].size) unmap_range(entries[index].vaddr, entries[index].size);
    entries[index].vaddr = vaddr;
    entries[index].size = page_size * 2;
    entries[index].pagemask = pagemask;
    entries[index].even = even;
    entries[index].odd = odd;
    if (even != 0xFFFFFFFFu) map_range(vaddr, page_size, even);
    if (odd != 0xFFFFFFFFu) map_range(vaddr + page_size, page_size, odd);
}

void osUnmapTLBAll_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram; (void)ctx;
    LOG_N(8, LV_INFO, LOG_TLB, "osUnmapTLBAll");
    tlb_reset();
}

/* 0x80033160 in the game: resolves TLB-mapped model data for the RSP. */
void mt_osVirtualToPhysical(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t a = (uint32_t)ctx->r4;
    uint32_t phys = (a & 0xC0000000u) == 0x80000000u ? a & 0x1FFFFFFFu : (uint32_t)mt_xlat_slow(A(a)) & 0x1FFFFFFFu;
    ctx->r2 = A(phys);
}

/* ---- the state for an ad hoc session's start (snap.c) ---- */

/* The page table from the entries, in index order (both machines then have the same one, whatever
 * order the entries were set in). */
void tlb_rebuild(void) {
    memset(mt_page_table, 0xFF, sizeof(mt_page_table));
    for (int i = 0; i < TLB_ENTRIES; i++) {
        if (!entries[i].size) continue;
        uint32_t half = entries[i].size >> 1;
        if (entries[i].even != 0xFFFFFFFFu) map_range(entries[i].vaddr, half, entries[i].even);
        if (entries[i].odd != 0xFFFFFFFFu) map_range(entries[i].vaddr + half, half, entries[i].odd);
    }
}

void tlb_ser(Ser* s) {
    SER(s, entries);
    if (s->load == 1 && !s->bad) tlb_rebuild();
}
