/* libultra threads, message queues, events and emulated time.
 *
 * Exactly one game thread runs at a time, chosen like libultra does: the highest-priority runnable
 * thread, preempting at message sends. Each game thread is a real PSP thread holding a baton.
 * Time is emulated, not real: when every game thread waits, pending RSP completions are delivered,
 * then the clock jumps to the next event (VI retrace every 1/60 s, or a timer). The game therefore
 * advances only on emulated events, the same way on every PSP -- what ad hoc lockstep needs.
 * Real time is only used to pace VI retraces to 60 Hz and to measure (perf.c). */
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "audio.h"
#include "snap.h"
#include "net.h"

enum { ST_STOPPED = 1, ST_RUNNABLE = 2, ST_RUNNING = 4, ST_WAITING = 8, ST_DEAD = 0x10 };
enum { WAIT_NONE, WAIT_RECV, WAIT_SEND };
#define MAX_THREADS 32
/* Each game thread's own stack (and the boot thread's). 256 KB each was ~2 MB of the PSP's memory
 * (log d56afa4e: 2847 KB free while playing, short of the 4 MB kept for ad hoc). Measured
 * 2026-12-14: on the Mac (MT_STACKS=1, every mode to the end of its matches) no thread used more
 * than 8 KB, and the game's functions compiled for the PSP have frames ~1/3 of the Mac's (-fstack-usage:
 * median 0.29, the largest 232 bytes; the runtime's largest 2.2 KB, load_tile). 64 KB: 8 times the
 * Mac's most; the PSP log says each thread's real most ("stack used at most"). */
#define THREAD_STACK_KB 64

typedef struct Thr {
    int used, id, pri, state, spin, wait_kind;
    int in_spin;                    /* inside mt_spin_yield: a busy-wait loop (both of the game's reload RAM each turn) */
    uint32_t addr, entry, arg, sp, wait_mq;
    uint64_t seq, cpu_us;
#ifdef MT_HOST
    uint64_t tcpu0;                 /* its pthread's own CPU clock when its slice began */
#endif
    uint32_t runs;
    plat_baton* baton;
    uintptr_t nbase, nsp;           /* its C stack where it began and where it last called schedule() (snap.c checks the depth) */
    recomp_context ctx;
} Thr;

static Thr thr[MAX_THREADS];
static Thr* cur;
static uint64_t seq_ctr, slice_start;
static plat_baton* boot_baton;
uint64_t g_now;
uint32_t g_vi_count;
uint32_t g_stop_vi;                 /* host tests: stop at this retrace (0 = never) */
static uint64_t vi_next = VI_PERIOD;
static uint32_t ev_mq[OS_NUM_EVENTS], ev_msg[OS_NUM_EVENTS];

static const char* const state_names[] = { "?", "stopped", "runnable", "?", "running", "?", "?", "?", "waiting" };
static const char* state_name(int s) { return s == ST_DEAD ? "dead" : s < 9 ? state_names[s] : "?"; }

int sched_current_id(void) { return cur ? cur->id : -1; }

static void set_state(Thr* t, int s) {
    if (s == ST_RUNNABLE && t->state != ST_RUNNABLE && t->state != ST_RUNNING) t->seq = ++seq_ctr;
    t->state = s;
    if (t->addr) wr16(t->addr + 0x10, (uint16_t)(s == ST_DEAD ? ST_STOPPED : s));
}

static Thr* find_thr(uint32_t addr) {
    if (addr == 0) return cur;
    for (int i = 0; i < MAX_THREADS; i++) if (thr[i].used && thr[i].addr == addr) return &thr[i];
    return NULL;
}

void sched_dump_threads(int level) {
    for (int i = 0; i < MAX_THREADS; i++) {
        Thr* t = &thr[i];
        if (!t->used) continue;
        log_write(LOG_THR, level, "thread id %d pri %d %s%s%s wait mq 0x%08X, entry 0x%08X, cpu %u ms, runs %u", t->id, t->pri,
                  state_name(t->state), t->spin ? " (spinning)" : "", t == cur ? " (current)" : "", (unsigned)t->wait_mq,
                  (unsigned)t->entry, (unsigned)(t->cpu_us / 1000), (unsigned)t->runs);
        trace_dump(t->id, level);
    }
}

/* ---- choosing and switching ---- */

static Thr* pick(void) {
    Thr* best = NULL;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thr* t = &thr[i];
        if (!t->used || t->spin || (t->state != ST_RUNNABLE && t->state != ST_RUNNING)) continue;
        if (!best || t->pri > best->pri || (t->pri == best->pri && t->seq < best->seq)) best = t;
    }
    return best;
}

#ifdef MT_HOST
/* The Mac: each game thread's own work (its pthread's instructions), without the switches between
 * them, which on the Mac cost more than the game's work (the PSP-speed simulation scales this). */
#define tcpu plat_thread_instr
static uint64_t not_game;            /* instructions the running thread spent on what is priced apart */
void sched_not_game(uint64_t instr) { not_game += instr; }
#define TCPU_MARK(t) ((t)->tcpu0 = tcpu(), not_game = 0)
#else
#define TCPU_MARK(t) ((void)0)
#endif

static void account(void) {
    uint64_t now = plat_time_us();
    if (cur) { cur->cpu_us += now - slice_start; perf_thread_cpu(cur->id, now - slice_start); }
#ifdef MT_HOST
    if (cur) {
        uint64_t c = tcpu(), d = c - cur->tcpu0;
        perf_thread_tcpu(cur->id, d > not_game ? d - not_game : 0);
        cur->tcpu0 = c; not_game = 0;
    }
#endif
    slice_start = now;
}

#ifdef MT_HOST
/* MT_FPE=1 (Mac): the floating-point operations the PSP's FPU traps on (its threads start with the
 * invalid, divide-by-zero and overflow exceptions on; the N64's games run with only invalid on):
 * logged per game thread at its next switch, from the sticky flags. */
#include <fenv.h>
static int fpe_on = -1;
void mt_fpe_check(const char* where, int tid) {
    if (fpe_on < 0) fpe_on = getenv("MT_FPE") != NULL;
    if (!fpe_on) return;
    int f = fetestexcept(FE_DIVBYZERO | FE_OVERFLOW | FE_INVALID);
    if (!f) return;
    LOG_N(200, LV_WARN, LOG_THR, "FPE %s T%d at VI %u:%s%s%s", where, tid, (unsigned)g_vi_count, f & FE_DIVBYZERO ? " divide-by-zero" : "",
          f & FE_OVERFLOW ? " overflow" : "", f & FE_INVALID ? " invalid" : "");
    feclearexcept(FE_ALL_EXCEPT);
}
#else
/* The PSP: the same from its FPU's sticky flags (bits 4-6: overflow, divide-by-zero, invalid), read
 * at each switch of a game thread and around each graphics task (a few cycles). The traps are off
 * since 2026-12-16 (src/plat_psp.c fpu_no_traps): each line is an operation that stopped the PSP
 * before, with nothing logged. */
void mt_fpe_check(const char* where, int tid) {
    uint32_t f;
    __asm__ volatile ("cfc1 %0, $31" : "=r"(f));
    if (!(f & 0x70u)) return;
    static uint32_t n;
    n++;
    LOG_N(20, LV_WARN, LOG_THR, "FPE %s T%d at VI %u:%s%s%s (%u times): the N64's result; with the FPU's traps on, as before 2026-12-16, the PSP stopped here",
          where, tid, (unsigned)g_vi_count, f & 0x20u ? " divide-by-zero" : "", f & 0x10u ? " overflow" : "", f & 0x40u ? " invalid" : "", (unsigned)n);
    f &= ~0x7Cu;
    __asm__ volatile ("ctc1 %0, $31" : : "r"(f));
}
#endif
static void switch_to(Thr* n) {
    if (n == cur) { if (n->state != ST_RUNNING) set_state(n, ST_RUNNING); return; }   /* (after sched_sync_normalize) */
    Thr* prev = cur;
    mt_fpe_check("game", prev ? prev->id : -1);
    account();
    if (prev && prev->state == ST_RUNNING) set_state(prev, ST_RUNNABLE);
    cur = n;
#if MT_PROF
    g_prof_tid = n->id;
#endif
    set_state(n, ST_RUNNING);
    n->runs++;
    g_perf.switches++;
    plat_baton_post(n->baton);
    if (!prev) for (;;) plat_baton_wait(boot_baton);       /* the boot context never runs again */
    if (prev->state == ST_DEAD) return;                     /* its PSP thread ends */
    plat_baton_wait(prev->baton);                           /* until someone switches back to us */
    TCPU_MARK(prev);
}

static void clear_spin(void) { for (int i = 0; i < MAX_THREADS; i++) thr[i].spin = 0; }

/* ---- interrupts ---- */

static int mq_send_nb(uint32_t mq, uint32_t msg);
#define MAX_LATER 32
static uint32_t later_mq[MAX_LATER], later_msg[MAX_LATER];
static int n_later;

void irq_send(uint32_t mq, uint32_t msg) {
    if (!mq) return;
    if (mq_send_nb(mq, msg) < 0) {
        g_perf.irq_dropped++;
        LOG_N(20, LV_WARN, LOG_EVT, "queue 0x%08X full: event message 0x%08X dropped", (unsigned)mq, (unsigned)msg);
    }
}

void irq_later(uint32_t mq, uint32_t msg) {
    if (!mq) return;
    if (n_later == MAX_LATER) { LOG_N(5, LV_ERROR, LOG_EVT, "too many pending completions"); return; }
    later_mq[n_later] = mq; later_msg[n_later] = msg; n_later++;
}

void event_raise(int ev) { irq_send(ev_mq[ev], ev_msg[ev]); }
void event_raise_later(int ev) { irq_later(ev_mq[ev], ev_msg[ev]); }
int event_registered(int ev) { return ev_mq[ev] != 0; }

/* ---- timers ---- */

#define MAX_TIMERS 16
static struct { uint32_t addr, mq, msg; uint64_t fire, interval; int active; } timers[MAX_TIMERS];

/* ---- emulated time ---- */

static uint64_t real_base;          /* real time of VI 0 for pacing */
static uint32_t vi_since_run;       /* retraces with no game thread able to run */

/* How late the last VI was given to the game, in microseconds: 0 when it came on time (after a
 * pacing sleep). The time the game has spent since that VI is not lateness: a frame normally runs
 * for most of one or two VIs. The renderer leaves a frame undrawn when the game runs late. */
static int64_t vi_late;
int64_t sched_late_us(void) { return plat_unpaced() ? 0 : vi_late; }
uint64_t sched_vi_time_us(uint32_t vi) { return plat_unpaced() ? 0 : real_base + (uint64_t)vi * 1000000ull / 60; }

/* Past this lateness the game stops trying to catch up: the time is let go (the game slows). */
#ifndef MT_GIVEUP_US
#define MT_GIVEUP_US 100000u
#endif
static uint64_t giveup_us(void) {
#ifdef MT_HOST
    static int64_t g = -1;               /* host MT_GIVEUP_US=n: another limit (experiments) */
    if (g < 0) { const char* e = getenv("MT_GIVEUP_US"); g = e ? atol(e) : MT_GIVEUP_US; }
    return (uint64_t)g;
#else
    return MT_GIVEUP_US;
#endif
}

static void advance_time(void) {
    uint64_t next = vi_next;
    for (int i = 0; i < MAX_TIMERS; i++) if (timers[i].active && timers[i].fire < next) next = timers[i].fire;
    if (next > g_now) g_now = next;
    if (g_now >= vi_next) {
        vi_next += VI_PERIOD;
        g_vi_count++;
        if (!plat_unpaced()) {
            static int paced_since_start = -1;     /* host MT_PACED=n: real time starts at VI n, not at boot */
            if (paced_since_start < 0) {
                paced_since_start = g_vi_count <= 1;
                if (!paced_since_start) real_base = plat_time_us() - (uint64_t)g_vi_count * 1000000ull / 60;
            }
            uint64_t target = real_base + (uint64_t)g_vi_count * 1000000ull / 60, now = plat_time_us();
            vi_late = now > target ? (int64_t)(now - target) : 0;
            if (now < target) {
#if MT_PROF
                g_prof_sleeping = 1;
#endif
                plat_sleep_us((uint32_t)(target - now));
#if MT_PROF
                g_prof_sleeping = 0;
#endif
                uint64_t d = plat_time_us() - now;
                g_perf.sleep_us += d;
                slice_start += d;      /* pacing sleep is not the current thread's CPU time */
            } else if (now > target + giveup_us()) {
                real_base = now - (uint64_t)g_vi_count * 1000000ull / 60;   /* far behind: stop trying to catch up */
                vi_late = 0;
                g_perf.late_vis++;
                g_perf.gave_up++; g_perf.gave_up_us += now - target;
#ifdef MT_HOST
                if (getenv("MT_FS_TRACE")) fprintf(stderr, "FS GAVE UP vi %u late %llu\n", (unsigned)g_vi_count, (unsigned long long)(now - target));
#endif
            } else {
                g_perf.late_vis++;
            }
        }
        session_vi();                  /* ad hoc: the session's start and its inputs (every game thread waits here) */
        vi_on_retrace();
        audio_ai_early();
        slice_start += perf_vi();  /* the PERF report and RDRAM hash are not game CPU time */
        if (cur) TCPU_MARK(cur);
        if (g_stop_vi && g_vi_count >= g_stop_vi) {
            net_bye();
#ifdef MT_HOST
            if (getenv("MT_EXIT_HOME")) { plat_me_leave(); LOGI(LOG_THR, "exit as the PSP's HOME exit: the audio jobs in flight are left"); }
#endif
            perf_final("test length reached");
            log_close("test finished");
            plat_exit(log_errors() ? 2 : 0);
        }
        if (++vi_since_run == 600) {
            LOGE(LOG_THR, "10 emulated seconds without a runnable game thread: the game is stuck");
            sched_dump_threads(LV_ERROR);
        }
    }
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!timers[i].active || timers[i].fire > g_now) continue;
        LOG_N(20, LV_INFO, LOG_EVT, "timer 0x%08X fires -> queue 0x%08X", (unsigned)timers[i].addr, (unsigned)timers[i].mq);
        irq_send(timers[i].mq, timers[i].msg);
        if (timers[i].interval) timers[i].fire += timers[i].interval; else timers[i].active = 0;
    }
}

/* Run the best thread; if none can run, deliver RSP completions, then advance time. */
static void schedule(void) {
    if (cur) cur->nsp = (uintptr_t)__builtin_frame_address(0);
    for (;;) {
        Thr* n = pick();
        if (n) { vi_since_run = 0; switch_to(n); return; }
        if (n_later) {
            int k = n_later; n_later = 0;
            for (int i = 0; i < k; i++) irq_send(later_mq[i], later_msg[i]);
            clear_spin();
            continue;
        }
        account();
        clear_spin();
        advance_time();
    }
}

void sched_preempt(void) { if (cur) schedule(); }

/* Busy-wait hooks (tools/find_spins.py): let other threads and events run. */
void mt_spin_yield(uint8_t* rdram, uint32_t id) {
    (void)rdram; (void)id;
    if (!cur) return;
    g_perf.spins++;
    cur->spin = 1;
    cur->in_spin = 1;
    schedule();
    cur->in_spin = 0;
    cur->spin = 0;
}

/* ---- boot ---- */

static void (*boot_fn)(void);
static void boot_main(void* arg) { (void)arg; boot_fn(); LOGE(LOG_BOOT, "the game's entry point returned"); for (;;) plat_baton_wait(boot_baton); }

void sched_boot(void (*boot)(void)) {
    boot_baton = plat_baton_new("boot");
    boot_fn = boot;
    real_base = plat_time_us();
    slice_start = real_base;
    if (plat_thread_start("mt_boot", boot_main, NULL, THREAD_STACK_KB) < 0) rt_fatal("cannot start the boot thread");
}

/* ---- message queues (OSMesgQueue in RDRAM: mtqueue, fullqueue, validCount, first, msgCount, msg) ---- */

#define MQ_VALID(q) rd32((q) + 0x08)
#define MQ_FIRST(q) rd32((q) + 0x0C)
#define MQ_COUNT(q) rd32((q) + 0x10)
#define MQ_MSG(q)   rd32((q) + 0x14)

static Thr* waiter(uint32_t mq, int kind) {
    Thr* best = NULL;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thr* t = &thr[i];
        if (t->used && t->state == ST_WAITING && t->wait_mq == mq && t->wait_kind == kind &&
            (!best || t->pri > best->pri || (t->pri == best->pri && t->seq < best->seq))) best = t;
    }
    return best;
}

static void wake(uint32_t mq, int kind) {
    Thr* t = waiter(mq, kind);
    if (t) { t->wait_mq = 0; t->wait_kind = WAIT_NONE; set_state(t, ST_RUNNABLE); }
}

static int mq_send_nb(uint32_t mq, uint32_t msg) {
    uint32_t valid = MQ_VALID(mq), count = MQ_COUNT(mq);
    if (count == 0 || valid >= count) return -1;
    uint32_t slot = (MQ_FIRST(mq) + valid) % count;
    wr32(MQ_MSG(mq) + 4 * slot, msg);
    wr32(mq + 0x08, valid + 1);
    LOG_N(150, LV_INFO, LOG_MQ, "send 0x%08X -> queue 0x%08X (%u/%u)", (unsigned)msg, (unsigned)mq, (unsigned)(valid + 1), (unsigned)count);
    wake(mq, WAIT_RECV);
    clear_spin();
    return 0;
}

void osCreateMesgQueue_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t mq = (uint32_t)ctx->r4, msg = (uint32_t)ctx->r5, count = (uint32_t)ctx->r6;
    wr32(mq + 0x00, 0); wr32(mq + 0x04, 0);
    wr32(mq + 0x08, 0); wr32(mq + 0x0C, 0);
    wr32(mq + 0x10, count); wr32(mq + 0x14, msg);
    LOG_N(40, LV_INFO, LOG_MQ, "osCreateMesgQueue(0x%08X, buffer 0x%08X, %u)", (unsigned)mq, (unsigned)msg, (unsigned)count);
}

void osSendMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t mq = (uint32_t)ctx->r4, msg = (uint32_t)ctx->r5;
    int block = (int)ctx->r6;
    while (MQ_VALID(mq) >= MQ_COUNT(mq)) {
        if (!block || !cur) { ret32(ctx, -1); return; }
        cur->wait_mq = mq; cur->wait_kind = WAIT_SEND;
        set_state(cur, ST_WAITING);
        schedule();
    }
    mq_send_nb(mq, msg);
    ret32(ctx, 0);
    if (cur) schedule();                 /* a higher-priority receiver preempts */
}

void osRecvMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t mq = (uint32_t)ctx->r4, out = (uint32_t)ctx->r5;
    int block = (int)ctx->r6;
    while (MQ_VALID(mq) == 0) {
        if (!block) { ret32(ctx, -1); return; }
        if (!cur) rt_fatal("blocking osRecvMesg before any thread runs (queue 0x%08X)", (unsigned)mq);
        cur->wait_mq = mq; cur->wait_kind = WAIT_RECV;
        set_state(cur, ST_WAITING);
        schedule();
    }
    uint32_t first = MQ_FIRST(mq), count = MQ_COUNT(mq);
    LOG_N(150, LV_INFO, LOG_MQ, "receive 0x%08X <- queue 0x%08X (called from 0x%08X)", (unsigned)rd32(MQ_MSG(mq) + 4 * first), (unsigned)mq, (unsigned)ctx->r31);
    if (out) wr32(out, rd32(MQ_MSG(mq) + 4 * first));
    wr32(mq + 0x0C, (first + 1) % count);
    wr32(mq + 0x08, MQ_VALID(mq) - 1);
    wake(mq, WAIT_SEND);
    ret32(ctx, 0);
    if (cur) schedule();
}

void osSetEventMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t ev = (uint32_t)ctx->r4;
    if (ev >= OS_NUM_EVENTS) { LOGW(LOG_EVT, "osSetEventMesg: unknown event %u", (unsigned)ev); return; }
    ev_mq[ev] = (uint32_t)ctx->r5; ev_msg[ev] = (uint32_t)ctx->r6;
    LOGI(LOG_EVT, "osSetEventMesg(event %u, queue 0x%08X, msg 0x%08X)", (unsigned)ev, (unsigned)ev_mq[ev], (unsigned)ev_msg[ev]);
}

/* ---- threads (OSThread in RDRAM: next, priority, queue, tlnext, state u16, flags u16, id) ---- */

static void thread_main(void* arg) {
    Thr* t = (Thr*)arg;
    plat_baton_wait(t->baton);          /* first switch_to() to this thread */
    TCPU_MARK(t);
    t->nbase = (uintptr_t)__builtin_frame_address(0);
    memset(&t->ctx, 0, sizeof(t->ctx));
    t->ctx.r29 = A(t->sp);
    t->ctx.r4 = A(t->arg);
    t->ctx.f_odd = &t->ctx.f0.u32h;
    LOGI(LOG_THR, "thread id %d starts at 0x%08X (arg 0x%08X, sp 0x%08X)", t->id, (unsigned)t->entry, (unsigned)t->arg, (unsigned)t->sp);
    get_function((int32_t)t->entry)(g_rdram, &t->ctx);
    LOGI(LOG_THR, "thread id %d returned", t->id);
    set_state(t, ST_DEAD);
    schedule();
}

void osCreateThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t addr = (uint32_t)ctx->r4;
    Thr* t = find_thr(addr);
    if (t && addr) {
        if (t->state != ST_DEAD) LOGW(LOG_THR, "osCreateThread on live thread 0x%08X (id %d): its old PSP thread is abandoned", (unsigned)addr, t->id);
        t->used = 0;
    }
    t = NULL;
    for (int i = 0; i < MAX_THREADS; i++) if (!thr[i].used) { t = &thr[i]; break; }
    if (!t) rt_fatal("more than %d game threads", MAX_THREADS);
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->addr = addr;
    t->id = (int)ctx->r5;
    t->entry = (uint32_t)ctx->r6;
    t->arg = (uint32_t)ctx->r7;
    t->sp = stack_arg(ctx, 0);
    t->pri = (int)stack_arg(ctx, 1);
    char name[16];
    snprintf(name, sizeof(name), "mt_t%d", t->id);
    t->baton = plat_baton_new(name);
    wr32(addr + 0x00, 0); wr32(addr + 0x04, (uint32_t)t->pri); wr32(addr + 0x08, 0); wr32(addr + 0x0C, 0);
    wr32(addr + 0x14, (uint32_t)t->id);
    set_state(t, ST_STOPPED);
    LOGI(LOG_THR, "osCreateThread(0x%08X, id %d, entry 0x%08X, arg 0x%08X, sp 0x%08X, pri %d)", (unsigned)addr, t->id,
         (unsigned)t->entry, (unsigned)t->arg, (unsigned)t->sp, t->pri);
    if (plat_thread_start(name, thread_main, t, THREAD_STACK_KB) < 0) rt_fatal("cannot start PSP thread for game thread %d", t->id);
}

void osStartThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    Thr* t = find_thr((uint32_t)ctx->r4);
    if (!t) { LOGE(LOG_THR, "osStartThread: unknown thread 0x%08X", (unsigned)ctx->r4); return; }
    LOGI(LOG_THR, "osStartThread(id %d, pri %d)%s", t->id, t->pri, cur ? "" : " from boot");
    if (t->state == ST_STOPPED) set_state(t, t->wait_mq ? ST_WAITING : ST_RUNNABLE);
    if (!cur) {                          /* boot: the first thread takes over for good */
        Thr* n = pick();
        if (!n) rt_fatal("boot started no runnable thread");
        switch_to(n);
    }
    schedule();
}

void osStopThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    Thr* t = find_thr((uint32_t)ctx->r4);
    if (!t) return;
    LOG_N(20, LV_INFO, LOG_THR, "osStopThread(id %d)", t->id);
    set_state(t, ST_STOPPED);
    if (t == cur) schedule();
}

void osDestroyThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    Thr* t = find_thr((uint32_t)ctx->r4);
    if (!t) return;
    LOGI(LOG_THR, "osDestroyThread(id %d)", t->id);
    int self = t == cur;
    set_state(t, ST_DEAD);
    if (self) { schedule(); for (;;) plat_baton_wait(t->baton); }
    /* Another thread: its PSP thread stays parked on its baton (a few KB, threads are rarely destroyed). */
}

void osSetThreadPri_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    Thr* t = find_thr((uint32_t)ctx->r4);
    if (!t) return;
    LOG_N(20, LV_INFO, LOG_THR, "osSetThreadPri(id %d, %d -> %d)", t->id, t->pri, (int)ctx->r5);
    t->pri = (int)ctx->r5;
    if (t->addr) wr32(t->addr + 0x04, (uint32_t)t->pri);
    schedule();
}

void osGetThreadId_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    Thr* t = find_thr((uint32_t)ctx->r4);
    ret32(ctx, t ? t->id : 0);
}

/* 0x80031C4C: a byte-identical copy of osStartThread linked into the game (upstream mt_libultra.cpp). */
void func_80031C4C(uint8_t* rdram, recomp_context* ctx) { osStartThread_recomp(rdram, ctx); }

/* ---- time ---- */

static uint64_t count_last;
void osGetCount_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    /* Emulated, so identical on every PSP; it creeps forward between events so polling loops end. */
    count_last = g_now > count_last + 500 ? g_now : count_last + 500;
    ret32(ctx, (int32_t)(uint32_t)count_last);
}

void osSetTimer_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t addr = (uint32_t)ctx->r4;
    uint64_t countdown = ((uint64_t)(uint32_t)ctx->r6 << 32) | (uint32_t)ctx->r7;
    uint64_t interval = ((uint64_t)stack_arg(ctx, 0) << 32) | stack_arg(ctx, 1);
    uint32_t mq = stack_arg(ctx, 2), msg = stack_arg(ctx, 3);
    int slot = -1;
    for (int i = 0; i < MAX_TIMERS; i++) if (timers[i].active && timers[i].addr == addr) slot = i;
    for (int i = 0; slot < 0 && i < MAX_TIMERS; i++) if (!timers[i].active) slot = i;
    LOG_N(30, LV_INFO, LOG_EVT, "osSetTimer(0x%08X, countdown %llu, interval %llu, queue 0x%08X)", (unsigned)addr,
          (unsigned long long)countdown, (unsigned long long)interval, (unsigned)mq);
    if (slot < 0) { LOGE(LOG_EVT, "too many timers"); ret32(ctx, -1); return; }
    timers[slot].addr = addr; timers[slot].mq = mq; timers[slot].msg = msg;
    timers[slot].fire = g_now + (countdown ? countdown : interval);
    timers[slot].interval = interval;
    timers[slot].active = 1;
    ret32(ctx, 0);
}

void osGetThreadPri_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    Thr* t = find_thr((uint32_t)ctx->r4);
    ret32(ctx, t ? t->pri : 0);
}

/* osJamMesg: like osSendMesg, but the message goes to the front of the queue. */
void osJamMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t mq = (uint32_t)ctx->r4, msg = (uint32_t)ctx->r5;
    int block = (int)ctx->r6;
    while (MQ_VALID(mq) >= MQ_COUNT(mq)) {
        if (!block || !cur) { ret32(ctx, -1); return; }
        cur->wait_mq = mq; cur->wait_kind = WAIT_SEND;
        set_state(cur, ST_WAITING);
        schedule();
    }
    uint32_t count = MQ_COUNT(mq), first = (MQ_FIRST(mq) + count - 1) % count;
    wr32(MQ_MSG(mq) + 4 * first, msg);
    wr32(mq + 0x0C, first);
    wr32(mq + 0x08, MQ_VALID(mq) + 1);
    wake(mq, WAIT_RECV);
    clear_spin();
    ret32(ctx, 0);
    if (cur) schedule();
}

/* ---- the state for an ad hoc session's start (snap.c) ---- */

int sched_sync_ready(void) {
    if (n_later) return 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        const Thr* t = &thr[i];
        if (t->used && (t->state == ST_RUNNABLE || t->state == ST_RUNNING) && !t->in_spin) return 0;
    }
    return 1;
}

/* Which thread runs the scheduler at this VI differs between machines (the last to wait), and
 * switch_to() changes its state as it leaves it: do that now on both, so the states (also in the
 * game's OSThread) are the same whichever thread it was. */
void sched_sync_normalize(void) {
    if (cur && cur->state == ST_RUNNING) set_state(cur, ST_RUNNABLE);
}

void sched_repace(void) {
    real_base = plat_time_us() - (uint64_t)g_vi_count * 1000000ull / 60;
    vi_late = 0;
}

typedef struct {
    uint32_t addr, entry, arg, sp, wait_mq, depth, f_odd_off;
    int32_t id, pri, state, spin, wait_kind, in_spin;
    uint64_t seq;
    recomp_context ctx;
} ThrRec;

static int sync_state(int st) { return st == ST_RUNNING ? ST_RUNNABLE : st; }
static uint32_t thr_depth(const Thr* t) { return t->nbase && t->nsp && t->nbase >= t->nsp ? (uint32_t)(t->nbase - t->nsp) : 0; }
static const char* const kind_names[] = { "", "receive", "send" };

void sched_ser(Ser* s) {
    static ThrRec rec[MAX_THREADS];
    static Thr* match[MAX_THREADS];
    uint32_t nrec = 0;
    if (!s->load) {
        for (int i = 0; i < MAX_THREADS; i++) {
            const Thr* t = &thr[i];
            if (!t->used) continue;
            ThrRec* r = &rec[nrec++];
            memset(r, 0, sizeof(*r));
            r->addr = t->addr; r->entry = t->entry; r->arg = t->arg; r->sp = t->sp; r->wait_mq = t->wait_mq;
            r->id = t->id; r->pri = t->pri; r->state = t->state; r->spin = t->spin; r->wait_kind = t->wait_kind;
            r->seq = t->seq; r->depth = thr_depth(t); r->in_spin = t->in_spin;
            r->ctx = t->ctx;
            r->ctx.f_odd = NULL;
            r->f_odd_off = t->ctx.f_odd ? (uint32_t)((const uint8_t*)t->ctx.f_odd - (const uint8_t*)&t->ctx) : ~0u;
        }
    }
    ser_tmp(s, &nrec, sizeof(nrec));
    if (!s->bad && nrec > MAX_THREADS) { ser_fail(s, "%u game threads", (unsigned)nrec); return; }
    for (uint32_t k = 0; k < nrec && !s->bad; k++) ser_tmp(s, &rec[k], sizeof(rec[k]));
    if (s->bad) return;
    if (s->load) {
        if (!sched_sync_ready()) { ser_fail(s, "a game thread here is not waiting"); return; }
        for (uint32_t k = 0; k < nrec; k++) {
            const ThrRec* r = &rec[k];
            Thr* m = NULL;
            for (int i = 0; i < MAX_THREADS; i++) if (thr[i].used && thr[i].addr == r->addr) { m = &thr[i]; break; }
            match[k] = m;
            if (r->f_odd_off != ~0u && r->f_odd_off + 4 > sizeof(recomp_context)) { ser_fail(s, "thread id %d: bad FPU mode", (int)r->id); return; }
            if (!m) {
                if (r->state != ST_DEAD) { ser_fail(s, "thread id %d (0x%08X) does not exist here", (int)r->id, (unsigned)r->addr); return; }
                continue;
            }
            /* the thread running the scheduler at this VI counts as runnable (sched_sync_normalize):
             * a joiner checks the host's state at VIs it may not use, without normalizing */
            if (sync_state(m->state) != sync_state(r->state) || m->wait_mq != r->wait_mq || m->wait_kind != r->wait_kind || m->entry != r->entry ||
                m->in_spin != r->in_spin || thr_depth(m) != r->depth) {
                ser_fail(s, "thread id %d is elsewhere here: %s%s %s 0x%08X, %u bytes of stack (there: %s%s %s 0x%08X, %u bytes)", (int)r->id,
                         state_name(m->state), m->in_spin ? " busy-waiting" : "", kind_names[m->wait_kind % 3], (unsigned)m->wait_mq, (unsigned)thr_depth(m),
                         state_name(r->state), r->in_spin ? " busy-waiting" : "", kind_names[r->wait_kind % 3], (unsigned)r->wait_mq, (unsigned)r->depth);
                return;
            }
        }
        for (int i = 0; i < MAX_THREADS; i++) {
            const Thr* t = &thr[i];
            if (!t->used || t->state == ST_DEAD) continue;
            uint32_t k = 0;
            while (k < nrec && rec[k].addr != t->addr) k++;
            if (k == nrec) { ser_fail(s, "thread id %d (0x%08X) exists only here", t->id, (unsigned)t->addr); return; }
        }
    }
    SER(s, seq_ctr); SER(s, g_now); SER(s, g_vi_count); SER(s, vi_next);
    SER(s, ev_mq); SER(s, ev_msg); SER(s, timers); SER(s, count_last); SER(s, vi_since_run);
    if (s->load != 1 || s->bad) return;
    for (uint32_t k = 0; k < nrec; k++) {
        Thr* t = match[k];
        const ThrRec* r = &rec[k];
        if (!t) continue;
        t->entry = r->entry; t->arg = r->arg; t->sp = r->sp; t->wait_mq = r->wait_mq;
        t->id = r->id; t->pri = r->pri; t->state = r->state; t->spin = r->spin; t->wait_kind = r->wait_kind;
        t->seq = r->seq;
        t->ctx = r->ctx;
        t->ctx.f_odd = r->f_odd_off == ~0u ? NULL : (uint32_t*)(void*)((uint8_t*)&t->ctx + r->f_odd_off);
    }
}
