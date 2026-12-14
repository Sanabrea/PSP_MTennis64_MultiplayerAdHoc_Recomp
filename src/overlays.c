/* Recompiled code sections: which C function runs at which N64 address.
 *
 * N64Recomp emits a table of sections (main + every overlay/module), each with its functions'
 * offsets. Main is fixed at 0x80031000. Overlays are LZ-compressed in the ROM and unpacked by the
 * game's own loader (func_80035CC0); its hooks (mt.us.toml) call mt_loader_begin/mt_on_segment_loaded,
 * which register the section at the address it landed on. Indirect calls (jalr, function
 * pointers) go through get_function(). Same logic as upstream's src/game/mt_game.cpp. */
#include <string.h>
#include "rt.h"
#include "snap.h"
#include "librecomp/sections.h"
#include "recomp_overlays.inl"      /* RecompiledFuncs: section_table, num_sections */

static int32_t sec_addr[64];
int32_t* section_addresses = sec_addr;

/* vram -> function, open addressing. A removed entry keeps its key with a NULL function. */
#define HBITS 14
#define HSIZE (1u << HBITS)
static uint32_t hkey[HSIZE];
static recomp_func_t* hval[HSIZE];
static int hcount;

static inline uint32_t hslot(uint32_t k) { return ((k >> 2) * 2654435761u) >> (32 - HBITS); }

static void map_put(uint32_t k, recomp_func_t* f) {
    uint32_t i = hslot(k), tomb = HSIZE;
    for (uint32_t n = 0; n < HSIZE; n++, i = (i + 1) & (HSIZE - 1)) {
        if (hkey[i] == k) { hval[i] = f; return; }
        if (hkey[i] == 0) break;
        if (hval[i] == NULL && tomb == HSIZE) tomb = i;
    }
    if (tomb != HSIZE) i = tomb;
    if (hkey[i] != 0 && hkey[i] != k && hval[i] != NULL) rt_fatal("function table full");
    hkey[i] = k; hval[i] = f; hcount++;
}

static recomp_func_t* map_get(uint32_t k) {
    uint32_t i = hslot(k);
    for (uint32_t n = 0; n < HSIZE; n++, i = (i + 1) & (HSIZE - 1)) {
        if (hkey[i] == k) return hval[i];
        if (hkey[i] == 0) return NULL;
    }
    return NULL;
}

/* Where each section currently sits (a TLB-mapped module is registered at two addresses). */
#define MAX_PLACED 256
static struct { int sec; uint32_t base; } placed[MAX_PLACED];
static int n_placed;

static void unload_range(uint32_t ram, uint32_t size) {
    for (int p = 0; p < n_placed;) {
        const SectionTableEntry* s = &section_table[placed[p].sec];
        uint32_t b = placed[p].base;
        if (b < ram + size && ram < b + s->size) {
            for (size_t i = 0; i < s->num_funcs; i++) {
                if (map_get(b + s->funcs[i].offset) == s->funcs[i].func) map_put(b + s->funcs[i].offset, NULL);
            }
            LOGI(LOG_LOAD, "unload section %u from 0x%08X", (unsigned)s->index, (unsigned)b);
            placed[p] = placed[--n_placed];
        } else {
            p++;
        }
    }
}

static void load_range(uint32_t vrom, uint32_t ram, uint32_t size) {
    for (size_t si = 0; si < ARRLEN(section_table); si++) {
        const SectionTableEntry* s = &section_table[si];
        if (s->rom_addr < vrom || s->rom_addr >= vrom + size) continue;
        uint32_t base = ram + (s->rom_addr - vrom);
        sec_addr[s->index] = (int32_t)base;
        for (size_t i = 0; i < s->num_funcs; i++) map_put(base + s->funcs[i].offset, s->funcs[i].func);
        if (n_placed == MAX_PLACED) rt_fatal("too many loaded sections");
        placed[n_placed].sec = (int)si; placed[n_placed].base = base; n_placed++;
        LOGI(LOG_LOAD, "section %u (%u functions, 0x%X bytes) at 0x%08X", (unsigned)s->index, (unsigned)s->num_funcs,
             (unsigned)s->size, (unsigned)base);
    }
}

void overlays_activate(uint32_t vrom, uint32_t ram, uint32_t size) {
    unload_range(ram, size);
    load_range(vrom, ram, size);
}

int overlays_count_funcs(void) {
    int n = 0;
    for (size_t si = 0; si < ARRLEN(section_table); si++) n += (int)section_table[si].num_funcs;
    return n;
}

void overlays_init(void) {
    for (size_t si = 0; si < ARRLEN(section_table) && si < 64; si++) sec_addr[section_table[si].index] = (int32_t)section_table[si].ram_addr;
    LOGI(LOG_LOAD, "%u code sections, %d functions in the build", (unsigned)num_sections, overlays_count_funcs());
    overlays_activate(section_table[0].rom_addr, section_table[0].ram_addr, section_table[0].size);  /* main */
}

recomp_func_t* get_function(int32_t vram) {
    recomp_func_t* f = map_get((uint32_t)vram);
    if (!f) {
        LOGE(LOG_LOAD, "call to 0x%08X: no function loaded there", (unsigned)vram);
        sched_dump_threads(LV_ERROR);
        rt_fatal("Call to unknown code at 0x%08X", (unsigned)vram);
    }
    return f;
}

/* ---- the game's segment loader (hooks in mt.us.toml) ---- */

typedef struct { uint32_t real_rom, vrom, vram, size; } OverlayInfo;
static const OverlayInfo overlay_table[] = {
#include "mt_overlay_table.inc"
};

static uint32_t loader_rom;
static uint64_t loader_t0;

void mt_loader_begin(uint32_t rom) {
    loader_rom = rom;
    loader_t0 = plat_time_us();
}

void mt_on_segment_loaded(uint8_t* rdram, uint32_t rom_end, uint32_t dest, uint32_t size) {
    (void)rom_end;
    uint32_t rom = loader_rom & 0x0FFFFFFFu;
    uint64_t us = plat_time_us() - loader_t0;
    g_perf.loads++;
    g_perf.load_us += us;
    const OverlayInfo* info = NULL;
    for (size_t i = 0; i < ARRLEN(overlay_table); i++) if (overlay_table[i].real_rom == rom) { info = &overlay_table[i]; break; }
    if (!info) {
        LOG_N(200, LV_INFO, LOG_LOAD, "data segment rom 0x%08X -> 0x%08X (0x%X bytes, %u us)", (unsigned)rom, (unsigned)dest, (unsigned)size, (unsigned)us);
        return;
    }
    g_perf.code_loads++;
    LOGI(LOG_LOAD, "code segment rom 0x%08X -> 0x%08X (0x%X bytes, %u us)", (unsigned)rom, (unsigned)dest, (unsigned)size, (unsigned)us);
    int tlb = (info->vram & 0xE0000000u) != 0x80000000u;
    if ((!tlb && dest != info->vram) || size != info->size) {
        LOGW(LOG_LOAD, "code segment rom 0x%08X at 0x%08X size 0x%X, expected 0x%08X size 0x%X", (unsigned)rom, (unsigned)dest,
             (unsigned)size, (unsigned)info->vram, (unsigned)info->size);
    }
    /* seg71: upstream centres the 304x224 layout in its 384-wide framebuffer (viewport x 608 -> 768;
     * the scissors are widened by instruction patches in mt.us.toml). Kept so the code matches. */
    if (rom == 0x009CD770 && dest == 0x800E8000) {
        const gpr vp = A(0x80124648);
        if (MEM_HU(0, vp) == 608 && MEM_HU(2, vp) == 448 && MEM_HU(8, vp) == 608 && MEM_HU(10, vp) == 448) MEM_H(8, vp) = 768;
    }
    if (tlb) overlays_activate(info->vrom, info->vram, info->size);
    overlays_activate(info->vrom, dest, info->size);
}

/* ---- the state for an ad hoc session's start (snap.c): the sections in place, the table again ---- */

void overlays_ser(Ser* s) {
    uint32_t n = (uint32_t)n_placed;
    ser_tmp(s, &n, sizeof(n));
    if (!s->bad && n > MAX_PLACED) { ser_fail(s, "%u code sections placed", (unsigned)n); return; }
    static struct { int sec; uint32_t base; } in[MAX_PLACED];
    for (uint32_t i = 0; i < n && !s->bad; i++) {
        if (!s->load) { in[i].sec = placed[i].sec; in[i].base = placed[i].base; }
        ser_tmp(s, &in[i], sizeof(in[i]));
        if (s->load && !s->bad && (in[i].sec < 0 || (size_t)in[i].sec >= ARRLEN(section_table))) { ser_fail(s, "unknown code section %d", in[i].sec); return; }
    }
    SER(s, sec_addr);
    if (s->load != 1 || s->bad) return;
    memset(hkey, 0, sizeof(hkey));
    memset(hval, 0, sizeof(hval));
    hcount = 0;
    n_placed = (int)n;
    for (uint32_t i = 0; i < n; i++) {
        const SectionTableEntry* sec = &section_table[in[i].sec];
        placed[i].sec = in[i].sec; placed[i].base = in[i].base;
        for (size_t f = 0; f < sec->num_funcs; f++) map_put(in[i].base + sec->funcs[f].offset, sec->funcs[f].func);
    }
}
