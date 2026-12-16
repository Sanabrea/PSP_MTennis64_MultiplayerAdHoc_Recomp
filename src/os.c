/* The rest of libultra: PI (cartridge DMA), VI (video), SP (RSP tasks), AI (audio), SI
 * (controllers), EEPROM, caches and interrupts. Graphics tasks go to gfx.c, audio tasks to audio.c. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "rt.h"
#include "net.h"
#include "lobby.h"
#include "snap.h"
#include "gfx.h"
#include "audio.h"

#define ARG(n) ((uint32_t)ctx->r##n)

/* ---- misc ---- */

void osInitialize_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; LOGI(LOG_OS, "osInitialize"); }
void osCreatePiManager_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOGI(LOG_OS, "osCreatePiManager(pri %d)", (int)ctx->r4); }
void osCreateViManager_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOGI(LOG_OS, "osCreateViManager(pri %d)", (int)ctx->r4); }
void osWritebackDCache_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; }
void osWritebackDCacheAll_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; }
void osInvalDCache_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; }
void osInvalICache_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; }

static uint32_t int_mask = 0x3FFFFF;
void osSetIntMask_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; uint32_t old = int_mask; int_mask = ARG(4); ret32(ctx, (int32_t)old); }
void __osDisableInt_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 1); }
void __osRestoreInt_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; }

/* Controller Pak / Rumble Pak / Transfer Pak: none plugged in (PFS_ERR_NOPACK). */
void __osContRamRead_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 1); }
void __osContRamWrite_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 1); }
void __osPfsGetStatus_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 1); }
void osMotorInit_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOG_N(4, LV_INFO, LOG_SI, "osMotorInit: no Rumble Pak"); ret32(ctx, 1); }
void __osMotorAccess_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 1); }
void func_80049950(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 1); }  /* Transfer Pak entry */

/* ---- PI ---- */

void osCartRomInit_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    for (int i = 0; i < 0x74; i += 4) wr32(CART_HANDLE + i, 0);
    wr32(CART_HANDLE + 0x0C, 0xB0000000u);           /* baseAddress */
    LOGI(LOG_PI, "osCartRomInit -> handle 0x%08X", (unsigned)CART_HANDLE);
    ret32(ctx, (int32_t)CART_HANDLE);
}

/* osEPiStartDma(handle, OSIoMesg* mb, direction). OSIoMesg: hdr {u16 type, u8 pri, u8 status,
 * OSMesgQueue* retQueue}, dramAddr 0x08, devAddr 0x0C, size 0x10. */
void osEPiStartDma_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t handle = ARG(4), mb = ARG(5), dir = ARG(6);
    uint32_t dram = rd32(mb + 0x08), dev = rd32(mb + 0x0C), size = rd32(mb + 0x10), retq = rd32(mb + 0x04);
    uint32_t base = handle ? rd32(handle + 0x0C) : 0xB0000000u;
    uint32_t rom = (base + dev) & 0x0FFFFFFFu;
    if (dir != 0) {
        LOG_N(5, LV_WARN, LOG_PI, "PI write to the cartridge ignored (dev 0x%08X)", (unsigned)dev);
    } else {
        uint64_t t = plat_time_us();
        rom_to_rdram(dram, rom, size);
        gfx_note_dma(dram, size);
        g_perf.dma_us += plat_time_us() - t;
        g_perf.dma_count++;
        g_perf.dma_bytes += size;
        LOG_N(60, LV_INFO, LOG_PI, "DMA rom 0x%08X -> 0x%08X, 0x%X bytes", (unsigned)rom, (unsigned)dram, (unsigned)size);
    }
    irq_send(retq, mb);
    ret32(ctx, 0);
    sched_preempt();
}

/* ---- VI ---- */

static uint32_t vi_mq, vi_msg, vi_retrace = 1, fb_cur, fb_next;
static uint32_t fb_seen[4];                 /* the last different addresses given to osViSwapBuffer (physical) */

/* gfx.c: is [addr, addr + bytes) an image the game shows on the TV? Before the first swap, unknown (-1). */
int vi_is_screen(uint32_t addr, uint32_t bytes) {
    if (!fb_seen[0]) return -1;
    for (int i = 0; i < 4; i++)
        if (fb_seen[i] && fb_seen[i] >= addr && fb_seen[i] < addr + bytes) return 1;
    return 0;
}
uint32_t vi_shown_fb(void) { return fb_next & 0x1FFFFFFFu; }
int vi_screens(void) { int n = 0; for (int i = 0; i < 4; i++) n += fb_seen[i] != 0; return n; }

static int eep_pending, eep_hold;
void os_eeprom_hold(void) { eep_hold = 1; LOGI(LOG_SAVE, "ad hoc: this PSP plays the host's save; eeprom.bin is not written until the game is restarted"); }
static uint32_t eep_last_write_vi;
extern volatile int g_eep_dirty;

void vi_on_retrace(void) {
    fb_cur = fb_next;
    /* The game writes its save in bursts of 8-byte blocks (119 at the first boot): one file write
     * per burst, 0.5 s after the last block, done by the writer thread. */
    if (eep_pending && g_vi_count - eep_last_write_vi >= 30) {
        eep_pending = 0;
        if (!eep_hold) {
            g_eep_dirty = 1;
            plat_writer_kick();
        }
    }
    if (vi_mq && g_vi_count % (vi_retrace ? vi_retrace : 1) == 0) irq_send(vi_mq, vi_msg);
    event_raise(OS_EVENT_VI);
    if ((g_vi_count & 1) == 0) input_poll();
}

void osViSetEvent_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    vi_mq = ARG(4); vi_msg = ARG(5); vi_retrace = ARG(6);
    LOGI(LOG_VI, "osViSetEvent(queue 0x%08X, msg 0x%08X, every %u retraces)", (unsigned)vi_mq, (unsigned)vi_msg, (unsigned)vi_retrace);
}
uint32_t g_vi_mode;
void osViSetMode_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t m = ARG(4);
    g_vi_mode = m;
    /* OSViMode: comRegs at 4 (width +8, hStart +0x1C, xScale +0x20), field 1 regs at 0x28 (yScale +0x2C, vStart +0x30) */
    LOG_N(8, LV_INFO, LOG_VI, "osViSetMode(0x%08X: type %u, width %u, hStart %08X, xScale %08X, yScale %08X, vStart %08X)",
          (unsigned)m, (unsigned)rd8(m), (unsigned)rd32(m + 0x08), (unsigned)rd32(m + 0x1C), (unsigned)rd32(m + 0x20),
          (unsigned)rd32(m + 0x2C), (unsigned)rd32(m + 0x30));
}
void osViBlack_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOG_N(8, LV_INFO, LOG_VI, "osViBlack(%u)", (unsigned)(ARG(4) & 0xFF)); }
void osViSetSpecialFeatures_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOG_N(8, LV_INFO, LOG_VI, "osViSetSpecialFeatures(0x%X)", (unsigned)ARG(4)); }
float g_vi_xscale = 1.0f, g_vi_yscale = 1.0f;    /* osViSetXScale / osViSetYScale (gfx.c: the picture's shape) */
void osViSetXScale_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    g_vi_xscale = ctx->f12.fl;
    LOG_N(8, LV_INFO, LOG_VI, "osViSetXScale(%.3f)", (double)g_vi_xscale);
}
void osViSetYScale_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    g_vi_yscale = ctx->f12.fl;
    LOG_N(8, LV_INFO, LOG_VI, "osViSetYScale(%.3f)", (double)g_vi_yscale);
}
void osViSwapBuffer_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    fb_next = ARG(4);
    uint32_t pa = fb_next & 0x1FFFFFFFu;
    if (fb_seen[0] != pa && fb_seen[1] != pa && fb_seen[2] != pa && fb_seen[3] != pa) {
        memmove(fb_seen + 1, fb_seen, 3 * sizeof(fb_seen[0]));
        fb_seen[0] = pa;
    }
    g_perf.swaps++;
    LOG_N(10, LV_INFO, LOG_VI, "osViSwapBuffer(0x%08X)", (unsigned)fb_next);
}
void osViGetCurrentFramebuffer_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, (int32_t)fb_cur); }
void osViGetNextFramebuffer_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, (int32_t)fb_next); }

/* ---- SP (RSP tasks). OSTask: type 0x00, flags 0x04, ..., data_ptr 0x30, data_size 0x34 ---- */

void osSpTaskLoad_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; }
void osSpTaskYield_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; (void)ctx; }
void osSpTaskYielded_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 0); }
void __osSpSetPc_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 0); }

void osSpTaskStartGo_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t task = ARG(4), type = rd32(task);
    if (type == 1) {                    /* M_GFXTASK: drawn by gfx.c (never writes game RAM) */
        g_perf.gfx_tasks++;
        perf_gfx_task();
        uint64_t g0 = plat_time_us();
        gfx_run_task(task);
        g_perf.gfx_us += plat_time_us() - g0;
        g_perf.excl_us += plat_time_us() - g0;     /* the game's CPU time stays comparable with older builds */
        LOG_N(5, LV_INFO, LOG_SP, "graphics task 0x%08X (display list 0x%08X, 0x%X bytes)", (unsigned)task, (unsigned)rd32(task + 0x30), (unsigned)rd32(task + 0x34));
        event_raise_later(OS_EVENT_SP);
        event_raise_later(OS_EVENT_DP);
    } else if (type == 2) {             /* M_AUDTASK: the Media Engine will run these */
        g_perf.audio_tasks++;
        LOG_N(5, LV_INFO, LOG_SP, "audio task 0x%08X (command list 0x%08X, 0x%X bytes)", (unsigned)task, (unsigned)rd32(task + 0x30), (unsigned)rd32(task + 0x34));
        audio_task(task);
        event_raise_later(OS_EVENT_SP);
    } else {
        g_perf.other_tasks++;
        LOG_N(10, LV_WARN, LOG_SP, "RSP task type %u at 0x%08X ignored", (unsigned)type, (unsigned)task);
        event_raise_later(OS_EVENT_SP);
    }
}

/* Graphics-task hooks from mt.us.toml (upstream display-list fix-ups and dumps): not used yet. */
void mt_fixup_gfx_task(uint8_t* rdram, uint32_t task) { (void)rdram; (void)task; }
void mt_dump_gfx_task(uint8_t* rdram, uint32_t task) { (void)rdram; (void)task; }

/* ---- AI ----
 * The console's audio interface in emulated time (g_now, the same on every machine): a FIFO of two
 * buffers played at the DAC's rate. The game's audio thread waits while osAiGetStatus says the
 * FIFO is full and sizes each buffer from osAiGetLength (what is left of the one playing). With 0
 * for both (until 2026-12-11) it always made its largest buffer: 33,116 samples a second, 3.5% more
 * than the console plays. The PSP's speaker gets the sound through aout.c, in real time. */
#define VI_CLOCK_NTSC 48681812u
static uint32_t ai_dacrate = 1521;                 /* 32006 Hz */
static uint32_t ai_len[2];
static int ai_n;
static uint64_t ai_start;                          /* g_now when the buffer in front began to play */
static uint64_t ai_counts(uint32_t bytes) { return (uint64_t)(bytes / 4) * COUNT_HZ * ai_dacrate / VI_CLOCK_NTSC; }
static void ai_update(void) {
    while (ai_n) {
        uint64_t end = ai_start + ai_counts(ai_len[0]);
        if (g_now < end) break;
        ai_start = end;
        ai_len[0] = ai_len[1]; ai_len[1] = 0; ai_n--;
    }
}
/* As libultra: the DAC divides the VI clock, and the rate it really plays at is returned. */
void osAiSetFrequency_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t f = ARG(4);
    uint32_t d = f ? (uint32_t)(((uint64_t)VI_CLOCK_NTSC * 2 / f + 1) / 2) : 0;
    if (d < 132) { LOGW(LOG_AI, "osAiSetFrequency(%u Hz): out of range", (unsigned)f); ret32(ctx, -1); return; }
    ai_dacrate = d;
    LOGI(LOG_AI, "osAiSetFrequency(%u Hz): plays at %u Hz", (unsigned)f, (unsigned)(VI_CLOCK_NTSC / d));
    audio_set_freq(VI_CLOCK_NTSC / d);
    ret32(ctx, (int32_t)(VI_CLOCK_NTSC / d));
}
void osAiSetNextBuffer_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ai_update();
    if (ai_n == 2) {                                /* libultra: busy, not queued (the console drops it) */
        LOG_N(5, LV_WARN, LOG_AI, "osAiSetNextBuffer(0x%08X, %u bytes) while the FIFO is full: not played, as on the console", (unsigned)ARG(4), (unsigned)ARG(5));
        ret32(ctx, -1);
        return;
    }
    if (!ai_n) ai_start = g_now;
    ai_len[ai_n++] = ARG(5);
    g_perf.ai_bytes += ARG(5);
    LOG_N(3, LV_INFO, LOG_AI, "osAiSetNextBuffer(0x%08X, %u bytes)", (unsigned)ARG(4), (unsigned)ARG(5));
    audio_ai_buffer(ARG(4), ARG(5));
    ret32(ctx, 0);
}
void osAiGetLength_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ai_update();
    uint32_t left = 0;
    if (ai_n) {
        uint64_t played = (g_now - ai_start) * VI_CLOCK_NTSC / ((uint64_t)COUNT_HZ * ai_dacrate) * 4;
        left = played < ai_len[0] ? (ai_len[0] - (uint32_t)played) & ~7u : 0;
    }
    ret32(ctx, (int32_t)left);
}
void osAiGetStatus_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ai_update();
    ret32(ctx, (int32_t)((ai_n == 2 ? 0x80000000u : 0) | (ai_n ? 0x40000000u : 0)));
}

/* ---- SI: controllers. OSContStatus {u16 type, u8 status, u8 errno}, OSContPad {u16 button,
 * s8 stick_x, s8 stick_y, u8 errno} (6 bytes). Controller 1 is this PSP. All four are plugged in
 * from boot, as on an N64 with four controllers: the game counts them once at boot, and its main
 * menu then takes 2, 3 or 4 players (with 1 it says "Not enough Controllers"); pressing A there
 * opens the ad hoc window, and in a session controller 2 is the other PSP. The others stay idle,
 * as an unused controller does (1-player play is the same: the pictures and the sound of every
 * Mac check scene did not change, 2026-12-14). ---- */

#define MAXCONT 4
#define CONT_NO_RESPONSE 8
static int n_connected = MAXCONT;
static uint16_t pad_buttons[MAXCONT];
static int8_t pad_x[MAXCONT], pad_y[MAXCONT];

void input_poll(void) {
    if (net_pads(pad_buttons, pad_x, pad_y)) return;   /* ad hoc: every PSP's controller for this poll */
    uint16_t old = pad_buttons[0];
    pad_buttons[0] = (uint16_t)plat_pad(&pad_x[0], &pad_y[0]);
    pad_buttons[0] = lobby_pad(pad_buttons[0], &pad_x[0], &pad_y[0]);   /* nothing while the ad hoc window is open */
    if (pad_buttons[0] != old) LOG_N(40, LV_INFO, LOG_INPUT, "controller 1 buttons %04X", (unsigned)pad_buttons[0]);
#ifdef MT_HOST
    if (n_connected > 1) { extern uint32_t plat_pad2(int8_t*, int8_t*); pad_buttons[1] = (uint16_t)plat_pad2(&pad_x[1], &pad_y[1]); }
#endif
}

static void write_status(uint32_t st) {
    for (int i = 0; i < MAXCONT; i++) {
        int on = i < n_connected;
        wr16(st + 4 * i, on ? 0x0005 : 0);
        wr8(st + 4 * i + 2, 0);
        wr8(st + 4 * i + 3, on ? 0 : CONT_NO_RESPONSE);
    }
}

void os_session_pads(int n);

void osContInit_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
#ifdef MT_HOST
    if (getenv("MT_PADS")) os_session_pads(atoi(getenv("MT_PADS")));   /* test: controllers plugged in at boot */
#endif
    wr8(ARG(5), (uint8_t)((1u << n_connected) - 1));
    write_status(ARG(6));
    LOGI(LOG_SI, "osContInit(queue 0x%08X): %d controller(s)", (unsigned)ARG(4), n_connected);
    ret32(ctx, 0);
}

/* libultra raises the SI interrupt when the transfer ends; games wait for it on the queue they
 * registered with osSetEventMesg(OS_EVENT_SI) (normally the same one passed here). */
static void si_done(uint32_t mq) {
    if (event_registered(OS_EVENT_SI)) event_raise(OS_EVENT_SI);
    else irq_send(mq, 0);
    sched_preempt();
}

void osContStartQuery_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOG_N(20, LV_INFO, LOG_SI, "osContStartQuery"); ret32(ctx, 0); si_done(ARG(4)); }
void osContGetQuery_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOG_N(20, LV_INFO, LOG_SI, "osContGetQuery (%d controllers)", n_connected); write_status(ARG(4)); }
void osContStartReadData_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; ret32(ctx, 0); si_done(ARG(4)); }
void osContGetReadData_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t p = ARG(4);
    for (int i = 0; i < MAXCONT; i++, p += 6) {
        int on = i < n_connected;
        wr16(p, on ? pad_buttons[i] : 0);
        wr8(p + 2, on ? (uint8_t)pad_x[i] : 0);
        wr8(p + 3, on ? (uint8_t)pad_y[i] : 0);
        wr8(p + 4, on ? 0 : CONT_NO_RESPONSE);
    }
}

/* ---- EEPROM 16 Kbit, saved as eeprom.bin next to the EBOOT ---- */

#define EEP_SIZE 2048
static uint8_t eep[EEP_SIZE];
static char eep_path[256];
volatile int g_eep_dirty;               /* the writer thread saves when set */

void eeprom_load(const char* dir) {
    snprintf(eep_path, sizeof(eep_path), "%s/eeprom.bin", dir);
    memset(eep, 0xFF, sizeof(eep));
    FILE* f = fopen(eep_path, "rb");
    if (f) {
        size_t n = fread(eep, 1, EEP_SIZE, f);
        fclose(f);
        LOGI(LOG_EEP, "loaded %s (%u bytes)", eep_path, (unsigned)n);
    } else {
        LOGI(LOG_EEP, "no %s yet: blank EEPROM", eep_path);
    }
}

/* Writer thread (plat_writer_*): save a copy if the game changed it. */
void eeprom_flush_locked(void) {
    static uint8_t copy[EEP_SIZE];
    if (!g_eep_dirty) return;
    g_eep_dirty = 0;
    memcpy(copy, eep, EEP_SIZE);
    uint64_t t = plat_time_us();
    FILE* f = fopen(eep_path, "wb");
    size_t n = 0;
    if (f) { n = fwrite(copy, 1, EEP_SIZE, f); fclose(f); }
    if (!f || n != EEP_SIZE) { LOGE(LOG_SAVE, "cannot write %s (%u of %u bytes)", eep_path, (unsigned)n, (unsigned)EEP_SIZE); return; }
    LOGI(LOG_SAVE, "saved %s (%u bytes, %u ms)", eep_path, (unsigned)n, (unsigned)((plat_time_us() - t) / 1000));
}

void eeprom_flush(void) {
    if (!g_eep_dirty) return;
    plat_io_lock();
    eeprom_flush_locked();
    plat_io_unlock();
}

void osEepromProbe_recomp(uint8_t* rdram, recomp_context* ctx) { (void)rdram; LOGI(LOG_EEP, "osEepromProbe: 16K"); ret32(ctx, 2); }

static int eep_range(uint32_t block, uint32_t n) { return block * 8 + n <= EEP_SIZE; }

void osEepromLongRead_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t block = ARG(5) & 0xFF, buf = ARG(6), n = ARG(7);
    if (!eep_range(block, n)) { LOGE(LOG_EEP, "read past the end: block %u, %u bytes", (unsigned)block, (unsigned)n); ret32(ctx, -1); return; }
    for (uint32_t i = 0; i < n; i++) wr8(buf + i, eep[block * 8 + i]);
    g_perf.eep_reads++;
    LOG_N(20, LV_INFO, LOG_EEP, "read block %u, %u bytes", (unsigned)block, (unsigned)n);
    ret32(ctx, 0);
}

void osEepromLongWrite_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t block = ARG(5) & 0xFF, buf = ARG(6), n = ARG(7);
    if (!eep_range(block, n)) { LOGE(LOG_EEP, "write past the end: block %u, %u bytes", (unsigned)block, (unsigned)n); ret32(ctx, -1); return; }
    for (uint32_t i = 0; i < n; i++) eep[block * 8 + i] = rd8(buf + i);
    g_perf.eep_writes++;
    eep_last_write_vi = g_vi_count;
    eep_pending = 1;                    /* saved by vi_on_retrace once the game stops writing */
    LOG_N(40, LV_INFO, LOG_EEP, "write block %u, %u bytes", (unsigned)block, (unsigned)n);
    ret32(ctx, 0);
}

/* ---- reachable only through function pointers (listed in the section table) ---- */

static uint32_t csr = 0x01000800;
void __osSetFpcCsr_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t old = csr;
    csr = ARG(4);
    LOG_N(5, LV_INFO, LOG_OS, "__osSetFpcCsr(0x%08X)", (unsigned)csr);
    ret32(ctx, (int32_t)old);
}

void osEPiRawStartDma_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    /* (handle, direction, devAddr, dramAddr, size): copy at once, no completion message. */
    uint32_t handle = ARG(4), dir = ARG(5), dev = ARG(6), dram = ARG(7), size = stack_arg(ctx, 0);
    uint32_t base = handle ? rd32(handle + 0x0C) : 0xB0000000u;
    if (dir == 0) rom_to_rdram(dram, (base + dev) & 0x0FFFFFFFu, size);
    LOG_N(10, LV_INFO, LOG_PI, "raw DMA rom 0x%08X -> 0x%08X, 0x%X bytes", (unsigned)((base + dev) & 0x0FFFFFFFu), (unsigned)dram, (unsigned)size);
    ret32(ctx, 0);
}

void osEepromRead_recomp(uint8_t* rdram, recomp_context* ctx) { ctx->r7 = 8; osEepromLongRead_recomp(rdram, ctx); }
void osEepromWrite_recomp(uint8_t* rdram, recomp_context* ctx) { ctx->r7 = 8; osEepromLongWrite_recomp(rdram, ctx); }

void osGetTime_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ctx->r2 = A((uint32_t)(g_now >> 32));
    ctx->r3 = A((uint32_t)g_now);
}

/* ---- the state for an ad hoc session's start (snap.c) ---- */

void os_ser(Ser* s) {
    SER(s, int_mask); SER(s, vi_mq); SER(s, vi_msg); SER(s, vi_retrace); SER(s, fb_cur); SER(s, fb_next); SER(s, fb_seen);
    SER(s, g_vi_mode); SER(s, g_vi_xscale); SER(s, g_vi_yscale);
    SER(s, ai_dacrate); SER(s, ai_len); SER(s, ai_n); SER(s, ai_start);
    SER(s, n_connected); SER(s, pad_buttons); SER(s, pad_x); SER(s, pad_y);
    SER(s, csr);
    SER(s, eep);                        /* the host's save: what the game reads in the session */
}

/* How many controllers the game sees (a session: one per PSP). */
/* Mac tests: MT_PADS=n controllers at boot (1: as before 2026-12-14). */
void os_session_pads(int n) { n_connected = n < 1 ? 1 : n > MAXCONT ? MAXCONT : n; }

/* include/recomp.h DDIV / DDIVU: a 64-bit division by zero in the game (the N64's results are used). */
void mt_div0(uint32_t kind) {
    static uint32_t n;
    n++;
    LOG_N(20, LV_INFO, LOG_OS, "the game divided by zero (64-bit %s, call %u) at VI %u: the N64's result (on the PSP this stopped the game before)",
          kind == 1 ? "signed" : "unsigned", (unsigned)n, (unsigned)g_vi_count);
}
#ifdef MT_DIVCHK
void mt_fdiv0(const char* fn, int line, double a) {
    static struct { const char* fn; int line; unsigned n; } seen[64];
    static unsigned ns;
    unsigned i = 0;
    while (i < ns && !(seen[i].fn == fn && seen[i].line == line)) i++;
    if (i == ns) { if (ns == 64) return; seen[ns].fn = fn; seen[ns].line = line; ns++; }
    if (++seen[i].n > 12) return;
    LOGW(LOG_OS, "FDIV0 %s line %d divides %g by zero at VI %u (thread T%d, %u times here)", fn, line, a, (unsigned)g_vi_count, sched_current_id(), seen[i].n);
}
#endif
