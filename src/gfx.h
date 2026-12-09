/* Graphics: the game's F3DEX2 display lists drawn by the PSP's GE (gfx.c, gfx_gu.c; gfx_sw.c on the Mac). */
#ifndef GFX_H
#define GFX_H

#include <stdint.h>

void gfx_run_task(uint32_t task);     /* an M_GFXTASK given to osSpTaskStartGo */
void gfx_report(void);                /* PERF window line: what the renderer did and cost */
int  gfx_active(void);                /* the screen belongs to the renderer (no debug text) */

#endif
