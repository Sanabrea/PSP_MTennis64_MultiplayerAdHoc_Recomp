/* Mario Tennis PSP runtime: shared declarations.
 *
 * The recompiled game (RecompiledFuncs/funcs_N.c) runs on an emulated RDRAM (4 MiB here, see below). N64Recomp stores it
 * as little-endian 32-bit words, so byte address a lives at g_rdram[a ^ 3] (MEM_B in recomp.h)
 * and aligned words can be copied as is. The ROM is kept in the same layout (rom.c). */
#ifndef RT_H
#define RT_H

#include <stdint.h>
#include <stddef.h>
#include "recomp.h"
#include "log.h"
#include "plat.h"

/* N64 RAM the game sees. Mario Tennis is a 4 MiB game (no Expansion Pak): in 2 minutes of boot,
 * title, demo and menus it touched nothing above 0x340000 with 8 MiB. 4 MiB lets the port fit a
 * PSP without the extended memory (the first PSP-3000 test had 8.4 MB free). MT_RDRAM_KB=8192 for 8 MiB. */
#ifndef MT_RDRAM_KB
#define MT_RDRAM_KB  4096
#endif
#define RDRAM_SIZE   ((uint32_t)MT_RDRAM_KB * 1024u)
#define RDRAM_EXTRA  0x10000u             /* past it: TLB trash page, cartridge handle */
#define TRASH_PHYS   RDRAM_SIZE           /* unmapped TLB accesses land here (tlb.c) */
#define CART_HANDLE  (0x80000000u + RDRAM_SIZE + 0x2000u)   /* OSPiHandle returned by osCartRomInit */

extern uint8_t* g_rdram;

static inline gpr A(uint32_t a) { return (gpr)(int32_t)a; }
static inline uint32_t rd32(uint32_t a) { uint8_t* rdram = g_rdram; return (uint32_t)MEM_W(0, A(a)); }
static inline void wr32(uint32_t a, uint32_t v) { uint8_t* rdram = g_rdram; MEM_W(0, A(a)) = (int32_t)v; }
static inline uint16_t rd16(uint32_t a) { uint8_t* rdram = g_rdram; return (uint16_t)MEM_HU(0, A(a)); }
static inline void wr16(uint32_t a, uint16_t v) { uint8_t* rdram = g_rdram; MEM_H(0, A(a)) = (int16_t)v; }
static inline uint8_t rd8(uint32_t a) { uint8_t* rdram = g_rdram; return (uint8_t)MEM_BU(0, A(a)); }
static inline void wr8(uint32_t a, uint8_t v) { uint8_t* rdram = g_rdram; MEM_B(0, A(a)) = (int8_t)v; }
static inline void ret32(recomp_context* ctx, int32_t v) { ctx->r2 = (gpr)v; }
/* Stack argument n (0-based, the 5th argument and on) of a libultra call. */
static inline uint32_t stack_arg(recomp_context* ctx, int n) { return rd32((uint32_t)ctx->r29 + 0x10 + 4 * n); }

void rt_fatal(const char* fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));

/* rom.c */
extern uint8_t* g_rom;          /* word-swapped like RDRAM */
extern uint32_t g_rom_size;
int  rom_load(const char* dir);
void rom_to_rdram(uint32_t vaddr, uint32_t rom_off, uint32_t len);
void rom_close(void);                     /* exit path, with plat_io_lock held */
int  rom_psar_entry(const char* tag, uint32_t* off, uint32_t* size);   /* in this EBOOT.PBP */

/* overlays.c */
void overlays_init(void);
void overlays_activate(uint32_t vrom, uint32_t ram, uint32_t size);
int  overlays_count_funcs(void);

/* tlb.c */
void tlb_reset(void);

/* sched.c: threads, message queues, events, emulated time */
#define OS_EVENT_SP 4
#define OS_EVENT_SI 5
#define OS_EVENT_AI 6
#define OS_EVENT_VI 7
#define OS_EVENT_PI 8
#define OS_EVENT_DP 9
#define OS_NUM_EVENTS 15
#define COUNT_HZ  46875000u               /* COP0 Count rate */
#define VI_PERIOD (COUNT_HZ / 60)          /* NTSC retrace */
extern uint64_t g_now;                    /* emulated time, Count ticks */
extern uint32_t g_vi_count;
extern uint32_t g_vi_mode;          /* last osViSetMode (OSViMode address), 0 before */
extern float g_vi_xscale, g_vi_yscale; /* osViSetXScale / osViSetYScale, 1 before */
int vi_is_screen(uint32_t addr, uint32_t bytes);   /* os.c: an image osViSwapBuffer showed (1), not (0), no swap yet (-1) */
int vi_screens(void);                              /* os.c: how many different images osViSwapBuffer showed (up to 4) */
uint32_t vi_shown_fb(void);                         /* address of the last osViSwapBuffer (physical) */
extern uint32_t g_stop_vi;
void sched_boot(void (*boot)(void));      /* runs boot() as the pre-thread boot context */
void sched_preempt(void);                 /* reschedule from the running game thread */
void irq_send(uint32_t mq, uint32_t msg); /* interrupt-style, non-blocking send */
void irq_later(uint32_t mq, uint32_t msg);/* delivered when every game thread is idle (RSP done) */
void event_raise(int ev);                 /* send the message registered with osSetEventMesg */
void event_raise_later(int ev);
int  event_registered(int ev);
int  sched_current_id(void);
int64_t sched_late_us(void);              /* how late the last VI was given to the game (0: on time, or not paced) */
uint64_t sched_vi_time_us(uint32_t vi);   /* the real time VI vi is due at the game's speed (0: not paced) */
void sched_dump_threads(int level);

/* prof.c (profiling builds: make psp-prof / host-prof) */
void prof_start(void);
void prof_write(void);                    /* exit path, with plat_io_lock held */
extern volatile int g_prof_tid, g_prof_sleeping;

/* trace.c (trace builds: make host-trace / psp-trace) */
void trace_dump(int thread_id, int level);

/* os.c */
void vi_on_retrace(void);
void eeprom_load(const char* dir);
void eeprom_flush(void);                  /* takes plat_io_lock */
void eeprom_flush_locked(void);           /* caller holds it */
void input_poll(void);

/* perf.c */
typedef struct {
    uint64_t switches, spins, xlat_slow, irq_dropped, excl_us, gfx_us;
    uint64_t dma_count, dma_bytes, dma_us;
    uint64_t loads, load_us, code_loads;
    uint64_t gfx_tasks, audio_tasks, other_tasks, swaps, ai_bytes;
    uint64_t audio_run, audio_us, audio_write_bytes;   /* audio tasks run (audio.c), their time, bytes they wrote */
    uint64_t sleep_us, late_vis, gave_up, gave_up_us;   /* gave_up: times the game was so late its lost time was let go */
    uint64_t eep_reads, eep_writes;
    uint64_t rom_hits, rom_misses, rom_miss_us;   /* ROM cache (when the ROM is not kept in memory) */
} Perf;
extern Perf g_perf;
void perf_start(void);
void perf_gfx_task(void);
uint64_t perf_vi(void);                  /* returns the time it spent (not game CPU time) */
extern uint32_t mt_xlat_count;
extern uint32_t mt_past_ram;                   /* game accesses past its RAM (tlb.c) */
void perf_final(const char* why);
void perf_thread_cpu(int id, uint64_t us);
uint64_t perf_cpu_except(int a, int b);
#ifdef MT_HOST
void perf_thread_tcpu(int id, uint64_t us);
uint64_t perf_tcpu_except(int a, int b);
void sched_not_game(uint64_t instr);   /* the current thread's instructions priced apart (the simulation's own waits, audio sending): not the game's work */
#endif

#endif
