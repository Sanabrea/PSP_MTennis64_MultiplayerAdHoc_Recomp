/* Boot: what the cartridge's IPL3 and Mario Tennis's boot stub do before main (port of upstream
 * mt::on_init), then the game's entry point. Plus the small hooks mt.us.toml expects. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "gfx.h"

uint8_t* g_rdram;

#define BOOT_VRAM      0x80300000u
#define BOOT_LZ_OFFSET 0x350u      /* compressed main inside the boot copy */
#define MAIN_VRAM      0x80031000u
#define MAIN_LZ_SIZE   0x2AE10u

/* Camelot LZ, same algorithm as the boot loader at 0x80300080 (tools/mt_lz.py). */
static uint32_t lz_decompress(uint32_t src, uint32_t dst) {
    const uint32_t start = dst;
    src += 4;
    for (;;) {
        uint8_t flags = rd8(src++);
        if (flags == 0) { for (int i = 0; i < 8; i++) wr8(dst++, rd8(src++)); continue; }
        for (int bit = 0; bit < 8; bit++) {
            if (flags & (0x80 >> bit)) {
                uint8_t b0 = rd8(src), b1 = rd8(src + 1);
                uint32_t dist = ((b0 & 0xF0u) << 4) | b1;
                if (dist == 0) return dst - start;
                uint32_t n = b0 & 0xF, len;
                if (n == 0) { len = rd8(src + 2) + 0x11u; src += 3; }
                else { len = n == 1 ? 2 : n + 1; src += 2; }
                uint32_t from = dst - dist;
                for (uint32_t k = 0; k < len; k++) wr8(dst + k, rd8(from + k));
                dst += len;
            } else {
                wr8(dst++, rd8(src++));
            }
        }
    }
}

static void clear_ram(uint32_t start, uint32_t end) { for (uint32_t a = start; a < end; a += 4) wr32(a, 0); }

void recomp_entrypoint(uint8_t* rdram, recomp_context* ctx);

static void boot(void) {
    recomp_context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.f_odd = &ctx.f0.u32h;
    /* IPL3 copies ROM 0x1000..+1 MiB to the header entry point; the stub clears memory and unpacks main. */
    rom_to_rdram(BOOT_VRAM, 0x1000, 0x100000);
    /* Boot variables IPL3 leaves at 0x80000300. osTvType must be NTSC (1): with 0 (PAL) the USA game
     * takes its wrong-region path in func_80031420 and halts on a black screen. */
    wr32(0x80000300, 1);              /* osTvType: NTSC */
    wr32(0x80000304, 0);              /* osRomType: cartridge */
    wr32(0x80000308, 0xB0000000u);    /* osRomBase */
    wr32(0x8000030C, 0);              /* osResetType: cold boot */
    wr32(0x80000310, 0);              /* osCicId */
    wr32(0x80000314, 0);              /* osVersion */
    wr32(0x80000318, RDRAM_SIZE);     /* osMemSize (4 MiB, see rt.h) */
    LOGI(LOG_BOOT, "boot variables: osTvType NTSC, osMemSize %u KB", (unsigned)(RDRAM_SIZE / 1024));
    clear_ram(0x803106C0, 0x803106D0);
    clear_ram(0x80000400, BOOT_VRAM);
    uint64_t t = plat_time_us();
    uint32_t out = lz_decompress(BOOT_VRAM + BOOT_LZ_OFFSET, MAIN_VRAM);
    if (out != MAIN_LZ_SIZE) LOGE(LOG_BOOT, "main decompressed to 0x%X bytes, expected 0x%X", (unsigned)out, (unsigned)MAIN_LZ_SIZE);
    LOGI(LOG_BOOT, "main decompressed (0x%X bytes, %u ms), entering 0x%08X", (unsigned)out, (unsigned)((plat_time_us() - t) / 1000), (unsigned)MAIN_VRAM);
    ctx.r29 = A(0x803FF000);   /* sp as the stub leaves it */
    ctx.r4 = 0x116C0;          /* ROM offset of the segment table */
    perf_start();
    recomp_entrypoint(g_rdram, &ctx);
}

/* Called by the platform's main() once the screen and log folder are ready. */
void rt_main(const char* dir) {
    log_init(dir);
#ifndef MT_BUILD_ID
#define MT_BUILD_ID "dev"
#endif
    LOGI(LOG_BOOT, "Mario Tennis PSP runtime, build %s (%s %s)", MT_BUILD_ID, __DATE__, __TIME__);
    LOGI(LOG_BOOT, "mode: graphics on the %s, audio on the game's microcode in C (Media Engine on the PSP), %s",
#ifdef __psp__
         "GE",
#else
         "Mac's software renderer",
#endif
         plat_unpaced() ? "unpaced" : "paced to 60 Hz");
    plat_sysinfo();
    plat_writer_init();
    plat_me_init();
    plat_audio_init();
    /* RDRAM first: the ROM can fall back to reading from the Memory Stick, RDRAM cannot. */
    g_rdram = (uint8_t*)plat_alloc_big(RDRAM_SIZE + RDRAM_EXTRA, "N64 RAM");
    if (!g_rdram) rt_fatal("no memory for the N64 RAM (8 MiB)");
    if (!rom_load(dir)) rt_fatal("Mario Tennis (USA) ROM not found or not valid");
    plat_mem_log("after loading");
    LOGI(LOG_MEM, "RDRAM %u KB at %p, ROM %s", (unsigned)((RDRAM_SIZE + RDRAM_EXTRA) / 1024), (void*)g_rdram, g_rom ? "in memory" : "read from the Memory Stick");
    tlb_reset();
    overlays_init();
    eeprom_load(dir);
    plat_status(1, "Mario Tennis PSP - CPU test build");
    plat_status(2, "No picture or sound yet: measuring the game.");
    prof_start();
    plat_watchdog_start();
    sched_boot(boot);
}

void rt_fatal(const char* fmt, ...) {
    char msg[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    LOGE(LOG_ERR, "FATAL: %s", msg);
    perf_final("fatal error");
    log_close("fatal error");
    plat_wait_exit(msg);
}

void switch_error(const char* func, uint32_t vram, uint32_t jtbl) {
    LOGE(LOG_ERR, "switch_error in %s at 0x%08X (jump table 0x%08X)", func, (unsigned)vram, (unsigned)jtbl);
    rt_fatal("Jump table error in %s at 0x%08X", func, (unsigned)vram);
}

void do_break(uint32_t vram) {
    LOGE(LOG_ERR, "break instruction at 0x%08X", (unsigned)vram);
    rt_fatal("The game stopped on a break at 0x%08X", (unsigned)vram);
}

void recomp_syscall_handler(uint8_t* rdram, recomp_context* ctx, int32_t vram) {
    (void)rdram; (void)ctx;
    rt_fatal("syscall at 0x%08X", (unsigned)vram);
}

void pause_self(uint8_t* rdram) { (void)rdram; rt_fatal("pause_self"); }
void cop0_status_write(recomp_context* ctx, gpr value) { ctx->status_reg = (uint32_t)value; }
gpr cop0_status_read(recomp_context* ctx) { return (gpr)(int32_t)ctx->status_reg; }

/* Hooks from mt.us.toml. */
void mt_check_range(const char* what, uint32_t addr, uint32_t size, uint32_t ra) {
    if (addr < 0x80000000u || addr + size > 0x80000000u + RDRAM_SIZE || size > RDRAM_SIZE)
        LOG_N(20, LV_ERROR, LOG_MEM, "%s(0x%08X, 0x%X) from 0x%08X leaves RDRAM", what, (unsigned)addr, (unsigned)size, (unsigned)ra);
}
/* The renderer shows the 3D wider than the game's 4:3 view (the PSP's screen is 16:9): the game's
 * visibility test (func_800346A0, the hooks before 0x8003473C/0x8003475C) is widened to match, or
 * objects near the sides (the net post, the umpire) vanish while still on the screen. A constant,
 * the same on both PSPs (ad hoc lockstep). */
float mt_cull_x_scale(void) { return gfx_cull_x_scale(); }
uint32_t mt_wide_aspect_bits(uint32_t bits) { return bits; }  /* keep the game's 4:3 aspect */
