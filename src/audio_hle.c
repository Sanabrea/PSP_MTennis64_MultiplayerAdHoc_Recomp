/* The game's audio microcode (NAudio, rsp/aspMain.cpp) rewritten as plain C, command by command,
 * from its RSP code: same results bit for bit, at a fraction of the cost of running the recompiled
 * microcode on an emulated vector unit. No OS calls: it runs on the PSP's Media Engine.
 *
 * It works on the same DMEM as the microcode (rsp_dmem, in the game RAM's layout), so the two can
 * run in turn, and keeps the microcode's order of loads and stores wherever buffers may overlap.
 * A command it does not reproduce exactly (an unaligned vector buffer, an unknown opcode) is found
 * before the task runs (aud_hle_ok): the caller runs that task on the microcode instead.
 * MT_AUDIO=check (audio.c) runs both on every task and compares everything they write.
 *
 * Written for the Media Engine's in-order core: two samples per 32-bit word where the buffers allow,
 * one pass over the input for the four envelope buffers, multiply-accumulate (madd) for ADPCM.
 *
 * DMEM map (microcode data at 0, loaded per task): 0x20 nibble masks, 0x40 ones, 0x50 constants,
 * 0x60-0x9F lane selectors, 0xA0 envelope ramp, 0xB0 resample filter (64 x 4), 0x2B0 command
 * list chunk (0x140 bytes), 0x3F0 ADPCM codebook, 0x4F0 buffers (command addresses are relative
 * to it), 0x9D0/0xB40/0xCB0/0xE20 dry L/R and wet L/R (0x170 bytes each), 0xFA0 state (resample
 * 16 bytes, envelope mixer 0x50), 0xFE0 volumes (SETVOL), 0xFC0 the OSTask at start. */
#include <stdint.h>
#include <string.h>
#include "audio_rsp.h"

/* dm: the function's copy of rsp_dmem */
#define D8(a)   dm[((a) & 0xFFF) ^ 3]
#define D16(a)  (*(int16_t*)(void*)(dm + (((a) & 0xFFE) ^ 2)))
#define DU16(a) (*(uint16_t*)(void*)(dm + (((a) & 0xFFE) ^ 2)))
#define DW(a)   (*(uint32_t*)(void*)(dm + ((a) & 0xFFC)))   /* the word at a (a multiple of 4): D16(a) high, D16(a + 2) low */
#define BUF     0x4F0u
#define COUNT   0x170u              /* bytes per buffer (184 samples) for the fixed-size commands */

static inline int32_t clamp16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }
/* VMULF: (a*b*2 + 0x8000) >> 16, saturated (only -32768 * -32768 overflows) */
static inline int32_t mulf(int32_t a, int32_t b) { int32_t r = (a * b + 0x4000) >> 15; return r > 32767 ? 32767 : r; }
/* dst*0x7FFF + x*g with the microcode's rounding (VMULF by 0x7FFF then VMACF): (old*0x7FFF*2 +
 * 0x8000 + x*g*2) >> 16 is old + ((x*g - old + 0x4000) >> 15) exactly (old*0x8000 is a multiple
 * of 2^15): one multiply. The sum fits in 32 bits for every 16-bit input. */
#define MIX(o, x, g) clamp16((o) + (((x) * (g) - (o) + 0x4000) >> 15))
static inline uint32_t dw(const uint8_t* dm, uint32_t a) {   /* lw at any DMEM address */
    return (uint32_t)D8(a) << 24 | (uint32_t)D8(a + 1) << 16 | (uint32_t)D8(a + 2) << 8 | D8(a + 3);
}
static inline uint32_t pack(int32_t hi, int32_t lo) { return (uint32_t)hi << 16 | (uint16_t)lo; }

/* ---- ADPCM (op 1): w0 state address; w1 flags 28-31, bytes out 16-27, input offset 12-15, output 0-11 */

/* output i of 8: the two previous outputs through the book's two rows, the residual, and the
 * residuals before it through the second row; 32-bit sums (the low word of madd's 64) */
#ifdef __PSP__
/* q = v, made to depend on the previous output: the compiler then runs the eight sums one after the
 * other in the multiply unit (mult, then madd) instead of juggling eight 64-bit sums through it */
#define ADP_AFTER(q, v, prev) __asm__ ("" : "=r"(q) : "0"(v), "r"(prev))
#define ADP_OPAQUE(v) __asm__ ("" : "+r"(v))
#else
#define ADP_AFTER(q, v, prev) ((q) = (v), (void)(prev))
#define ADP_OPAQUE(v) ((void)0)
#endif
#define ADP_OUT(i) do { \
        int32_t q_; ADP_AFTER(q_, p6, prev); \
        int64_t a_ = (int64_t)b1[i] * q_; \
        a_ += (int64_t)b2[i] * p7; a_ += (int64_t)rr[i] * k2048; \
        _Pragma("GCC unroll 8") for (int j_ = 0; j_ < (i); j_++) a_ += (int64_t)b2[(i) - 1 - j_] * rr[j_]; \
        s[i] = prev = clamp16((int32_t)(uint32_t)a_ >> 11); } while (0)

static __attribute__((noinline)) int adpcm(uint32_t w0, uint32_t w1) {
    uint8_t* const dm = rsp_dmem;
    uint32_t flags = w1 >> 28, in = BUF + ((w1 >> 12) & 0xF), out = BUF + (w1 & 0xFFF), state = w0 & 0xFFFFFF;
    int32_t count = (int32_t)((w1 >> 16) & 0xFFF);
    if (flags & 1) { for (int i = 0; i < 32; i += 2) D16(out + i) = 0; }
    else rsp_dma_read(out, (flags & 2) ? dw(dm, 0xE) : state, 0x1F);
    int32_t p6 = D16(out + 0x1C), p7 = D16(out + 0x1E);
    uint32_t o = out + 0x20;
    if (count > 0) {
        uint32_t frames = 0;
        uint8_t fr[9];
        for (int k = 0; k < 9; k++) fr[k] = D8(in + k);
        do {
            frames++;
            int32_t hdr = fr[0], scale = hdr >> 4;
            uint32_t book = 0x3F0 + (hdr & 0xF) * 0x20;
            int32_t b1[8], b2[8], r[16], out16[16];
            for (int i = 0; i < 8; i += 2) {
                uint32_t x = DW(book + 2 * i), y = DW(book + 0x10 + 2 * i);
                b1[i] = (int32_t)x >> 16; b1[i + 1] = (int16_t)x; b2[i] = (int32_t)y >> 16; b2[i + 1] = (int16_t)y;
            }
            const int sh = scale < 12 ? 12 - scale : 0;
            int32_t k2048 = 2048;                   /* a register: one more madd, not a 64-bit shift */
            ADP_OPAQUE(k2048);
            for (int i = 0; i < 8; i++) {
                int32_t hi = (int32_t)(int16_t)((fr[1 + i] >> 4) << 12), lo = (int32_t)(int16_t)((fr[1 + i] & 15) << 12);
                r[2 * i] = hi >> sh; r[2 * i + 1] = lo >> sh;
            }
            for (int h = 0; h < 2; h++) {
                const int32_t* rr = r + 8 * h;
                int32_t* s = out16 + 8 * h;
                int32_t prev = p7;
                ADP_OUT(0); ADP_OUT(1); ADP_OUT(2); ADP_OUT(3); ADP_OUT(4); ADP_OUT(5); ADP_OUT(6); ADP_OUT(7);
                p6 = s[6]; p7 = s[7];
            }
            /* the microcode reads the next frame before it stores this one */
            in += 9;
            for (int k = 0; k < 9; k++) fr[k] = D8(in + k);
            for (int i = 0; i < 16; i += 2) DW(o + 2 * i) = pack(out16[i], out16[i + 1]);
            o += 0x20;
            count -= 0x20;
        } while (count > 0);
        aud_stats.adpcm_frames += frames;
    }
    rsp_dma_write(o - 0x20, state, 0x1F);
    return 1;
}
#undef ADP_OUT
#undef ADP_AFTER
#undef ADP_OPAQUE

/* ---- RESAMPLE (op 5): w0 state address; w1 flags 30-31 (any: start), pitch 14-29 (Q1.15), input
 * offset 2-13, 0-1 output (0: 0x4F0, else 0x660). 184 outputs, 4-tap filter from the 0xB0 table. */
static inline int32_t rs_tap(const int16_t* x, uint32_t c01, uint32_t c23) {
    int32_t s01 = clamp16(mulf(x[0], (int32_t)c01 >> 16) + mulf(x[1], (int16_t)c01));
    int32_t s23 = clamp16(mulf(x[2], (int32_t)c23 >> 16) + mulf(x[3], (int16_t)c23));
    return clamp16(s01 + s23);
}
/* The same when the table is tame (rs_table_tame): no coefficient -32768, so no product saturates,
 * and |c0|+|c1|, |c2|+|c3| at most 32767, so neither pair's sum leaves 16 bits (|mulf(x, c)| <= |c|
 * for every 16-bit x): only the last clamp is left. */
static inline int32_t rs_tap_tame(const int16_t* x, uint32_t c01, uint32_t c23) {
    int32_t s01 = ((x[0] * ((int32_t)c01 >> 16) + 0x4000) >> 15) + ((x[1] * (int16_t)c01 + 0x4000) >> 15);
    int32_t s23 = ((x[2] * ((int32_t)c23 >> 16) + 0x4000) >> 15) + ((x[3] * (int16_t)c23 + 0x4000) >> 15);
    return clamp16(s01 + s23);
}
static int rs_tame;                     /* per task: -1 not looked at yet, else rs_table_tame */
static int rs_table_fixed;              /* aud_hle_ok: no command of the task can write the table (0xB0-0x2AF); if one could, the task keeps every clamp */
static int rs_table_tame(const uint8_t* dm) {
    const uint32_t* cw = (const uint32_t*)(const void*)(dm + 0xB0);
    for (int k = 0; k < 128; k++) {
        int32_t hi = (int32_t)cw[k] >> 16, lo = (int16_t)cw[k];
        if (hi == -32768 || lo == -32768) return 0;
        if ((hi < 0 ? -hi : hi) + (lo < 0 ? -lo : lo) > 32767) return 0;
    }
    return 1;
}
static __attribute__((noinline)) int resample(uint32_t w0, uint32_t w1) {
    uint8_t* const dm = rsp_dmem;
    uint32_t state = w0 & 0xFFFFFF, inaddr = 0x4E8 + ((w1 >> 2) & 0xFFF), pitch = (w1 >> 14) & 0xFFFF;
    uint32_t out = (w1 & 3) ? 0x660 : BUF;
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
     * the input window, the window is read once into a plain array (a word at a time) and each
     * output is 4 products; two outputs make a word. aud_hle_ok keeps the window below 0xFB0. */
    uint32_t win_end = inaddr + 2 * ((0xFFFFu + 2u * 192u * pitch) >> 16) + 8;
    /* In place too, when the output starts at or before the input and the input moves at least as
     * fast (pitch >= 1.0): the inputs group g+1 reads start at inaddr + 2*ip(8(g+1)) >= inaddr +
     * 16(g+1) >= out + 16(g+1), past every output written so far, so they still hold the input. */
    if (out >= win_end || out + 2 * 184 <= inaddr || (out <= inaddr && pitch >= 0x8000u)) {
        uint32_t lw[200];
        aud_stats.resample_fast += 23;
        uint32_t b0 = inaddr & ~3u, nw = (win_end - b0 + 3) >> 2;
        const uint32_t* src = (const uint32_t*)(const void*)(dm + b0);
        for (uint32_t k = 0; k < nw; k++) { uint32_t w = src[k]; lw[k] = w >> 16 | w << 16; }
        const int16_t* lin = (const int16_t*)(const void*)lw + ((inaddr - b0) >> 1);
        const uint32_t* cw = (const uint32_t*)(const void*)(dm + 0xB0);   /* coefficients: 2 aligned words */
        uint32_t* ow = (uint32_t*)(void*)(dm + out);
        uint32_t pos = frac, step = 2u * pitch;
        if (rs_tame < 0) rs_tame = rs_table_fixed && rs_table_tame(dm);
        if (rs_tame) {
            for (int n = 0; n < 92; n++) {
                uint32_t ca = ((pos & 0xFFFFu) >> 10) * 2u;
                int32_t a = rs_tap_tame(lin + (pos >> 16), cw[ca], cw[ca + 1]);
                pos += step;
                uint32_t cb = ((pos & 0xFFFFu) >> 10) * 2u;
                int32_t b = rs_tap_tame(lin + (pos >> 16), cw[cb], cw[cb + 1]);
                pos += step;
                ow[n] = pack(a, b);
            }
        } else {
            aud_stats.resample_wild += 23;
            for (int n = 0; n < 92; n++) {
                uint32_t ca = ((pos & 0xFFFFu) >> 10) * 2u;
                int32_t a = rs_tap(lin + (pos >> 16), cw[ca], cw[ca + 1]);
                pos += step;
                uint32_t cb = ((pos & 0xFFFFu) >> 10) * 2u;
                int32_t b = rs_tap(lin + (pos >> 16), cw[cb], cw[cb + 1]);
                pos += step;
                ow[n] = pack(a, b);
            }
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
        for (int i = 0; i < 8; i += 2) DW(out + 16 * g + 2 * i) = pack(o[i], o[i + 1]);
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

/* The four buffers sit at fixed distances from the input (all move by 16 bytes a group) and never
 * overlap it or each other, so they can be mixed in one pass over the input, in any order. */
static const uint32_t env_off[4] = { 0x9D0 - BUF, 0xB40 - BUF, 0xCB0 - BUF, 0xE20 - BUF };   /* dry L, dry R, wet L, wet R */

#define MIXW(d, g0, g1) do { uint32_t w_ = (d); (d) = pack(MIX((int32_t)w_ >> 16, xh, g0), MIX((int16_t)w_, xl, g1)); } while (0)

/* buffers with one gain for all lanes (the volumes reached their target; the wet ones while the wet
 * gain is 0 are not here: envmix_zero), up to four, in one pass */
static void envmix_uni(uint8_t* dm, uint32_t pin, int words, int cnt, const uint32_t* off, const int32_t* g) {
    const uint32_t* in = (const uint32_t*)(const void*)(dm + pin);
    uint32_t* d0 = (uint32_t*)(void*)(dm + pin + off[0]);
    int32_t g0 = g[0];
    if (cnt == 1) {
        for (int k = 0; k < words; k++) { uint32_t xw = in[k]; int32_t xh = (int32_t)xw >> 16, xl = (int16_t)xw; MIXW(d0[k], g0, g0); }
        return;
    }
    uint32_t* d1 = (uint32_t*)(void*)(dm + pin + off[1]);
    int32_t g1 = g[1];
    if (cnt == 2) {
        for (int k = 0; k < words; k++) {
            uint32_t xw = in[k]; int32_t xh = (int32_t)xw >> 16, xl = (int16_t)xw;
            MIXW(d0[k], g0, g0); MIXW(d1[k], g1, g1);
        }
        return;
    }
    uint32_t* d2 = (uint32_t*)(void*)(dm + pin + off[2]);
    int32_t g2 = g[2];
    if (cnt == 3) {
        for (int k = 0; k < words; k++) {
            uint32_t xw = in[k]; int32_t xh = (int32_t)xw >> 16, xl = (int16_t)xw;
            MIXW(d0[k], g0, g0); MIXW(d1[k], g1, g1); MIXW(d2[k], g2, g2);
        }
        return;
    }
    uint32_t* d3 = (uint32_t*)(void*)(dm + pin + off[3]);
    int32_t g3 = g[3];
    for (int k = 0; k < words; k++) {
        uint32_t xw = in[k]; int32_t xh = (int32_t)xw >> 16, xl = (int16_t)xw;
        MIXW(d0[k], g0, g0); MIXW(d1[k], g1, g1); MIXW(d2[k], g2, g2); MIXW(d3[k], g3, g3);
    }
}
/* buffers with a gain per lane (sample index & 7, volumes ramping): one group of 8 at a time */
static void envmix_lanes(uint8_t* dm, uint32_t pin, int words, int cnt, const uint32_t* off, const int32_t* const* g) {
    const uint32_t* in = (const uint32_t*)(const void*)(dm + pin);
    for (int b = 0; b < cnt; b++) {
        uint32_t* d = (uint32_t*)(void*)(dm + pin + off[b]);
        const int32_t* gl = g[b];
        for (int k = 0; k < words; k++) {
            uint32_t xw = in[k]; int32_t xh = (int32_t)xw >> 16, xl = (int16_t)xw;
            int l = (2 * k) & 7;
            MIXW(d[k], gl[l], gl[l + 1]);
        }
    }
}
/* gain 0: MIX is old + ((0x4000 - old) >> 15): old - 1 above 16384, old + 1 at -16384 or below,
 * unchanged in between, so only out-of-range samples are touched */
static void envmix_zero_word(uint32_t* d) {
    uint32_t w = *d;
    int32_t o0 = (int32_t)w >> 16, o1 = (int16_t)w;
    /* both in -16383..16384 <=> both offsets below 2^15 <=> their OR is */
    if (((uint32_t)(o0 + 16383) | (uint32_t)(o1 + 16383)) > 32767u) {
        o0 += o0 > 16384 ? -1 : o0 <= -16384 ? 1 : 0;
        o1 += o1 > 16384 ? -1 : o1 <= -16384 ? 1 : 0;
        *d = pack(o0, o1);
    }
}
/* Four words (8 samples) at a time: a half h is in range when bit 15 of h + 0x3FFF (16 bits) is
 * clear. Both halves at once without a carry between them: ((w & 0x7FFF7FFF) + 0x3FFF3FFF) has
 * bits 15 and 31 of (low half & 0x7FFF) + 0x3FFF and the same for the high half; xor w puts back
 * each half's own bit 15. Words is a multiple of 4. */
static void envmix_zero(uint8_t* dm, uint32_t pd, int words) {
    uint32_t* d = (uint32_t*)(void*)(dm + pd);
    for (int k = 0; k < words; k += 4) {
        uint32_t a = d[k], b = d[k + 1], c = d[k + 2], e = d[k + 3];
        uint32_t acc = (((a & 0x7FFF7FFFu) + 0x3FFF3FFFu) ^ a) | (((b & 0x7FFF7FFFu) + 0x3FFF3FFFu) ^ b) |
                       (((c & 0x7FFF7FFFu) + 0x3FFF3FFFu) ^ c) | (((e & 0x7FFF7FFFu) + 0x3FFF3FFFu) ^ e);
        if (__builtin_expect((acc & 0x80008000u) != 0, 0))
            for (int i = 0; i < 4; i++) envmix_zero_word(d + k + i);
    }
}
/* n samples (a multiple of 8) from pin into the four buffers, gains g[buffer][lane] */
static void envmix_run(uint8_t* dm, uint32_t pin, int n, const int32_t* const g[4]) {
    uint32_t uoff[4], loff[4]; int32_t ug[4]; const int32_t* lg[4];
    int nu = 0, nl = 0;
    for (int b = 0; b < 4; b++) {
        const int32_t* gb = g[b];
        int same = 1;
        for (int i = 1; i < 8; i++) same &= gb[i] == gb[0];
        if (!same) { loff[nl] = env_off[b]; lg[nl++] = gb; }
        else if (gb[0]) { uoff[nu] = env_off[b]; ug[nu++] = gb[0]; }
        else { envmix_zero(dm, pin + env_off[b], n / 2); aud_stats.envmix_zero += n / 8; }
    }
    if (nu) envmix_uni(dm, pin, n / 2, nu, uoff, ug);
    if (nl) { envmix_lanes(dm, pin, n / 2, nl, loff, lg); aud_stats.envmix_lanes += nl * (n / 8); }
}

static __attribute__((noinline)) int envmixer(uint32_t w0, uint32_t w1) {
    uint8_t* const dm = rsp_dmem;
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
    uint32_t pin = BUF;
    int32_t gld[8], glw[8], grd[8], grw[8];
    const int32_t* const gains[4] = { gld, grd, glw, grw };   /* dry L, dry R, wet L, wet R */
    int groups = 23;
    aud_stats.envmix_groups += 23;
#define CLAMP_L(i) lh[i] = left_up ? (lh[i] < p[0] ? lh[i] : p[0]) : (lh[i] >= p[0] ? lh[i] : p[0])
#define CLAMP_R(i) rh[i] = right_up ? (rh[i] < p[3] ? rh[i] : p[3]) : (rh[i] >= p[3] ? rh[i] : p[3])
#define GAINS() for (int i = 0; i < 8; i++) { gld[i] = mulf(lh[i], p[6]); glw[i] = mulf(lh[i], p[7]); grd[i] = mulf(rh[i], p[6]); grw[i] = mulf(rh[i], p[7]); }
#define STEP() do { envmix_run(dm, pin, 8, gains); pin += 16; } while (0)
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
            envmix_run(dm, pin, 8 * groups, gains);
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
 * The microcode loads the next 8 samples of both before it stores the current 8: that differs from
 * going sample by sample only when the destination starts 16 bytes after the source (both are
 * multiples of 16), or when either wraps around DMEM. */
static __attribute__((noinline)) int mixer(uint32_t w0, uint32_t w1) {
    uint8_t* const dm = rsp_dmem;
    int32_t gain = (int16_t)(w0 & 0xFFFF);
    uint32_t dst = BUF + (w1 & 0xFFFF), src = BUF + (w1 >> 16);
    aud_stats.mixer_groups += 23;
    if (dst != src + 16 && dst + 384 <= 0x1000 && src + 384 <= 0x1000) {
        uint32_t* d = (uint32_t*)(void*)(dm + dst);
        const uint32_t* in = (const uint32_t*)(const void*)(dm + src);
        for (int k = 0; k < 92; k++) {
            uint32_t xw = in[k]; int32_t xh = (int32_t)xw >> 16, xl = (int16_t)xw;
            MIXW(d[k], gain, gain);
        }
        return 1;
    }
    int32_t d[8], s[8];
    for (int i = 0; i < 8; i++) { d[i] = D16(dst + 2 * i); s[i] = D16(src + 2 * i); }
    for (int g = 0; g < 23; g++) {
        int32_t o[8];
        for (int i = 0; i < 8; i++) o[i] = MIX(d[i], s[i], gain);
        for (int i = 0; i < 8; i++) { d[i] = D16(dst + 16 + 2 * i); s[i] = D16(src + 16 + 2 * i); }
        for (int i = 0; i < 8; i++) D16(dst + 2 * i) = (int16_t)o[i];
        dst += 16; src += 16;
    }
    return 1;
}
#undef MIXW

/* The commands the HLE does not reproduce exactly, from the list alone (len bytes; the words as
 * the task's DMA reads them): then the whole task goes to the microcode, before anything runs. */
int aud_hle_ok(const uint8_t* list, uint32_t len) {
    rs_table_fixed = 1;
    for (uint32_t c = 0; c < len; c += 8) {
        uint32_t w0 = *(const uint32_t*)(const void*)(list + c), w1 = *(const uint32_t*)(const void*)(list + c + 4);
        switch ((w0 >> 24) & 0x7F) {
        /* writes that could wrap past the end of DMEM onto the resample table (never seen): the task
         * then keeps every clamp of the resampler (rs_table_fixed) */
        case 2: if (BUF + (w0 & 0xFFFF) + (w1 & 0xFFFF) + 31 > 0x1000) rs_table_fixed = 0; break;
        case 4: if (BUF + (w0 & 0xFFF) + ((w0 >> 12) & 0xFFF) + 8 > 0x1000) rs_table_fixed = 0; break;
        case 10: if (BUF + (w1 >> 16) + (w1 & 0xFFFF) + 31 > 0x1000) rs_table_fixed = 0; break;
        case 0: case 3: case 6: case 9: case 13: case 14: case 15: break;
        case 1:
            if ((BUF + (w1 & 0xFFF)) & 15) return 0;
            if (BUF + (w1 & 0xFFF) + 0x40 + ((w1 >> 16) & 0xFFF) > 0x1000) rs_table_fixed = 0;
            break;
        case 5: {
            uint32_t inaddr = 0x4E8 + ((w1 >> 2) & 0xFFF), pitch = (w1 >> 14) & 0xFFFF;
            if ((inaddr & 1) || inaddr + 2 * ((0xFFFFu + 2u * 192u * pitch) >> 16) + 8 > 0xFB0) return 0;   /* every window below the scratch at 0xFB0 */
            break;
        }
        case 11: { uint32_t n = w0 & 0xFFFF; if (!n || n > 0xB00) return 0; break; }
        case 12:
            if (((BUF + (w1 & 0xFFFF)) | (BUF + (w1 >> 16))) & 15) return 0;
            if (BUF + (w1 & 0xFFFF) + 384 > 0x1000) rs_table_fixed = 0;
            break;
        default: return 0;
        }
    }
    return 1;
}

/* One audio task: the microcode's data and the task are in DMEM already (aud_setup), and
 * aud_hle_ok said yes. On the Media Engine each command's time is counted (CP0 Count). */
int aud_hle_task(const uint32_t task[16]) {
    uint8_t* const dm = rsp_dmem;
    const int tm = aud_core.timing;
    int32_t remaining = (int32_t)task[13];
    uint32_t dram = task[12];
    uint32_t cmds = 0, t0 = tm ? aud_cyc() : 0;
    int cls = AUD_CY_OTHER;
    rs_tame = -1;
    while (remaining > 0) {
        int32_t chunk = remaining - 0x140 > 0 ? 0x140 : remaining;
        rsp_dma_read(0x2B0, dram, (uint32_t)chunk - 1);
        for (uint32_t c = 0x2B0; chunk > 0; c += 8, chunk -= 8) {
            uint32_t w0 = *(uint32_t*)(void*)(dm + c), w1 = *(uint32_t*)(void*)(dm + c + 4);   /* aligned words */
            remaining -= 8; dram += 8;
            cmds++;
            if (tm) { uint32_t t1 = aud_cyc(); aud_stats.cyc[cls] += t1 - t0; t0 = t1; }
            switch ((w0 >> 24) & 0x7F) {
            case 0: cls = AUD_CY_OTHER; break;
            case 1: cls = AUD_CY_ADPCM; adpcm(w0, w1); break;
            case 2: {                                       /* CLEARBUFF: w0 dmem, w1 bytes (16 at least) */
                cls = AUD_CY_OTHER;
                uint32_t a = BUF + (w0 & 0xFFFF);
                int32_t n = (int32_t)(w1 & 0xFFFF);
                if (!(a & 3)) { do { for (int i = 0; i < 16; i += 4) DW(a + i) = 0; a += 16; n -= 16; } while (n > 0); }
                else { do { for (int i = 0; i < 16; i++) D8(a + i) = 0; a += 16; n -= 16; } while (n > 0); }
                break;
            }
            case 3: cls = AUD_CY_ENVMIX; envmixer(w0, w1); break;
            case 4: case 6: {                               /* LOADBUFF / SAVEBUFF: w0 bytes 12-23, dmem 0-11 */
                cls = AUD_CY_LOADSAVE;
                uint32_t n = (w0 >> 12) & 0xFFF;
                if (!n) break;
                if (((w0 >> 24) & 0x7F) == 4) rsp_dma_read(BUF + (w0 & 0xFFF), w1 & 0xFFFFFF, n - 1);
                else rsp_dma_write(BUF + (w0 & 0xFFF), w1 & 0xFFFFFF, n - 1);
                break;
            }
            case 5: cls = AUD_CY_RESAMPLE; resample(w0, w1); break;
            case 9: {                                       /* SETVOL */
                cls = AUD_CY_OTHER;
                uint32_t f = (w0 >> 16) & 0xFFFF;
                uint32_t at = !(f & 4) ? 0xFE0 : !(f & 2) ? 0xFE6 : 0xFEC;
                if (at == 0xFEC) { DU16(0xFF0) = (uint16_t)w0; DU16(0xFEC) = (uint16_t)(w1 >> 16); DU16(0xFEE) = (uint16_t)w1; }
                else { DU16(at) = (uint16_t)w0; DU16(at + 2) = (uint16_t)(w1 >> 16); DU16(at + 4) = (uint16_t)w1; }
                break;
            }
            case 10: {                                      /* DMEMMOVE: 16 bytes at a time (loaded, then stored) */
                cls = AUD_CY_OTHER;
                uint32_t a = BUF + (w0 & 0xFFFF), b = BUF + (w1 >> 16);
                int32_t n = (int32_t)(w1 & 0xFFFF);
                if (!((a | b) & 3)) {
                    do {
                        uint32_t t[4];
                        for (int i = 0; i < 4; i++) t[i] = DW(a + 4 * i);
                        for (int i = 0; i < 4; i++) DW(b + 4 * i) = t[i];
                        a += 16; b += 16; n -= 16;
                    } while (n > 0);
                } else {
                    do {
                        uint8_t t[16];
                        for (int i = 0; i < 16; i++) t[i] = D8(a + i);
                        for (int i = 0; i < 16; i++) D8(b + i) = t[i];
                        a += 16; b += 16; n -= 16;
                    } while (n > 0);
                }
                break;
            }
            case 11: {                                      /* LOADADPCM: codebook to 0x3F0 */
                cls = AUD_CY_LOADSAVE;
                rsp_dma_read(0x3F0, w1 & 0xFFFFFF, (w0 & 0xFFFF) - 1);
                break;
            }
            case 12: cls = AUD_CY_MIXER; mixer(w0, w1); break;
            case 13:                                        /* INTERLEAVE dry L/R into 0x4F0 */
                cls = AUD_CY_OTHER;
                for (uint32_t i = 0; i < COUNT; i += 4) {   /* two samples of each: two words out */
                    uint32_t l = DW(0x9D0 + i), r = DW(0xB40 + i);
                    DW(BUF + 2 * i) = (l & 0xFFFF0000u) | r >> 16;
                    DW(BUF + 2 * i + 4) = l << 16 | (r & 0xFFFF);
                }
                break;
            case 14: cls = AUD_CY_OTHER; DU16(0xFEA) = (uint16_t)w1; break;     /* jumps into SETVOL's last store */
            case 15: {                                      /* SETLOOP: a word at DMEM 0xE */
                cls = AUD_CY_OTHER;
                uint32_t v = w1 & 0xFFFFFF;
                D8(0xE) = (uint8_t)(v >> 24); D8(0xF) = (uint8_t)(v >> 16); D8(0x10) = (uint8_t)(v >> 8); D8(0x11) = (uint8_t)v;
                break;
            }
            default: break;                                 /* aud_hle_ok kept the task from here */
            }
        }
    }
    if (tm) aud_stats.cyc[cls] += aud_cyc() - t0;
    aud_stats.cmds += cmds;
    return 0;
}
