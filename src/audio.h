/* Audio tasks and the AI (src/audio.c). */
#ifndef AUDIO_H
#define AUDIO_H
#include <stdint.h>
int audio_task(uint32_t task);           /* an M_AUDTASK started: 1 when it runs */
void audio_report(void);                 /* the audio lines of the PERF report */
void audio_sync(void);                   /* every task's writes in the RAM now (before a RAM hash) */
void audio_set_freq(uint32_t hz);
void audio_ai_buffer(uint32_t vaddr, uint32_t len);
void audio_ai_early(void);               /* AI buffers whose audio tasks are done: to the speaker now */
#endif
