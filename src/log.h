/* log.txt: one file that covers boot, timings, errors and (later) ad hoc. Format in docs/LOG.md.
 *
 *   12.345 f000123 T3 PERF  message
 *   |      |       |  |
 *   |      |       |  category (LOG_*)
 *   |      |       game thread running (libultra id), or "--" outside the game
 *   |      emulated VI retrace count (60 per emulated second)
 *   real seconds since start
 *
 * Errors are marked "!E", warnings "!W". Lines go to a RAM ring; a background thread writes them
 * (plat_writer_*). The previous run's log is kept as log_prev.txt. */
#ifndef LOG_H
#define LOG_H

#include <stdint.h>

enum {
    LOG_BOOT, LOG_ROM, LOG_MEM, LOG_OS, LOG_THR, LOG_MQ, LOG_EVT, LOG_PI, LOG_LOAD, LOG_TLB,
    LOG_VI, LOG_SP, LOG_AI, LOG_SI, LOG_EEP, LOG_PERF, LOG_NET, LOG_INPUT, LOG_SAVE, LOG_TRACE, LOG_GFX, LOG_ERR,
    LOG_NUM_CATS
};
enum { LV_INFO, LV_WARN, LV_ERROR };

void log_init(const char* dir);
/* Cold on the PSP: every branch that logs is laid out apart from the code around it (gfx.c is built
 * with -freorder-blocks-and-partition), so the renderer's hot paths take less of the 16 KB
 * instruction cache. */
#ifdef __psp__
#define LOG_COLD cold,
#else
#define LOG_COLD
#endif
void log_write(int cat, int level, const char* fmt, ...) __attribute__((LOG_COLD format(printf, 3, 4)));
void log_drain(void);              /* writer thread: ring -> file (takes plat_io_lock) */
void log_drain_locked(void);       /* the caller holds plat_io_lock */
int  log_pending(void);
void log_close(const char* why);
uint32_t log_errors(void);
const char* log_last_error(void);   /* message of the last error line, for the screen */
uint32_t log_warnings(void);
void log_suppressed(const char* where, const uint32_t* count, uint32_t limit);

#define LOGI(cat, ...) log_write(cat, LV_INFO, __VA_ARGS__)
#define LOGW(cat, ...) log_write(cat, LV_WARN, __VA_ARGS__)
#define LOGE(cat, ...) log_write(cat, LV_ERROR, __VA_ARGS__)

/* Log the first n times this line is reached, then once say that further ones are suppressed.
 * The totals of every suppressed site are listed at the end of the log. */
#define LOG_N(n, lv, cat, ...) do {                                              \
        static uint32_t log_n_count_;                                             \
        if (log_n_count_ < (n)) log_write(cat, lv, __VA_ARGS__);                  \
        else if (log_n_count_ == (n)) {                                           \
            log_write(cat, lv, "(further messages from %s:%d suppressed)", __FILE__, __LINE__); \
            log_suppressed(__FILE__ ":" LOG_STR_(__LINE__), &log_n_count_, (n));   \
        }                                                                         \
        log_n_count_++;   /* a suppressed repeat costs only this */               \
    } while (0)
#define LOG_STR2_(x) #x
#define LOG_STR_(x) LOG_STR2_(x)

#endif
