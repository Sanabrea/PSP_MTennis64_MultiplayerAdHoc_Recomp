/* Graphics: the game's F3DEX2 display lists drawn by the PSP's GE (gfx.c, gfx_gu.c; gfx_sw.c on the Mac). */
#ifndef GFX_H
#define GFX_H

#include <stdint.h>

void gfx_run_task(uint32_t task);     /* an M_GFXTASK given to osSpTaskStartGo */
void gfx_report(void);                /* PERF window line: what the renderer did and cost */
void gfx_note_dma(uint32_t addr, uint32_t bytes);   /* the game thread DMA'd from the cartridge into RAM */
int  gfx_active(void);                /* the screen belongs to the renderer (no debug text) */
void gfx_where(char* buf, int n);     /* what the renderer is doing now (the watchdog: another thread) */
float gfx_cull_x_scale(void);         /* the game's horizontal visibility factor times this: its 4:3 test widened to what is shown */
/* A notice over the picture on screen while the game is stopped (net.c): img is w x h pixels of
 * 0xAARRGGBB in the N64 picture's scale, drawn centered as the game's own picture is scaled. */
void gfx_notice(const uint32_t* img, int w, int h);
void gfx_notice_off(void);            /* the picture as the game left it */

/* What the renderer is doing (one store per change), sampled every millisecond by the profiling
 * build's sampler (prof.c) to split the renderer's time in the log. */
enum { GPH_NONE, GPH_DL, GPH_VTX, GPH_MTX, GPH_TRI, GPH_RECT, GPH_STATE, GPH_TEX, GPH_DECODE, GPH_TMEM,
       GPH_GE, GPH_END, GPH_COLOR, GPH_HASH, GPH_OFF, GPH_SKIP, GPH_CIMG, GPH_TASK, GPH_N };
extern volatile uint8_t g_gfx_phase;
extern uint32_t g_gfx_phase_samples[GPH_N];

#endif
