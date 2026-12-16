/* Desktop test build (macOS/Linux): same runtime and game code, no screen. Environment:
 *   MT_DIR       folder for log.txt and eeprom.bin (default: run-host)
 *   MT_ROM       ROM file (default: the file in MT_DIR that is the ROM, whatever its name)
 *   MT_SECONDS   stop after this many emulated seconds (default 30)
 *   MT_PACED     pace to 60 Hz like the PSP (default: as fast as possible)
 *   MT_PRESS     "vi:buttons,vi:buttons,..." scripted controller 1 input, e.g. "600:1000,610:0";
 *                "vi:buttons/x/y" sets the stick too (-80 .. 80; y up)
 *   MT_PRESS2    the same for controller 2, once a test session's start made it present (src/snap.c)
 *   MT_SNAP_SAVE "vi:file" save the game's whole state at that VI (or the first after it where
 *                every game thread waits), and play on with 2 controllers (src/snap.c)
 *   MT_SNAP_LOAD "vi:file" load such a state at this run's VI vi: from then on this run is the other
 *   MT_WATCH     "addr,addr,..." game RAM bytes logged (EVT) whenever they change, read at each
 *                controller read (e.g. the score: 8015344A..80153450)
 *   MT_XLAT_TEST at the first controller read, writes and reads past the game's RAM (the tlb.c guard)
 *   MT_POKE      "vi-vi:addr=val,..." game RAM bytes written at each controller read between those
 *                VIs, as a GameShark does (whole matches in a test: the score held near the end) */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "rt.h"

static const char* dir;

uint64_t plat_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000;
}
uint64_t plat_thread_cpu_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000;
}
/* The thread's own instruction count (macOS: the CPU's fixed counters, kept per thread). Its CPU
 * clock was 55-78 us a game frame for the same work, by which core it ran on: the simulation of the
 * PSP's speed scales instructions instead. */
#ifdef __APPLE__
extern int thread_selfcounts(int type, void* buf, size_t nbytes);
uint64_t plat_thread_instr(void) { uint64_t c[2] = { 0, 0 }; return thread_selfcounts(1, c, sizeof(c)) ? 0 : c[0]; }
#else
uint64_t plat_thread_instr(void) { return plat_thread_cpu_us() * 3000u; }
#endif
static __thread int game_thread;          /* a game thread (or the boot one): MT_NET_STARVE's sleeps */
static void net_stack_run(void);
void plat_sleep_us(uint32_t us) {
    if (!game_thread) { usleep(us); return; }
    net_stack_run();                         /* MT_NET_STARVE: the PSP's network helpers run while the game sleeps */
    usleep(us);
    net_stack_run();
}

struct plat_baton { pthread_mutex_t m; pthread_cond_t c; int v; };
plat_baton* plat_baton_new(const char* name) {
    (void)name;
    plat_baton* b = calloc(1, sizeof(*b));
    pthread_mutex_init(&b->m, NULL);
    pthread_cond_init(&b->c, NULL);
    return b;
}
void plat_baton_wait(plat_baton* b) {
    pthread_mutex_lock(&b->m);
    while (!b->v) pthread_cond_wait(&b->c, &b->m);
    b->v = 0;
    pthread_mutex_unlock(&b->m);
}
void plat_baton_post(plat_baton* b) {
    pthread_mutex_lock(&b->m);
    b->v = 1;
    pthread_cond_signal(&b->c);
    pthread_mutex_unlock(&b->m);
}

typedef struct { void (*fn)(void*); void* arg; } Start;
static void* tramp(void* p) { Start s = *(Start*)p; free(p); game_thread = 1; s.fn(s.arg); return NULL; }
/* MT_STACKS=1: each thread's stack is filled with a pattern, and at the exit stderr says how much of
 * each was ever used (the PSP's stacks are the game's memory for ad hoc: their real use, measured over
 * whole matches here; the PSP log says it for the PSP). */
static struct { unsigned char* lo; size_t size; char name[16]; } hstk[32];
static int n_hstk;
static void hstk_report(void) {
    for (int i = 0; i < n_hstk; i++) {
        size_t k = 0;
        while (k < hstk[i].size && hstk[i].lo[k] == 0xA5) k++;
        fprintf(stderr, "STACK %-10s used at most %6zu bytes (%zu KB) of %zu KB\n", hstk[i].name, hstk[i].size - k, (hstk[i].size - k + 1023) / 1024, hstk[i].size / 1024);
    }
}
int plat_thread_start(const char* name, void (*fn)(void*), void* arg, int stack_kb) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, (size_t)stack_kb * 1024 * 4);   /* desktop frames are bigger */
    static int measure = -1;
    if (measure < 0) { measure = getenv("MT_STACKS") != NULL; if (measure) atexit(hstk_report); }
    if (measure && n_hstk < 32) {
        size_t sz = (size_t)stack_kb * 1024 * 4;
        unsigned char* lo = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (lo != MAP_FAILED) {
            memset(lo, 0xA5, sz);
            pthread_attr_setstack(&a, lo, sz);
            hstk[n_hstk].lo = lo; hstk[n_hstk].size = sz;
            snprintf(hstk[n_hstk].name, sizeof(hstk[n_hstk].name), "%s", name);
            n_hstk++;
        }
    }
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    Start* s = malloc(sizeof(*s));
    s->fn = fn; s->arg = arg;
    pthread_t t;
    return pthread_create(&t, &a, tramp, s) == 0 ? 0 : -1;
}

void eeprom_flush(void);
static pthread_mutex_t wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t iolock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
void plat_io_lock(void) { pthread_mutex_lock(&iolock); }
void plat_io_unlock(void) { pthread_mutex_unlock(&iolock); }
static __thread int in_writer;           /* eeprom_flush logs, which kicks the writer again */
void plat_writer_init(void) {}
void plat_mem_log(const char* when) { LOGI(LOG_MEM, "%s: (host build, no limit)", when); }
void* plat_alloc_big(uint32_t size, const char* name) {
    void* p = getenv("MT_STREAM") && !strcmp(name, "ROM") ? NULL : calloc(1, size);   /* MT_STREAM: test the fallback */
    if (p) LOGI(LOG_MEM, "%s: %u KB at %p", name, (unsigned)(size / 1024), p);
    return p;
}
void plat_writer_kick(void) {
    if (in_writer) return;
    in_writer = 1;
    pthread_mutex_lock(&wlock);
    eeprom_flush();
    log_drain();
    pthread_mutex_unlock(&wlock);
    in_writer = 0;
}
void plat_writer_sync(void) { plat_writer_kick(); }

const char* plat_dir(void) { return dir; }
const char* plat_eboot_path(void) { return getenv("MT_EBOOT"); }
/* MT_PACED=n: real time from VI n on (1: all of it), as fast as possible before (tests that skip
 * the menus quickly, then measure pacing). */
int plat_unpaced(void) {
    static long from = -2;
    if (from == -2) { const char* e = getenv("MT_PACED"); from = e ? atol(e) : -1; if (from == 0) from = 1; }
    return from < 0 || g_vi_count < (uint32_t)from;
}
void plat_status(int line, const char* text) { fprintf(stderr, "[screen %d] %s\n", line, text); }

/* Test hooks on the game's RAM, at each controller read (a fixed point of the game frame, so runs
 * stay reproducible). */
static void ram_hooks(void) {
    static int init;
    static uint32_t watch[16], nwatch;
    static uint8_t last[16];
    if (!init) {
        init = 1;
        if (getenv("MT_XLAT_TEST")) {   /* the guard for accesses past the game's RAM (tlb.c): they land on the trash page */
            wr32(0x82160D74u, 0x12345678u);
            uint32_t back = rd32(0x82160D74u), k1 = rd32(0xA2160D74u), trash = rd32(0x80400D74u), cart = rd32(CART_HANDLE);
            LOGI(LOG_EVT, "xlat test: past-RAM write read back %08X, through KSEG1 %08X, trash page %08X, cartridge handle word %08X, game RAM 80153424 %08X",
                 (unsigned)back, (unsigned)k1, (unsigned)trash, (unsigned)cart, (unsigned)rd32(0x80153424u));
        }
        const char* w = getenv("MT_WATCH");
        while (w && *w && nwatch < 16) {
            watch[nwatch] = (uint32_t)strtoul(w, NULL, 16) & 0x3FFFFF;
            last[nwatch] = g_rdram[watch[nwatch] ^ 3];
            LOGI(LOG_EVT, "RAM %08X watched from VI %u: %02X", (unsigned)(watch[nwatch] | 0x80000000u), (unsigned)g_vi_count, (unsigned)last[nwatch]);
            nwatch++;
            w = strchr(w, ',');
            if (w) w++;
        }
    }
    for (uint32_t i = 0; i < nwatch; i++) {
        uint8_t v = g_rdram[watch[i] ^ 3];
        if (v != last[i]) {
            LOGI(LOG_EVT, "RAM %08X: %02X -> %02X", (unsigned)(watch[i] | 0x80000000u), (unsigned)last[i], (unsigned)v);
            last[i] = v;
        }
    }
    const char* p = getenv("MT_POKE");     /* "from-to:addr=val,addr=val;from-to:..." */
    while (p && *p) {
        unsigned from, to;
        if (sscanf(p, "%u-%u:", &from, &to) != 2) break;
        const char* q = strchr(p, ':') + 1, *end = strchr(p, ';');
        while (q && *q && (!end || q < end)) {
            unsigned a, v;
            if (sscanf(q, "%x=%x", &a, &v) != 2) break;
            if (g_vi_count >= from && g_vi_count < to) g_rdram[(a & 0x3FFFFF) ^ 3] = (uint8_t)v;
            q = strchr(q, ',');
            if (q) q++;
        }
        p = end ? end + 1 : NULL;
    }
}

static uint32_t press_at(const char* p, int8_t* sx, int8_t* sy) {
    *sx = *sy = 0;
    uint32_t b = 0;
    while (p && *p) {             /* the last entry at or before now wins */
        unsigned vi, buttons;
        int x = 0, y = 0;
        if (sscanf(p, "%u:%x", &vi, &buttons) != 2) break;
        const char* e = strchr(p, ','), *sl = strchr(p, '/');
        if (sl && (!e || sl < e)) sscanf(sl, "/%d/%d", &x, &y);    /* "vi:buttons/x/y": the stick too */
        if (vi <= g_vi_count) { b = buttons; *sx = (int8_t)x; *sy = (int8_t)y; }
        p = strchr(p, ',');
        if (p) p++;
    }
    return b;
}

uint32_t plat_pad(int8_t* sx, int8_t* sy) {
    ram_hooks();
    return press_at(getenv("MT_PRESS"), sx, sy);
}

/* Controller 2 in a test of a session's start (snap.c): MT_PRESS2, same form. */
uint32_t plat_pad2(int8_t* sx, int8_t* sy) { return press_at(getenv("MT_PRESS2"), sx, sy); }

void* plat_alloc_tmp(uint32_t size, const char* name) { (void)name; return calloc(1, size); }
void plat_free_tmp(void* p) { free(p); }

/* ---- ad hoc on the Mac: up to four test instances on one machine, UDP on 127.0.0.1 ----
 * MT_NET=0..3 is this instance (port MT_NET_PORT (47100) + it, address 02:00:00:00:00:id); "everyone"
 * is the other three ports. MT_NET_LOSS=percent drops that share of the packets sent (from a fixed
 * seed), MT_NET_DELAY=ms holds each one that long (WiFi's latency), MT_NET_JITTER=ms adds 0 to that
 * many more to each (the PSPs' round trips spread 10-500 ms), MT_NET_VANISH=vi: from that VI
 * nothing goes out or comes in (a PSP switched off, no goodbye).
 * MT_NET_STARVE=1: the PSP's network stack has helper threads below the game's priority. They run
 * only while a game thread sleeps, so with the CPU busy (MT_GFX_SLOW=psp) packets wait in the stack
 * both ways (first PSP test of c6fa368: round trips of 300-500 ms in matches, 99% CPU; FrogGBA saw
 * the same, 220 ms against 53). Here what is sent waits in `tx_q` and what arrives stays in the
 * socket until a game thread's plat_sleep_us; plat_net_recv reads only `rx_q`.
 * MT_NET_CPU_US=us: the CPU the PSP's network threads take for each packet sent or received (they
 * run above the game since the game sits at 0x31 with the network up), spent here as busy time. */
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
static int NET_PORT = 47100;
static uint32_t net_vanish;
static int net_fd = -1, net_id, net_loss, net_delay, net_jitter;
static uint32_t net_rng = 12345;
typedef struct { uint64_t at; int port, n; uint8_t d[1500]; } Held;
static Held held[256];
static int held_n;

static void udp_out(int port, const void* p, int n) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(net_fd, p, (size_t)n, 0, (struct sockaddr*)&a, sizeof a);
}
static void held_flush(void) {
    uint64_t t = plat_time_us();
    int k = 0;
    for (int i = 0; i < held_n; i++) {
        if (held[i].at <= t) udp_out(held[i].port, held[i].d, held[i].n);
        else held[k++] = held[i];
    }
    held_n = k;
}
static void net_out(int port, const void* p, int n) {
    if (net_loss) { net_rng = net_rng * 1103515245u + 12345u; if ((int)((net_rng >> 16) % 100) < net_loss) return; }
    if ((!net_delay && !net_jitter) || held_n >= 256 || n > 1500) { udp_out(port, p, n); return; }
    uint32_t extra = 0;
    if (net_jitter) { net_rng = net_rng * 1103515245u + 12345u; extra = (net_rng >> 8) % (uint32_t)(net_jitter + 1); }
    held[held_n].at = plat_time_us() + (uint64_t)(net_delay + extra) * 1000u;
    held[held_n].port = port; held[held_n].n = n;
    memcpy(held[held_n].d, p, (size_t)n);
    held_n++;
}
typedef struct { int port, n; uint8_t d[1500]; } Pkt;
#define STQ 256
static Pkt tx_q[STQ], rx_q[STQ];
static int tx_n, rx_head, rx_n, net_starve, net_cpu_us;
static void net_cpu(void) { if (net_cpu_us) { uint64_t t = plat_time_us() + (uint64_t)net_cpu_us; while (plat_time_us() < t) { } } }
static uint8_t rx_from[STQ];
static int udp_in(uint8_t* id, void* p, int cap) {
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    ssize_t n = recvfrom(net_fd, p, (size_t)cap, 0, (struct sockaddr*)&a, &al);
    if (n <= 0 || (net_vanish && g_vi_count >= net_vanish)) return 0;
    int i = ntohs(a.sin_port) - NET_PORT;
    if (i < 0 || i > 3) return -1;
    *id = (uint8_t)i;
    return (int)n;
}
static void net_stack_run(void) {
    if (!net_starve || net_fd < 0) return;
    for (int i = 0; i < tx_n; i++) net_out(tx_q[i].port, tx_q[i].d, tx_q[i].n);
    tx_n = 0;
    held_flush();
    while (rx_n < STQ) {
        Pkt* k = &rx_q[(rx_head + rx_n) % STQ];
        int n = udp_in(&rx_from[(rx_head + rx_n) % STQ], k->d, (int)sizeof k->d);
        if (n == 0) break;
        if (n < 0) continue;
        k->n = n; rx_n++;
    }
}
static void stack_out(int port, const void* p, int n) {
    if (!net_starve) { net_out(port, p, n); return; }
    if (tx_n >= STQ || n > 1500) return;     /* the stack's queue is full: the PSP refuses it too */
    tx_q[tx_n].port = port; tx_q[tx_n].n = n; memcpy(tx_q[tx_n].d, p, (size_t)n); tx_n++;
}
int plat_net_start(void) {
    const char* e = getenv("MT_NET");
    if (!e) return -1;
    net_id = atoi(e) & 3;
    net_loss = getenv("MT_NET_LOSS") ? atoi(getenv("MT_NET_LOSS")) : 0;
    net_delay = getenv("MT_NET_DELAY") ? atoi(getenv("MT_NET_DELAY")) : 0;
    net_jitter = getenv("MT_NET_JITTER") ? atoi(getenv("MT_NET_JITTER")) : 0;
    net_rng = 12345u + (uint32_t)net_id;
    if (getenv("MT_NET_PORT")) NET_PORT = atoi(getenv("MT_NET_PORT"));
    net_vanish = getenv("MT_NET_VANISH") ? (uint32_t)atol(getenv("MT_NET_VANISH")) : 0;
    net_starve = getenv("MT_NET_STARVE") ? atoi(getenv("MT_NET_STARVE")) : 0;
    net_cpu_us = getenv("MT_NET_CPU_US") ? atoi(getenv("MT_NET_CPU_US")) : 0;
    tx_n = rx_head = rx_n = 0;
    net_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (net_fd < 0) return -1;
    int one = 1;
    setsockopt(net_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int big = 1 << 20;
    setsockopt(net_fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)(NET_PORT + net_id)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(net_fd, (struct sockaddr*)&a, sizeof a) < 0) { close(net_fd); net_fd = -1; return -1; }
    fcntl(net_fd, F_SETFL, O_NONBLOCK);
    held_n = 0;
    return 0;
}
int plat_net_ready(uint8_t self[6]) {
    if (net_fd < 0) return -1;
    uint8_t m[6] = { 2, 0, 0, 0, 0, (uint8_t)net_id };
    memcpy(self, m, 6);
    return 1;
}
int plat_net_send(const uint8_t* to, const void* p, int n) {
    if (net_fd < 0) return -1;
    if (net_vanish && g_vi_count >= net_vanish) return n;
    held_flush();
    net_cpu();
    if (to) stack_out(NET_PORT + (to[5] & 3), p, n);
    else for (int i = 0; i < 4; i++) if (i != net_id) stack_out(NET_PORT + i, p, n);
    return n;
}
int plat_net_recv(uint8_t from[6], void* p, int cap) {
    if (net_fd < 0) return 0;
    held_flush();
    uint8_t id = 0;
    int n;
    if (net_starve) {
        if (!rx_n) return 0;
        Pkt* k = &rx_q[rx_head];
        id = rx_from[rx_head];
        n = k->n < cap ? k->n : cap;
        memcpy(p, k->d, (size_t)n);
        rx_head = (rx_head + 1) % STQ; rx_n--;
        if (net_vanish && g_vi_count >= net_vanish) return 0;
    } else {
        n = udp_in(&id, p, cap);
        if (n <= 0) return 0;
    }
    net_cpu();
    uint8_t m[6] = { 2, 0, 0, 0, 0, id };
    memcpy(from, m, 6);
    return n;
}
uint32_t plat_net_stack_us(void) { return 0; }
const char* plat_net_status(void) {
    static char b[140];
    snprintf(b, sizeof b, "UDP test, loss %d%%, delay %d ms + up to %d ms, %d us CPU a packet%s", net_loss, net_delay, net_jitter, net_cpu_us,
             net_starve ? ", stack runs only while the game sleeps" : "");
    return b;
}
void plat_net_seek(int on) { (void)on; }     /* one network here: no groups to merge */
void plat_net_stop(void) {
    if (net_fd >= 0) { net_stack_run(); held_flush(); close(net_fd); }
    net_fd = -1; held_n = 0; tx_n = rx_n = 0;
}

void plat_sysinfo(void) { LOGI(LOG_BOOT, "host test build, folder %s", dir); }
struct plat_file { FILE* f; };
plat_file* plat_file_open(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    plat_file* p = malloc(sizeof(*p));
    p->f = f;
    return p;
}
int plat_file_read_at(plat_file* f, uint32_t off, void* buf, uint32_t n) {
    if (fseek(f->f, off, SEEK_SET) != 0) return -1;
    return (int)fread(buf, 1, n, f->f);
}
void plat_file_close(plat_file* f) { fclose(f->f); free(f); }

void plat_exit(int code) { prof_write(); rom_close(); exit(code); }
void plat_watchdog_start(void) {}
void plat_sampler_start(void (*fn)(void*)) {
    pthread_t t;
    pthread_create(&t, NULL, (void* (*)(void*))(void*)fn, NULL);
}
void plat_wait_exit(const char* msg) { fprintf(stderr, "FATAL: %s\n", msg); exit(1); }

void rt_main(const char* dir);

#ifdef MT_MEMCHECK
#include <dlfcn.h>
/* include/recomp.h: a game access past RAM. Each calling place once (its function and offset). */
gpr mt_memck_hit(gpr address) {
    static void* seen[256];
    static unsigned n_seen, hits;
    void* where = __builtin_return_address(0);
    hits++;
    unsigned i;
    for (i = 0; i < n_seen && seen[i] != where; i++) { }
    if (i == n_seen && n_seen < 256) {
        seen[n_seen++] = where;
        Dl_info di;
        const char* fn = dladdr(where, &di) && di.dli_sname ? di.dli_sname : "?";
        LOGW(LOG_MEM, "MEMCK %s+0x%lx: the game touched %08X (past its RAM) at VI %u (hit %u)", fn,
             (unsigned long)((uintptr_t)where - (uintptr_t)di.dli_saddr), (unsigned)address, (unsigned)g_vi_count, hits);
    }
    return 0x80000000u + RDRAM_SIZE;    /* the TLB trash page */
}
#endif

/* A crash in the game's code (a load outside RDRAM the bounds check let through): the MIPS
 * registers (recompiled code keeps its context in x19) and the VI, to stderr. */
#if defined(__APPLE__) && defined(__aarch64__)
#include <signal.h>
#include <sys/ucontext.h>
static void on_segv(int sig, siginfo_t* si, void* uc_) {
    ucontext_t* uc = (ucontext_t*)uc_;
    uint64_t x19 = uc->uc_mcontext->__ss.__x[19];
    fprintf(stderr, "CRASH signal %d at VI %u: address %p, pc %llx, x19 %llx\n", sig, (unsigned)g_vi_count, si->si_addr,
            (unsigned long long)uc->uc_mcontext->__ss.__pc, (unsigned long long)x19);
    const uint32_t* r = (const uint32_t*)(uintptr_t)x19;
    if (x19 > 0x100000000ull)
        for (int i = 0; i < 32; i++) fprintf(stderr, "r%d=%08X%s", i, (unsigned)r[i], i % 8 == 7 ? "\n" : " ");
    const uint32_t* w = (const uint32_t*)g_rdram;
    fprintf(stderr, "RAM 80153418=%08X 80153424=%08X 800650F8=%08X\n", (unsigned)w[0x153418 / 4], (unsigned)w[0x153424 / 4], (unsigned)w[0x0650F8 / 4]);
    signal(sig, SIG_DFL);
    raise(sig);
}
#endif

int main(void) {
    dir = getenv("MT_DIR") ? getenv("MT_DIR") : "run-host";
    mkdir(dir, 0755);
#if defined(__APPLE__) && defined(__aarch64__)
    { struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO;
      sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); }
#endif
    unsigned seconds = getenv("MT_SECONDS") ? (unsigned)atoi(getenv("MT_SECONDS")) : 30;
    g_stop_vi = seconds * 60;            /* sched.c ends the run from inside the game loop */
    rt_main(dir);
    for (;;) pause();
}

/* ---- Media Engine: none here, jobs run at once ---- */
void plat_me_init(void) {}
void plat_audio_init(void) {}
void plat_audio_report(void) {}   /* aout.c reports the sound out */
static uint32_t me_last;
void plat_me_start(void (*fn)(void*), void* arg, uint32_t size) {
    (void)size;
    uint64_t t0 = plat_time_us();
    fn(arg);
    me_last = (uint32_t)(plat_time_us() - t0);
}
uint32_t plat_me_wait(void* arg, uint32_t size) { (void)arg; (void)size; return 0; }
/* MT_EXIT_HOME=1 (Mac): the run ends as the PSP's HOME exit does, the Media Engine's jobs left as they
 * are before the last report (sched.c): the exit path must not wait for them (a2d00cb9 PSP hang). */
static volatile int me_leaving;
int plat_me_leaving(void) { return me_leaving; }
void plat_me_leave(void) { me_leaving = 1; }
int plat_me_poll(void* arg, uint32_t size) { (void)arg; (void)size; return 1; }
uint32_t plat_me_last_us(void) { return me_last; }
uint32_t plat_me_ticks_per_ms(void) { return 0; }
int plat_me_async(void) { return 0; }
const char* plat_me_name(void) { return "Mac"; }

/* ---- sound: MT_WAV=file writes what the game plays (game time); MT_WAV_OUT=file what the PSP's
 * speaker would play: aout.c read in real time, 512 frames every 16 ms, as the PSP's sound thread
 * does (meaningful when paced: MT_PACED, tools/psp-sim) ---- */
#include "aout.h"
static FILE* wav_out;
static uint32_t wav_out_bytes;
static void wav_header_of(FILE* f, uint32_t rate, uint32_t bytes) {
    uint8_t h[44];
    uint32_t v, br = rate * 4;
    uint16_t x;
    memcpy(h, "RIFF", 4); v = 36 + bytes; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4); x = 1; memcpy(h + 20, &x, 2); x = 2; memcpy(h + 22, &x, 2);
    memcpy(h + 24, &rate, 4); memcpy(h + 28, &br, 4); x = 4; memcpy(h + 32, &x, 2); x = 16; memcpy(h + 34, &x, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &bytes, 4);
    fseek(f, 0, SEEK_SET); fwrite(h, 1, 44, f); fseek(f, 0, SEEK_END);
}
static void* speaker(void* arg) {
    (void)arg;
    int16_t buf[512 * 2];
    uint64_t next = plat_time_us();
    for (int k = 1;; k++) {
        next += 16000;
        uint64_t now = plat_time_us();
        if (now + 100000 < next || now > next + 100000) next = now;    /* the Mac stalled: no catching up */
        else if (next > now) usleep((useconds_t)(next - now));
        aout_pull(buf, 512);
        fwrite(buf, 4, 512, wav_out);
        wav_out_bytes += 512 * 4;
        if ((k & 31) == 0) wav_header_of(wav_out, 32000, wav_out_bytes);
    }
    return NULL;
}
static FILE* wav;
static uint32_t wav_rate = 32000, wav_bytes;
static int wav_opened;
static void wav_header(void) {
    uint8_t h[44];
    uint32_t v, br = wav_rate * 4;
    uint16_t x;
    memcpy(h, "RIFF", 4); v = 36 + wav_bytes; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4); x = 1; memcpy(h + 20, &x, 2); x = 2; memcpy(h + 22, &x, 2);
    memcpy(h + 24, &wav_rate, 4); memcpy(h + 28, &br, 4); x = 4; memcpy(h + 32, &x, 2); x = 16; memcpy(h + 34, &x, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &wav_bytes, 4);
    fseek(wav, 0, SEEK_SET); fwrite(h, 1, 44, wav); fseek(wav, 0, SEEK_END);
}
void plat_audio_rate(uint32_t hz) { wav_rate = hz; }
void plat_audio_push(const uint32_t* frames, uint32_t n) {
    if (!wav_opened) {
        wav_opened = 1;
        const char* e = getenv("MT_WAV");
        if (e && (wav = fopen(e, "wb"))) wav_header();
        e = getenv("MT_WAV_OUT");
        if (e && (wav_out = fopen(e, "wb"))) {
            wav_header_of(wav_out, 32000, 0);
            pthread_t t;
            pthread_create(&t, NULL, speaker, NULL);
        }
    }
    if (wav_out) aout_push(frames, n);
    if (!wav) return;
    int16_t buf[2 * 512];
    while (n) {
        uint32_t k = n < 512 ? n : 512;
        for (uint32_t i = 0; i < k; i++) { buf[2 * i] = (int16_t)(frames[i] >> 16); buf[2 * i + 1] = (int16_t)frames[i]; }
        fwrite(buf, 4, k, wav);
        wav_bytes += k * 4; frames += k; n -= k;
    }
    wav_header();
}
