/* Sound out: the game's samples (game time) stretched to real time without changing their pitch. */
#ifndef AOUT_H
#define AOUT_H
#include <stdint.h>

void aout_push(const uint32_t* frames, uint32_t n);   /* game thread: frames as in the game's RAM (L high) */
void aout_pull(int16_t* out, uint32_t n);             /* sound thread: n stereo frames, real time, 32 kHz */
void aout_report(void);                               /* the "sound out" line of the PERF report */

#endif
