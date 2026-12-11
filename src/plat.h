/* Platform layer: the PSP (plat_psp.c) or a desktop test build (plat_host.c). */
#ifndef PLAT_H
#define PLAT_H

#include <stdint.h>

uint64_t plat_time_us(void);                 /* monotonic real time */
void     plat_sleep_us(uint32_t us);

/* A baton is a binary semaphore. Each game thread owns one and runs only while holding it, so
 * exactly one game thread runs at a time (sched.c decides which). */
typedef struct plat_baton plat_baton;
plat_baton* plat_baton_new(const char* name);
void plat_baton_wait(plat_baton* b);
void plat_baton_post(plat_baton* b);
int  plat_thread_start(const char* name, void (*fn)(void*), void* arg, int stack_kb);

/* Background writer: drains the log and writes save files off the game threads (a Memory Stick
 * write blocks 100-300 ms on a real PSP). On the host it writes right away. */
void plat_writer_init(void);
void plat_writer_kick(void);
void plat_io_lock(void);                    /* one Memory Stick operation at a time (ROM reads, log, save); */
void plat_io_unlock(void);                  /* the exit path takes it so no operation is ever cut off */
void plat_writer_sync(void);                 /* write everything now (fatal errors, exit) */

const char* plat_dir(void);                  /* folder of the EBOOT (or of the host binary's data) */
const char* plat_eboot_path(void);           /* NULL on the host */
void plat_status(int line, const char* text);/* on-screen text line */
uint32_t plat_pad(int8_t* sx, int8_t* sy);   /* N64 buttons of controller 1 */
void plat_sysinfo(void);
void plat_sampler_start(void (*fn)(void*));    /* profiling: a thread above the game */
void plat_watchdog_start(void);              /* PSP: reports a frozen game or GE in log.txt, unsticks the GE */
int plat_flipper_start(void (*fn)(void*));    /* PSP: the thread that puts finished frames on screen (0: started) */

/* Read-only file with positional reads (the ROM). Callers hold plat_io_lock. */
typedef struct plat_file plat_file;
plat_file* plat_file_open(const char* path);
int  plat_file_read_at(plat_file* f, uint32_t off, void* buf, uint32_t n);   /* bytes read, <0 on error */
void plat_file_close(plat_file* f);
/* Large zeroed blocks (N64 RAM, ROM) straight from the system, not the C heap. NULL when it does not fit. */
void* plat_alloc_big(uint32_t size, const char* name);
void plat_mem_log(const char* when);           /* free memory, for the log */                     /* platform lines for the log header */
int  plat_unpaced(void);                     /* run as fast as possible (host tests) */
void plat_wait_exit(const char* msg) __attribute__((noreturn)); /* show msg, wait for a button, quit */
void plat_exit(int code) __attribute__((noreturn));

#endif
