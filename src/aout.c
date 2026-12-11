/* Sound out, on both platforms: the game's samples, made in the game's time, played in real time.
 *
 * On the PSP the game runs at 70-100% of real time (300 VIs take 4.9 to 7.2 s: build 90b2937), so
 * it makes up to 30% fewer samples per second than the speaker plays. They are stretched in time
 * without changing their pitch (WSOLA): the sound is cut in 32 ms pieces that overlap by half,
 * and each piece is taken where it best continues the one before, near where the stretch says;
 * while the natural continuation is near enough it is taken as is, so nothing changes when the
 * game keeps up. How much to stretch: the game's sound per second over the last second (measured,
 * so a slowdown is followed within two seconds), corrected by how much sound is waiting (the aim:
 * 96 ms, about the picture's own delay on the PSP, so sound and picture stay together). Running
 * dry (the game stopped making sound: a load, a long frame) fades out, and the sound starts again,
 * fading in, once 96 ms are waiting; each time the aim grows by 32 ms (up to 192 ms) and it comes
 * back down over about 10 s. Far too much waiting is skipped with a cross-fade.
 *
 * aout_push: the game thread, in game time. aout_pull: the PSP's sound thread, or on the Mac the
 * stand-in for the speaker (plat_host.c, MT_WAV_OUT). One writer, one reader. */
#include <math.h>
#include <string.h>
#include "rt.h"
#include "aout.h"

#define IN_SZ 16384u                     /* stereo frames (2^n): 0.5 s */
#define HS 512                           /* the step: 16 ms */
#define NW (2 * HS)                      /* a piece */
#define DELTA 256                        /* how far from the stretch's place a piece may be taken */
#define TARGET 3072                      /* frames waiting ahead of the place: 96 ms, at least */
#define TARGET_MAX 6144                  /* 192 ms */
#define DEC 8                            /* the coarse search's decimation */
#define HIST 128                         /* steps over which the game's rate is measured: 2 s */
#define KP 0.5f
#define R_MIN 0.85f
#define R_MAX 1.70f

static uint32_t in_buf[IN_SZ];           /* as the game's RAM holds them: L in the high half */
static uint32_t in_w, in_rel;            /* frames written (game) / no longer needed (player) */
static float win[NW];
static float ola[HS][2];
static int inited, running, first;
static uint64_t pos_fp;                  /* where the stretch says: frames << 16 */
static uint32_t nat;                     /* where the piece before goes on */
static float level_avg = TARGET, ratio = 1.0f, r_game = 1.0f, target = TARGET;
static uint64_t push_last;
static uint32_t gap_max;                 /* us: the longest wait between two lots of the game's sound */
static uint32_t hist[HIST], hn, hi;      /* frames written, at the last steps */

static uint32_t st_steps, st_dry, st_restarts, st_splices, st_dropped, st_skips;
static uint64_t st_us;
static float st_rmin = 99.0f, st_rmax, st_lmin = 1e9f, st_tmax;
static double st_rsum;

static inline uint32_t ld(const uint32_t* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void st(uint32_t* p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

void aout_push(const uint32_t* f, uint32_t n) {
    uint64_t now = plat_time_us();
    if (push_last && now - push_last > gap_max) gap_max = (uint32_t)(now - push_last);
    push_last = now;
    uint32_t w = in_w, room = IN_SZ - (w - ld(&in_rel));
    if (n > room) { st_dropped += n - room; n = room; }
    for (uint32_t i = 0; i < n; i++) in_buf[(w + i) & (IN_SZ - 1)] = f[i];
    st(&in_w, w + n);
}

static inline float mono(uint32_t i) { uint32_t v = in_buf[i & (IN_SZ - 1)]; return (float)((int16_t)(v >> 16) + (int16_t)v); }
static inline float score(float c, float e) { return e > 1.0f ? c * fabsf(c) / e : 0.0f; }

/* The piece in [lo, hi] whose start best matches the natural continuation's (normalized
 * correlation of the mono sound): first on sums of 8 frames, then frame by frame near the best. */
static uint32_t search(uint32_t lo, uint32_t hi, uint32_t from) {
    static float t[HS / DEC], d[(2 * DELTA + HS) / DEC + 1], tf[HS / 2], df[HS + 2 * DEC];
    uint32_t span = hi - lo, nd = (span + HS) / DEC;
    for (int j = 0; j < HS / DEC; j++) {
        float s = 0;
        for (int k = 0; k < DEC; k++) s += mono(from + (uint32_t)(j * DEC + k));
        t[j] = s;
    }
    for (uint32_t j = 0; j < nd; j++) {
        float s = 0;
        for (int k = 0; k < DEC; k++) s += mono(lo + j * DEC + (uint32_t)k);
        d[j] = s;
    }
    float best = -1e30f;
    uint32_t bj = 0;
    for (uint32_t j = 0; j + HS / DEC <= nd; j++) {
        float c = 0, e = 0;
        for (int k = 0; k < HS / DEC; k++) { float x = d[j + (uint32_t)k]; c += t[k] * x; e += x * x; }
        float s = score(c, e);
        if (s > best) { best = s; bj = j; }
    }
    uint32_t pc = lo + bj * DEC;
    uint32_t a = pc - lo >= DEC - 1 ? pc - (DEC - 1) : lo, b = hi - pc >= DEC - 1 ? pc + (DEC - 1) : hi;
    for (int k = 0; k < HS / 2; k++) tf[k] = mono(from + (uint32_t)(2 * k));
    for (uint32_t k = 0; k < b - a + HS; k++) df[k] = mono(a + k);
    best = -1e30f;
    uint32_t bp = pc;
    for (uint32_t p = a; p <= b; p++) {
        float c = 0, e = 0;
        const float* x = df + (p - a);
        for (int k = 0; k < HS / 2; k++) { float v = x[2 * k]; c += tf[k] * v; e += v * v; }
        float s = score(c, e);
        if (s > best) { best = s; bp = p; }
    }
    return bp;
}

/* rounded half away from zero; inline (lrintf is a library call on the PSP) */
static inline int16_t clamp16f(float v) {
    v += v >= 0.0f ? 0.5f : -0.5f;
    return v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : (int16_t)(int)v;
}

static void step(int16_t* out) {
    uint32_t w = ld(&in_w);
    st_steps++;
    hist[hi] = w; hi = (hi + 1) % HIST;
    if (hn < HIST) hn++;
    if (hn > 16) {                                              /* the game's sound per step, over up to 1 s */
        float got = (float)(w - hist[(hi + HIST - hn) % HIST]) / (float)(hn - 1);
        r_game = got > (float)HS / R_MAX ? (float)HS / got : R_MAX;
    }
    if (!running) {
        uint32_t have = w - in_rel;                            /* 96 ms: the stretch builds up the rest of the aim */
        if (have < TARGET) { memset(out, 0, HS * 4); return; }
        if (have > (uint32_t)target + HS) { in_rel = w - (uint32_t)target; st(&in_rel, in_rel); }   /* not later than the aim */
        running = 1; first = 1; st_restarts++;
        hn = 0;                                                 /* the pause is not the game's speed */
        nat = in_rel;
        pos_fp = (uint64_t)nat << 16;
        memset(ola, 0, sizeof(ola));
    }
    uint32_t p0 = (uint32_t)(pos_fp >> 16);
    if ((int32_t)(w - p0) > 2 * TARGET_MAX) {                   /* far too much waiting: skip, cross-faded */
        p0 = w - (uint32_t)target;
        pos_fp = (uint64_t)p0 << 16;
        st_skips++;
    }
    if ((int32_t)(w - (p0 + DELTA + NW)) < 0) {               /* dry: the tail fades out */
        for (int i = 0; i < HS; i++) { out[2 * i] = clamp16f(ola[i][0]); out[2 * i + 1] = clamp16f(ola[i][1]); }
        running = 0; st_dry++;
        target += 1024.0f;
        if (target > TARGET_MAX) target = TARGET_MAX;
        level_avg = target;
        st(&in_rel, nat);                                       /* it goes on from there */
        return;
    }
    uint32_t p;
    if (first || ((int32_t)(nat - (p0 - DELTA)) >= 0 && (int32_t)(p0 + DELTA - nat) >= 0)) p = nat;
    else {
        uint32_t lo = p0 - DELTA;
        if ((int32_t)(lo - in_rel) < 0) lo = in_rel;
        p = search(lo, p0 + DELTA, nat);
        st_splices++;
    }
    first = 0;
    for (int i = 0; i < HS; i++) {
        uint32_t v = in_buf[(p + (uint32_t)i) & (IN_SZ - 1)];
        out[2 * i] = clamp16f(ola[i][0] + win[i] * (float)(int16_t)(v >> 16));
        out[2 * i + 1] = clamp16f(ola[i][1] + win[i] * (float)(int16_t)v);
    }
    for (int i = 0; i < HS; i++) {
        uint32_t v = in_buf[(p + HS + (uint32_t)i) & (IN_SZ - 1)];
        ola[i][0] = win[HS + i] * (float)(int16_t)(v >> 16);
        ola[i][1] = win[HS + i] * (float)(int16_t)v;
    }
    nat = p + HS;
    float level = (float)(int32_t)(w - p0);
    if (level < st_lmin) st_lmin = level;
    level_avg += (level - level_avg) * (1.0f / 8.0f);
    if (target > TARGET) target -= 1.6f;                        /* 32 ms less every 10 s */
    if (target > st_tmax) st_tmax = target;
    float e = (target - level_avg) / target;
    ratio = r_game * (1.0f + KP * e);
    if (ratio > R_MAX) ratio = R_MAX;
    if (ratio < R_MIN) ratio = R_MIN;
    if (ratio < st_rmin) st_rmin = ratio;
    if (ratio > st_rmax) st_rmax = ratio;
    st_rsum += ratio;
    pos_fp += (uint64_t)((float)HS * 65536.0f / ratio);
    uint32_t rel = (uint32_t)(pos_fp >> 16) - DELTA;
    if ((int32_t)(nat - rel) < 0) rel = nat;
    if ((int32_t)(rel - in_rel) > 0) st(&in_rel, rel);
}

void aout_pull(int16_t* out, uint32_t n) {
    static int16_t left[HS * 2];
    static uint32_t nleft;
    uint64_t t0 = plat_time_us();
    if (!inited) {
        for (int i = 0; i < NW; i++) win[i] = 0.5f - 0.5f * cosf(6.28318530718f * (float)i / (float)NW);
        inited = 1;
    }
    while (n) {
        if (!nleft) { step(left); nleft = HS; }
        uint32_t k = n < nleft ? n : nleft;
        memcpy(out, left + (HS - nleft) * 2, k * 4);
        out += k * 2; n -= k; nleft -= k;
    }
    st_us += plat_time_us() - t0;
}

void aout_report(void) {
    if (!st_steps) return;
    LOGI(LOG_PERF, "sound out: %u steps of 16 ms (stretch %.2f..%.2f, mean %.3f; game sound waiting at least %.0f ms, aim up to %.0f ms; the game's sound came at most %u ms apart), %u pieces moved to fit, %u times ran dry, %u starts, %u skips, %u frames dropped (buffer full); %.2f ms of CPU per second of sound",
         (unsigned)st_steps, (double)(st_rmax ? st_rmin : 0), (double)st_rmax, st_steps ? st_rsum / st_steps : 0.0,
         st_lmin < 1e8f ? (double)st_lmin / 32.0 : 0.0, (double)st_tmax / 32.0, (unsigned)(gap_max / 1000), (unsigned)st_splices, (unsigned)st_dry, (unsigned)st_restarts, (unsigned)st_skips, (unsigned)st_dropped,
         (double)st_us / 1000.0 / ((double)st_steps * HS / 32000.0));
    st_steps = st_dry = st_restarts = st_splices = st_dropped = st_skips = 0;
    st_us = 0; st_rsum = 0; st_rmin = 99.0f; st_rmax = 0; st_lmin = 1e9f; st_tmax = 0; gap_max = 0;
}
