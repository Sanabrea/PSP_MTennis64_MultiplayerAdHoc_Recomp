/* Platform layer: the PSP (plat_psp.c) or a desktop test build (plat_host.c). */
#ifndef PLAT_H
#define PLAT_H

#include <stdint.h>

uint64_t plat_time_us(void);                 /* monotonic real time */
#ifdef MT_HOST
uint64_t plat_thread_cpu_us(void);           /* the calling thread's own CPU clock */
uint64_t plat_thread_instr(void);            /* instructions the calling thread ran: the PSP-speed simulation's
                                                measure of work (the same on any of the Mac's cores and clocks) */
#endif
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
int plat_flipper_start(void (*fn)(void*));
/* Media Engine: fn(arg) on the PSP's second CPU (arg..arg+size: the only memory it writes, in
 * 64-byte lines of its own); the main CPU itself when there is no Media Engine, and on the host. */
void plat_me_init(void);                     /* at boot, after the log */
void plat_me_start(void (*fn)(void*), void* arg, uint32_t size);
uint32_t plat_me_wait(void* arg, uint32_t size);   /* waits for it; then arg's lines are fresh; us waited */
int plat_me_poll(void* arg, uint32_t size);   /* 1 if done (then as after plat_me_wait), 0 if still running: never waits */
int plat_me_leaving(void);                 /* the EBOOT is ending: jobs are left as they are */
void plat_me_leave(void);                  /* Mac only (MT_EXIT_HOME): from now on as plat_me_leaving on the PSP's exit */
uint32_t plat_me_last_us(void);              /* the last job's time on the main CPU (0: it ran on the Media Engine) */
uint32_t plat_me_ticks_per_ms(void);         /* the Media Engine's CP0 Count per ms (0: unknown, or no ME) */
int plat_me_async(void);                     /* 1: jobs run beside the main CPU (0: in plat_me_start) */
const char* plat_me_name(void);              /* where jobs run, for the log */
/* Sound out: 16-bit stereo frames as the game's RAM holds them (one 32-bit word each, left in the
 * high half), at the rate the game gave the AI. */
void plat_audio_init(void);
void plat_audio_report(void);                /* the sound-out line of the PERF report */
void plat_audio_rate(uint32_t hz);
void plat_audio_push(const uint32_t* frames, uint32_t n);    /* PSP: the thread that puts finished frames on screen (0: started) */

/* Datagrams between PSPs (net.c). PSP: ad hoc PDP in one group (joining it takes a few seconds, on a
 * thread of its own); Mac: UDP on 127.0.0.1, MT_NET=0..3 says which of four test instances this is. */
int  plat_net_start(void);                   /* begin: 0, or -1 if there is no network */
int  plat_net_ready(uint8_t self[6]);        /* 1 ready (self: this PSP's address), 0 not yet, -1 failed, -2 the wireless switch is off */
int  plat_net_send(const uint8_t* to, const void* p, int n);   /* to NULL: everyone in the group */
int  plat_net_recv(uint8_t from[6], void* p, int cap);         /* one datagram, never waits: its size, 0 if none */
void plat_net_stop(void);                    /* leave the group */
void plat_net_seek(int on);                  /* looking for a host not heard yet: the PSP regroups when alone */
const char* plat_net_status(void);          /* the link, for the log: group state, radio errors */
uint32_t plat_net_stack_us(void);           /* CPU time of the system's network threads so far (PSP; 0 on the Mac) */
/* A block for a while (the start of a session), apart from the small C heap; freed after. */
void* plat_alloc_tmp(uint32_t size, const char* name);
void plat_free_tmp(void* p);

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
