/* The game's audio microcode (NAudio, rsp/aspMain.cpp) rewritten as plain C, command by command,
 * from its RSP code: same results bit for bit, at a fraction of the cost of running the recompiled
 * microcode on an emulated vector unit. No OS calls: it runs on the PSP's Media Engine.
 *
 * It works on the same DMEM as the microcode (rsp_dmem, in the game RAM's layout), so the two can
 * run in turn, and keeps the microcode's order of loads and stores wherever buffers may overlap.
 * A command it does not reproduce exactly (an unaligned vector buffer, an unknown opcode) makes it
 * return AUD_HLE_FALLBACK: the caller restores DMEM and runs the task on the microcode instead.
 * MT_AUDIO=check (audio.c) runs both on every task and compares everything they write.
 *
 * DMEM map (microcode data at 0, loaded per task): 0x20 nibble masks, 0x40 ones, 0x50 constants,
 * 0x60-0x9F lane selectors, 0xA0 envelope ramp, 0xB0 resample filter (64 x 4), 0x2B0 command
 * list chunk (0x140 bytes), 0x3F0 ADPCM codebook, 0x4F0 buffers (command addresses are relative
 * to it), 0x9D0/0xB40/0xCB0/0xE20 dry L/R and wet L/R (0x170 bytes each), 0xFA0 state (resample
 * 16 bytes, envelope mixer 0x50), 0xFE0 volumes (SETVOL), 0xFC0 the OSTask at start. */
#include <stdint.h>
#include <string.h>
#include "audio_rsp.h"

#define D8(a)   rsp_dmem[((a) & 0xFFF) ^ 3]
#define D16(a)  (*(int16_t*)(void*)(rsp_dmem + (((a) & 0xFFE) ^ 2)))
#define DU16(a) (*(uint16_t*)(void*)(rsp_dmem + (((a) & 0xFFE) ^ 2)))
#define BUF     0x4F0u
#define COUNT   0x170u              /* bytes per buffer (184 samples) for the fixed-size commands */

static inline int32_t clamp16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }
/* VMULF: (a*b*2 + 0x8000) >> 16, saturated (only -32768 * -32768 overflows) */
static inline int32_t mulf(int32_t a, int32_t b) { int32_t r = (a * b + 0x4000) >> 15; return r > 32767 ? 32767 : r; }
/* VMULF by 0x7FFF then VMACF: (old*0x7FFF*2 + 0x8000 + in*g*2) >> 16, saturated. The sum fits in
 * 32 bits for every 16-bit input. */
static inline int32_t mixf(int32_t old, int32_t in, int32_t g) { return clamp16((old * 0x7FFF + in * g + 0x4000) >> 15); }
static inline uint32_t dw(uint32_t a) {   /* lw at any DMEM address */
    return (uint32_t)D8(a) << 24 | (uint32_t)D8(a + 1) << 16 | (uint32_t)D8(a + 2) << 8 | D8(a + 3);
}

/* ---- ADPCM (op 1): w0 state address; w1 flags 28-31, bytes out 16-27, input offset 12-15, output 0-11 */

static __attribute__((noinline)) int adpcm(uint32_t w0, uint32_t w1) {
    uint32_t flags = w1 >> 28, in = BUF + ((w1 >> 12) & 0xF), out = BUF + (w1 & 0xFFF), state = w0 & 0xFFFFFF;
    int32_t count = (int32_t)((w1 >> 16) & 0xFFF);
    if (out & 15) return 0;
    if (flags & 1) { for (int i = 0; i < 32; i += 2) D16(out + i) = 0; }
    else rsp_dma_read(out, (flags & 2) ? dw(0xE) : state, 0x1F);
    int32_t p6 = D16(out + 0x1C), p7 = D16(out + 0x1E);
    uint32_t o = out + 0x20;
    if (count > 0) {
        uint8_t fr[9];
        for (int k = 0; k < 9; k++) fr[k] = D8(in + k);
        do {
            aud_stats.adpcm_frames++;
            int32_t hdr = fr[0], scale = hdr >> 4;
            uint32_t book = 0x3F0 + (hdr & 0xF) * 0x20;
            int32_t b1[8], b2[8], r[16], s[16];
            for (int i = 0; i < 8; i++) { b1[i] = D16(book + 2 * i); b2[i] = D16(book + 0x10 + 2 * i); }
            for (int i = 0; i < 8; i++) {
                int32_t hi = fr[1 + i] >> 4, lo = fr[1 + i] & 15;
                hi = (int32_t)(int16_t)(hi << 12); lo = (int32_t)(int16_t)(lo << 12);
                if (scale < 12) { hi >>= 12 - scale; lo >>= 12 - scale; }
                r[2 * i] = hi; r[2 * i + 1] = lo;
            }
            for (int h = 0; h < 2; h++) {
                const int32_t* rr = r + 8 * h;
                for (int i = 0; i < 8; i++) {
                    uint32_t acc = (uint32_t)(b1[i] * p6) + (uint32_t)(b2[i] * p7) + (uint32_t)(rr[i] * 2048);
                    for (int j = 0; j < i; j++) acc += (uint32_t)(b2[i - 1 - j] * rr[j]);
                    s[8 * h + i] = clamp16((int32_t)acc >> 11);
                }
                p6 = s[8 * h + 6]; p7 = s[8 * h + 7];
            }
            /* the microcode reads the next frame before it stores this one */
            in += 9;
            for (int k = 0; k < 9; k++) fr[k] = D8(in + k);
            for (int i = 0; i < 16; i++) D16(o + 2 * i) = (int16_t)s[i];
            o += 0x20;
            count -= 0x20;
        } while (count > 0);
    }
    rsp_dma_write(o - 0x20, state, 0x1F);
    return 1;
}

/* ---- RESAMPLE (op 5): w0 state address; w1 flags 30-31 (any: start), pitch 14-29 (Q1.15), input
 * offset 2-13, 0-1 output (0: 0x4F0, else 0x660). 184 outputs, 4-tap filter from the 0xB0 table. */
static __attribute__((noinline)) int resample(uint32_t w0, uint32_t w1) {
    uint32_t state = w0 & 0xFFFFFF, inaddr = 0x4E8 + ((w1 >> 2) & 0xFFF), pitch = (w1 >> 14) & 0xFFFF;
    uint32_t out = (w1 & 3) ? 0x660 : BUF;
    if (inaddr & 1) return 0;
    /* every window must stay below the scratch the microcode writes at 0xFB0 */
    if (inaddr + 2 * ((0xFFFFu + 2u * 192u * pitch) >> 16) + 8 > 0xFB0) return 0;
    int32_t hist[4] = { 0, 0, 0, 0 };
    uint32_t frac = 0;
    if (!(w1 >> 30)) {
        rsp_dma_read(0xFA0, state, 0xF);
        for (int k = 0; k < 4; k++) hist[k] = D16(0xFA0 + 2 * k);
        frac = DU16(0xFA8);
    }
    for (int k = 0; k < 4; k++) D16(inaddr + 2 * k) = (int16_t)hist[k];
    aud_stats.resample_groups += 23;
    /* The positions are frac + 2*n*pitch (16.16) for outputs n = 0..183 (the microcode steps them
     * by groups of 8 from the last one, which adds up to the same). When the output does not overlap
     * the input window, the window is read once into a plain array and each output is 4 products. */
    uint32_t win_end = inaddr + 2 * ((0xFFFFu + 2u * 192u * pitch) >> 16) + 8;
    if (out >= win_end || out + 2 * 184 <= inaddr) {
        int16_t lin[400];
        aud_stats.resample_fast += 23;
        uint32_t nlin = (win_end - inaddr) / 2;
        for (uint32_t j = 0; j < nlin; j++) lin[j] = D16(inaddr + 2 * j);
        const uint32_t* cw = (const uint32_t*)(const void*)rsp_dmem;   /* coefficients: 2 aligned words */
        uint32_t pos = frac, step = 2u * pitch;
        for (int n = 0; n < 184; n++, pos += step) {
            const int16_t* x = lin + (pos >> 16);
            uint32_t c = (0xB0u + ((pos & 0xFFFFu) >> 10) * 8u) >> 2;
            uint32_t c01 = cw[c], c23 = cw[c + 1];
            int32_t s01 = clamp16(mulf(x[0], (int32_t)c01 >> 16) + mulf(x[1], (int16_t)c01));
            int32_t s23 = clamp16(mulf(x[2], (int32_t)c23 >> 16) + mulf(x[3], (int16_t)c23));
            D16(out + 2 * n) = (int16_t)clamp16(s01 + s23);
        }
        for (int i = 0; i < 8; i++) {      /* the microcode's scratch: the next group's addresses */
            uint32_t q = frac + (2u * (184u + (uint32_t)i)) * pitch;
            D16(0xFB0 + 2 * i) = (int16_t)((inaddr + 2 * (q >> 16)) & 0xFFFF);
            D16(0xFC0 + 2 * i) = (int16_t)(0xB0 + ((q & 0xFFFF) >> 10) * 8);
        }
        uint32_t q0 = frac + 2u * 184u * pitch, a0 = (inaddr + 2 * (q0 >> 16)) & 0xFFFF;
        int32_t h0 = D16(a0), h1 = D16(a0 + 2), h2 = D16(a0 + 4), h3 = D16(a0 + 6);
        D16(0xFA0) = (int16_t)h0; D16(0xFA2) = (int16_t)h1; D16(0xFA4) = (int16_t)h2; D16(0xFA6) = (int16_t)h3;
        DU16(0xFA8) = (uint16_t)(q0 & 0xFFFF);
        rsp_dma_write(0xFA0, state, 0xF);
        return 1;
    }
    uint32_t addr[8], coef[8], fr[8], ip[8];
    for (int i = 0; i < 8; i++) {
        uint32_t acc = frac + 2u * i * pitch;
        ip[i] = acc >> 16; fr[i] = acc & 0xFFFF;
    }
    for (int g = 0; g < 23; g++) {
        for (int i = 0; i < 8; i++) { addr[i] = (inaddr + 2 * ip[i]) & 0xFFFF; coef[i] = 0xB0 + (fr[i] >> 10) * 8; }
        int32_t o[8];
        for (int i = 0; i < 8; i++) {
            uint32_t a = addr[i], c = coef[i];
            int32_t s01 = clamp16(mulf(D16(a), D16(c)) + mulf(D16(a + 2), D16(c + 2)));
            int32_t s23 = clamp16(mulf(D16(a + 4), D16(c + 4)) + mulf(D16(a + 6), D16(c + 6)));
            o[i] = clamp16(s01 + s23);
        }
        uint32_t base = (ip[7] << 16) + fr[7];
        for (int i = 0; i < 8; i++) {
            uint32_t acc = base + (2u * i + 2u) * pitch;
            ip[i] = acc >> 16; fr[i] = acc & 0xFFFF;
        }
        for (int i = 0; i < 8; i++) D16(out + 16 * g + 2 * i) = (int16_t)o[i];
    }
    /* the microcode's scratch (the next group's addresses) and the state */
    for (int i = 0; i < 8; i++) {
        D16(0xFB0 + 2 * i) = (int16_t)((inaddr + 2 * ip[i]) & 0xFFFF);
        D16(0xFC0 + 2 * i) = (int16_t)(0xB0 + (fr[i] >> 10) * 8);
    }
    uint32_t a0 = (inaddr + 2 * ip[0]) & 0xFFFF;
    int32_t h0 = D16(a0), h1 = D16(a0 + 2), h2 = D16(a0 + 4), h3 = D16(a0 + 6);
    D16(0xFA0) = (int16_t)h0; D16(0xFA2) = (int16_t)h1; D16(0xFA4) = (int16_t)h2; D16(0xFA6) = (int16_t)h3;
    DU16(0xFA8) = (uint16_t)fr[0];
    rsp_dma_write(0xFA0, state, 0xF);
    return 1;
}

/* ---- ENVMIXER (op 3): w0 bit 16 start, 0-15 right start volume; w1 state address. Input 0x4F0,
 * mixed into dry L/R and wet L/R with 32-bit volumes ramped once per 8 samples. Volumes (0xFE0):
 * 0 left target, 1:2 left rate, 3 right target, 4:5 right rate, 6 dry gain, 7 wet gain; 0xFF0 the
 * left start volume. */
static inline int32_t sat_hi(int64_t acc) {     /* VMADH/VMADM result: the middle 16 bits, saturated */
    int64_t v = acc >> 16;
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int32_t)v;
}
static inline uint32_t sat_lo(int64_t acc) {    /* VMADN result: the low 16 bits, or 0 / 0xFFFF out of range */
    int64_t v = acc >> 16;
    return v > 32767 ? 0xFFFF : v < -32768 ? 0 : (uint32_t)(acc & 0xFFFF);
}
/* dst = dst*0x7FFF + x*g with the microcode's rounding: (old*0x7FFF*2 + 0x8000 + x*g*2) >> 16 is
 * old + ((x*g - old + 0x4000) >> 15) exactly (old*0x8000 is a multiple of 2^15): one multiply. */
#define MIX(o, x, g) clamp16((o) + (((x) * (g) - (o) + 0x4000) >> 15))

/* Mixes in[0..n) (samples at DMEM address pin, n a multiple of 8) into one buffer (pd), each buffer
 * on its own (the four never overlap the input or each other). Two samples per 32-bit word, the
 * first in the high half. Gains per lane (sample index & 7) while the volumes ramp; one gain when
 * all lanes agree (the volumes reached their target, and always the wet buffers while the wet gain
 * is 0); with gain 0, MIX is old + ((0x4000 - old) >> 15): old - 1 above 16384, old + 1 at -16384
 * or below, unchanged in between, so only out-of-range samples are touched. */
static void envmix_lanes(uint32_t pin, uint32_t pd, int n, const int32_t* g) {
    const uint32_t* in = (const uint32_t*)(const void*)(rsp_dmem + pin);
    uint32_t* d = (uint32_t*)(void*)(rsp_dmem + pd);
    for (int k = 0; k < n / 2; k++) {
        int l = (2 * k) & 7;
        uint32_t xw = in[k], w = d[k];
        int32_t o0 = MIX((int32_t)w >> 16, (int32_t)xw >> 16, g[l]), o1 = MIX((int16_t)w, (int16_t)xw, g[l + 1]);
        d[k] = (uint32_t)o0 << 16 | (uint16_t)o1;
    }
}
static void envmix_one(uint32_t pin, uint32_t pd, int n, int32_t g) {
    const uint32_t* in = (const uint32_t*)(const void*)(rsp_dmem + pin);
    uint32_t* d = (uint32_t*)(void*)(rsp_dmem + pd);
    for (int k = 0; k < n / 2; k++) {
        uint32_t xw = in[k], w = d[k];
        int32_t o0 = MIX((int32_t)w >> 16, (int32_t)xw >> 16, g), o1 = MIX((int16_t)w, (int16_t)xw, g);
        d[k] = (uint32_t)o0 << 16 | (uint16_t)o1;
    }
}
static void envmix_zero(uint32_t pd, int n) {
    uint32_t* d = (uint32_t*)(void*)(rsp_dmem + pd);
    for (int k = 0; k < n / 2; k++) {
        uint32_t w = d[k];
        int32_t o0 = (int32_t)w >> 16, o1 = (int16_t)w;
        /* both in -16383..16384 <=> both offsets below 2^15 <=> their OR is */
        if (__builtin_expect(((uint32_t)(o0 + 16383) | (uint32_t)(o1 + 16383)) > 32767u, 0)) {
            o0 += o0 > 16384 ? -1 : o0 <= -16384 ? 1 : 0;
            o1 += o1 > 16384 ? -1 : o1 <= -16384 ? 1 : 0;
            d[k] = (uint32_t)o0 << 16 | (uint16_t)o1;
        }
    }
}
static void envmix_buf(uint32_t pin, uint32_t pd, int n, const int32_t* g) {
    int same = 1;
    for (int i = 1; i < 8; i++) same &= g[i] == g[0];
    if (!same) envmix_lanes(pin, pd, n, g);
    else if (g[0]) envmix_one(pin, pd, n, g[0]);
    else { envmix_zero(pd, n); aud_stats.envmix_zero += n / 8; }
}
static void envmix_run(uint32_t pin, uint32_t pdl, uint32_t pdr, uint32_t pwl, uint32_t pwr, int n,
                       const int32_t* gld, const int32_t* glw, const int32_t* grd, const int32_t* grw) {
    envmix_buf(pin, pdl, n, gld);
    envmix_buf(pin, pdr, n, grd);
    envmix_buf(pin, pwl, n, glw);
    envmix_buf(pin, pwr, n, grw);
}

static __attribute__((noinline)) int envmixer(uint32_t w0, uint32_t w1) {
    uint32_t state = w1 & 0xFFFFFF;
    int init = (w0 >> 16) & 1;
    int32_t lh[8], rh[8];
    uint32_t ll[8], rl[8];
    if (!init) {
        rsp_dma_read(0xFA0, state, 0x4F);
        for (int i = 0; i < 8; i++) { lh[i] = D16(0xFA0 + 2 * i); ll[i] = DU16(0xFB0 + 2 * i); rh[i] = D16(0xFC0 + 2 * i); rl[i] = DU16(0xFD0 + 2 * i); }
    }
    int32_t p[8];
    for (int i = 0; i < 8; i++) p[i] = D16(0xFE0 + 2 * i);
    const int left_up = p[1] >= 0, right_up = p[4] >= 0;
    const uint32_t lrate = (uint16_t)p[2], rrate = (uint16_t)p[5];
    uint32_t pin = BUF, pdl = 0x9D0, pdr = 0xB40, pwl = 0xCB0, pwr = 0xE20;
    int32_t gld[8], glw[8], grd[8], grw[8];
    int groups = 23;
    aud_stats.envmix_groups += 23;
#define CLAMP_L(i) lh[i] = left_up ? (lh[i] < p[0] ? lh[i] : p[0]) : (lh[i] >= p[0] ? lh[i] : p[0])
#define CLAMP_R(i) rh[i] = right_up ? (rh[i] < p[3] ? rh[i] : p[3]) : (rh[i] >= p[3] ? rh[i] : p[3])
#define GAINS() for (int i = 0; i < 8; i++) { gld[i] = mulf(lh[i], p[6]); glw[i] = mulf(lh[i], p[7]); grd[i] = mulf(rh[i], p[6]); grw[i] = mulf(rh[i], p[7]); }
#define STEP() do { envmix_run(pin, pdl, pdr, pwl, pwr, 8, gld, glw, grd, grw); pin += 16; pdl += 16; pdr += 16; pwl += 16; pwr += 16; } while (0)
    if (init) {
        int32_t sl = D16(0xFF0), sr = (int16_t)(w0 & 0xFFFF);
        for (int i = 0; i < 8; i++) {
            int64_t ramp = DU16(0xA0 + 2 * i);
            int64_t al = (int64_t)((ramp * (uint16_t)p[2]) >> 16) + ramp * p[1] + ((int64_t)sl << 16);
            int64_t ar = (int64_t)((ramp * (uint16_t)p[5]) >> 16) + ramp * p[4] + ((int64_t)sr << 16);
            lh[i] = sat_hi(al); ll[i] = sat_lo(al);
            rh[i] = sat_hi(ar); rl[i] = sat_lo(ar);
            CLAMP_L(i); CLAMP_R(i);
        }
        GAINS(); STEP();
        groups--;
    }
    for (int i = 0; i < 8; i++) {           /* VADDC low, VADD high with the carry (saturated) */
        uint32_t s = ll[i] + lrate;
        ll[i] = s & 0xFFFF; lh[i] = clamp16(lh[i] + p[1] + (int32_t)(s >> 16));
    }
    /* Once every lane sits on its target (or the rates are 0), the volumes no longer change (the
     * ramp only pushes them back onto the target): the gains are then fixed for the rest. */
    const int l_still = p[1] == 0 && p[2] == 0, r_still = p[4] == 0 && p[5] == 0;
    while (groups) {
        int steady = 1;
        for (int i = 0; i < 8; i++) {
            uint32_t s = rl[i] + rrate;
            rl[i] = s & 0xFFFF; rh[i] = clamp16(rh[i] + p[4] + (int32_t)(s >> 16));
            CLAMP_L(i); CLAMP_R(i);
            steady &= (l_still || lh[i] == p[0]) && (r_still || rh[i] == p[3]);
        }
        GAINS();
        if (steady) {
            /* the rest in one go; the low halves still count, for the state */
            envmix_run(pin, pdl, pdr, pwl, pwr, 8 * groups, gld, glw, grd, grw);
            for (int i = 0; i < 8; i++) {
                ll[i] = (ll[i] + (uint32_t)(groups - 1) * lrate) & 0xFFFF;
                rl[i] = (rl[i] + (uint32_t)(groups - 1) * rrate) & 0xFFFF;
            }
            groups = 0;
            break;
        }
        STEP();
        if (--groups) {
            for (int i = 0; i < 8; i++) {
                uint32_t s = ll[i] + lrate;
                ll[i] = s & 0xFFFF; lh[i] = clamp16(lh[i] + p[1] + (int32_t)(s >> 16));
            }
        }
    }
#undef STEP
#undef GAINS
#undef CLAMP_L
#undef CLAMP_R
    /* the state as the microcode leaves it: the last group's volumes */
    for (int i = 0; i < 8; i++) {
        D16(0xFA0 + 2 * i) = (int16_t)lh[i]; DU16(0xFB0 + 2 * i) = (uint16_t)ll[i];
        D16(0xFC0 + 2 * i) = (int16_t)rh[i]; DU16(0xFD0 + 2 * i) = (uint16_t)rl[i]; D16(0xFE0 + 2 * i) = (int16_t)p[i];
    }
    rsp_dma_write(0xFA0, state, 0x4F);
    return 1;
}

/* ---- MIXER (op 12): w0 gain (low 16); w1 source 16-31, destination 0-15. dst = dst*0x7FFF + src*gain.
 * The microcode loads the next 8 samples of both before it stores the current 8. */
static __attribute__((noinline)) int mixer(uint32_t w0, uint32_t w1) {
    int32_t gain = (int16_t)(w0 & 0xFFFF);
    uint32_t dst = BUF + (w1 & 0xFFFF), src = BUF + (w1 >> 16);
    if ((dst | src) & 15) return 0;
    int32_t d[8], s[8];
    aud_stats.mixer_groups += 23;
    for (int i = 0; i < 8; i++) { d[i] = D16(dst + 2 * i); s[i] = D16(src + 2 * i); }
    for (int g = 0; g < 23; g++) {
        int32_t o[8];
        for (int i = 0; i < 8; i++) o[i] = mixf(d[i], s[i], gain);
        for (int i = 0; i < 8; i++) { d[i] = D16(dst + 16 + 2 * i); s[i] = D16(src + 16 + 2 * i); }
        for (int i = 0; i < 8; i++) D16(dst + 2 * i) = (int16_t)o[i];
        dst += 16; src += 16;
    }
    return 1;
}

/* One audio task: the microcode's data and the task are in DMEM already (aud_run_task). */
int aud_hle_task(const uint32_t task[16]) {
    int32_t remaining = (int32_t)task[13];
    uint32_t dram = task[12];
    while (remaining > 0) {
        int32_t chunk = remaining - 0x140 > 0 ? 0x140 : remaining;
        rsp_dma_read(0x2B0, dram, (uint32_t)chunk - 1);
        for (uint32_t c = 0x2B0; chunk > 0; c += 8, chunk -= 8) {
            uint32_t w0 = *(uint32_t*)(void*)(rsp_dmem + c), w1 = *(uint32_t*)(void*)(rsp_dmem + c + 4);   /* aligned words */
            remaining -= 8; dram += 8;
            aud_stats.cmds++;
            switch ((w0 >> 24) & 0x7F) {
            case 0: break;
            case 1: if (!adpcm(w0, w1)) return AUD_HLE_FALLBACK; break;
            case 2: {                                       /* CLEARBUFF: w0 dmem, w1 bytes (16 at least) */
                uint32_t a = BUF + (w0 & 0xFFFF);
                int32_t n = (int32_t)(w1 & 0xFFFF);
                do { for (int i = 0; i < 16; i++) D8(a + i) = 0; a += 16; n -= 16; } while (n > 0);
                break;
            }
            case 3: if (!envmixer(w0, w1)) return AUD_HLE_FALLBACK; break;
            case 4: case 6: {                               /* LOADBUFF / SAVEBUFF: w0 bytes 12-23, dmem 0-11 */
                uint32_t n = (w0 >> 12) & 0xFFF;
                if (!n) break;
                if (((w0 >> 24) & 0x7F) == 4) rsp_dma_read(BUF + (w0 & 0xFFF), w1 & 0xFFFFFF, n - 1);
                else rsp_dma_write(BUF + (w0 & 0xFFF), w1 & 0xFFFFFF, n - 1);
                break;
            }
            case 5: if (!resample(w0, w1)) return AUD_HLE_FALLBACK; break;
            case 9: {                                       /* SETVOL */
                uint32_t f = (w0 >> 16) & 0xFFFF;
                uint32_t at = !(f & 4) ? 0xFE0 : !(f & 2) ? 0xFE6 : 0xFEC;
                if (at == 0xFEC) { DU16(0xFF0) = (uint16_t)w0; DU16(0xFEC) = (uint16_t)(w1 >> 16); DU16(0xFEE) = (uint16_t)w1; }
                else { DU16(at) = (uint16_t)w0; DU16(at + 2) = (uint16_t)(w1 >> 16); DU16(at + 4) = (uint16_t)w1; }
                break;
            }
            case 10: {                                      /* DMEMMOVE: 16 bytes at a time (loaded, then stored) */
                uint32_t a = BUF + (w0 & 0xFFFF), b = BUF + (w1 >> 16);
                int32_t n = (int32_t)(w1 & 0xFFFF);
                do {
                    uint8_t t[16];
                    for (int i = 0; i < 16; i++) t[i] = D8(a + i);
                    for (int i = 0; i < 16; i++) D8(b + i) = t[i];
                    a += 16; b += 16; n -= 16;
                } while (n > 0);
                break;
            }
            case 11: {                                      /* LOADADPCM: codebook to 0x3F0 */
                uint32_t n = w0 & 0xFFFF;
                if (!n || n > 0xB00) return AUD_HLE_FALLBACK;
                rsp_dma_read(0x3F0, w1 & 0xFFFFFF, n - 1);
                break;
            }
            case 12: if (!mixer(w0, w1)) return AUD_HLE_FALLBACK; break;
            case 13:                                        /* INTERLEAVE dry L/R into 0x4F0 */
                for (uint32_t i = 0; i < COUNT; i += 2) {
                    D16(BUF + 2 * i) = D16(0x9D0 + i);
                    D16(BUF + 2 * i + 2) = D16(0xB40 + i);
                }
                break;
            case 14: DU16(0xFEA) = (uint16_t)w1; break;     /* jumps into SETVOL's last store */
            case 15: {                                      /* SETLOOP: a word at DMEM 0xE */
                uint32_t v = w1 & 0xFFFFFF;
                D8(0xE) = (uint8_t)(v >> 24); D8(0xF) = (uint8_t)(v >> 16); D8(0x10) = (uint8_t)(v >> 8); D8(0x11) = (uint8_t)v;
                break;
            }
            default: return AUD_HLE_FALLBACK;
            }
        }
    }
    return 0;
}
