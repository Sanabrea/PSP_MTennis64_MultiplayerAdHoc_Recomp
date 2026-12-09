/* Native versions of the game's hottest small float routines (libultra-style matrix helpers).
 *
 * Each one does the same single-precision operations in the same order as the recompiled MIPS
 * (and the same conversions: lroundf for round.w.s, TRUNC_W_S, sqrtf), stores the same words to
 * the game's RAM - including what the original leaves on the stack below $sp - and leaves the
 * registers the caller could see as the original does. So the game's RAM stays byte for byte the
 * same (checked with the RDRAM hashes of a Mac run against the build without them).
 * What they save: the TLB check on every load and store (pointers are checked once, here) and
 * the register traffic through ctx.
 *
 * tools/regs_local.py renames each original to func_X_orig and makes func_X call mt_native_X here.
 * A pointer outside KSEG0 (TLB-mapped memory) goes to the original, unchanged.
 * Compiled with -ffp-contract=off: no fused multiply-add may merge two of the N64's operations. */
#include <math.h>
#include "rt.h"

#if MT_NATIVE           /* the natives replace functions only in the transformed build (tools/regs_local.py) */

#define KSEG0(a) (((uint32_t)(a) & 0xE0000000u) == 0x80000000u)
#define RB (rdram - 0x80000000u)
#define WD(a) (*(uint32_t*)(RB + (uint32_t)(a)))
#define FL(a) (*(float*)(RB + (uint32_t)(a)))
#define ONE_BITS 0x3F800000u

static inline float bits_f(uint32_t u) { union { uint32_t u; float f; } x; x.u = u; return x.f; }

/* sdc1 of a 64-bit FPU register, as the SD macro stores it */
static inline void store_d(uint8_t* rdram, uint32_t a, uint64_t v) { WD(a + 4) = (uint32_t)v; WD(a) = (uint32_t)(v >> 32); }

void func_80046B60_orig(uint8_t*, recomp_context*);
void func_80046A00_orig(uint8_t*, recomp_context*);
void func_80046EC0_orig(uint8_t*, recomp_context*);
void func_80046F20_orig(uint8_t*, recomp_context*);
void func_80046D80_orig(uint8_t*, recomp_context*);
void func_80046A60_orig(uint8_t*, recomp_context*);
void func_80039DE8_orig(uint8_t*, recomp_context*);
void func_8003A128_orig(uint8_t*, recomp_context*);

/* ---- 80046B60 guMtxCatF(mf, nf, res): res = mf x nf through a temporary at $sp - 0x40 ---- */
void mt_native_80046B60(uint8_t* rdram, recomp_context* ctx) {
    uint32_t a = ctx->r4, b = ctx->r5, r = ctx->r6, t = ctx->r29 - 0x40;
    if (!KSEG0(a) || !KSEG0(b) || !KSEG0(r) || !KSEG0(t)) { func_80046B60_orig(rdram, ctx); return; }
    const float* A = __builtin_assume_aligned(RB + a, 4);
    const float* B = __builtin_assume_aligned(RB + b, 4);
    union { float f[16]; uint32_t w[16]; } R;       /* a local: the compiler may keep it in registers */
    for (int i = 0; i < 4; i++) {
        float a0 = A[i * 4], a1 = A[i * 4 + 1], a2 = A[i * 4 + 2], a3 = A[i * 4 + 3];
        for (int j = 0; j < 4; j++) {
            float f8 = a0 * B[j], f18;
            f18 = a1 * B[4 + j]; f8 = f8 + f18;
            f18 = a2 * B[8 + j]; f8 = f8 + f18;
            f18 = a3 * B[12 + j]; f8 = f8 + f18;
            R.f[i * 4 + j] = f8;
        }
    }
    /* the original writes the temporary, then the last word, then copies words 0-14 */
    uint32_t* T = __builtin_assume_aligned(RB + t, 4);     /* else GCC copies with unaligned stores */
    uint32_t* M = __builtin_assume_aligned(RB + r, 4);
    for (int k = 0; k < 16; k++) T[k] = R.w[k];
    for (int k = 0; k < 16; k++) M[k] = R.w[k];
    /* registers as the original leaves them: the copy went through t0-t9, v0, v1, a0, a1, a3 */
    ctx->r8 = R.w[0]; ctx->r9 = R.w[1]; ctx->r10 = R.w[2]; ctx->r11 = R.w[3]; ctx->r12 = R.w[4];
    ctx->r13 = R.w[5]; ctx->r14 = R.w[6]; ctx->r15 = R.w[7]; ctx->r24 = R.w[8]; ctx->r25 = R.w[9];
    ctx->r2 = R.w[10]; ctx->r3 = R.w[11]; ctx->r4 = R.w[12]; ctx->r5 = R.w[13]; ctx->r7 = R.w[14];
    ctx->f4.fl = A[14]; ctx->f6.fl = B[11]; ctx->f8.fl = R.f[15]; ctx->f10.fl = A[15]; ctx->f16.fl = B[15];
    ctx->f18.fl = A[15] * B[15];
}

/* ---- 80046A00 guMtxIdentF(mf) ---- */
static void ident(uint8_t* rdram, uint32_t m) {
    for (int k = 0; k < 16; k++) WD(m + 4 * k) = (k % 5 == 0) ? ONE_BITS : 0;
}
void mt_native_80046A00(uint8_t* rdram, recomp_context* ctx) {
    uint32_t m = ctx->r4;
    if (!KSEG0(m)) { func_80046A00_orig(rdram, ctx); return; }
    ident(rdram, m);
    ctx->r8 = ONE_BITS;
}

/* ---- 80046EC0 guTranslateF(mf, x, y, z): identity with x, y, z in the last row ---- */
void mt_native_80046EC0(uint8_t* rdram, recomp_context* ctx) {
    uint32_t m = ctx->r4;
    if (!KSEG0(m)) { func_80046EC0_orig(rdram, ctx); return; }
    for (int k = 0; k < 12; k++) WD(m + 4 * k) = (k % 5 == 0) ? ONE_BITS : 0;
    WD(m + 0x30) = ctx->r5; WD(m + 0x34) = ctx->r6; WD(m + 0x38) = ctx->r7; WD(m + 0x3C) = ONE_BITS;
    ctx->r8 = ONE_BITS;
}

/* ---- 80046F20 guMtxXFMF(mf, x, y, z, &ox, &oy, &oz): point times matrix ---- */
void mt_native_80046F20(uint8_t* rdram, recomp_context* ctx) {
    uint32_t m = ctx->r4, sp = ctx->r29;
    if (!KSEG0(m) || !KSEG0(sp)) { func_80046F20_orig(rdram, ctx); return; }
    uint32_t ox = WD(sp + 0x10), oy = WD(sp + 0x14), oz = WD(sp + 0x18);
    if (!KSEG0(ox) || !KSEG0(oy) || !KSEG0(oz)) { func_80046F20_orig(rdram, ctx); return; }
    uint32_t xb = ctx->r5, yb = ctx->r6, zb = ctx->r7;
    float x = bits_f(xb), y = bits_f(yb), z = bits_f(zb), f0, f2, f4;
    f2 = FL(m + 0x00); f2 = f2 * x; f4 = FL(m + 0x10); f4 = f4 * y; f0 = FL(m + 0x20); f0 = f0 * z;
    f2 = f2 + f4; f2 = f2 + f0; f0 = FL(m + 0x30); f2 = f2 + f0;
    FL(ox) = f2;
    f0 = FL(m + 0x04); f0 = f0 * x; f4 = FL(m + 0x14); f4 = f4 * y; f2 = FL(m + 0x24); f2 = f2 * z;
    f0 = f0 + f4; f0 = f0 + f2; f2 = FL(m + 0x34); f0 = f0 + f2;
    FL(oy) = f0;
    f0 = FL(m + 0x08); f0 = f0 * x; f4 = FL(m + 0x18); f4 = f4 * y; f2 = FL(m + 0x28); f2 = f2 * z;
    f0 = f0 + f4; f0 = f0 + f2; f2 = FL(m + 0x38); f0 = f0 + f2;
    FL(oz) = f0;
    ctx->r2 = ox; ctx->r3 = oy; ctx->r5 = oz;
    ctx->f0.fl = f0; ctx->f2.fl = f2; ctx->f4.fl = f4;
    ctx->f6.u32l = xb; ctx->f8.u32l = yb; ctx->f10.u32l = zb;
}

/* ---- 80046D80 guNormalize(&x, &y, &z) ---- */
static void normalize(uint8_t* rdram, uint32_t px, uint32_t py, uint32_t pz, recomp_context* ctx) {
    float f4 = FL(px), f6 = FL(py), f8 = FL(pz), f10, f16, f18;
    f10 = f4 * f4; f16 = f6 * f6; f18 = f10 + f16; f16 = f8 * f8; f10 = f16 + f18;
    f18 = 1.0f; f16 = sqrtf(f10); f10 = f18 / f16;
    f16 = f4 * f10; f18 = f6 * f10; f4 = f8 * f10;
    FL(px) = f16; FL(py) = f18; FL(pz) = f4;
    ctx->r8 = ONE_BITS;
    ctx->f4.fl = f4; ctx->f6.fl = f6; ctx->f8.fl = f8; ctx->f10.fl = f10; ctx->f16.fl = f16; ctx->f18.fl = f18;
}
void mt_native_80046D80(uint8_t* rdram, recomp_context* ctx) {
    uint32_t px = ctx->r4, py = ctx->r5, pz = ctx->r6;
    if (!KSEG0(px) || !KSEG0(py) || !KSEG0(pz)) { func_80046D80_orig(rdram, ctx); return; }
    normalize(rdram, px, py, pz, ctx);
}

/* ---- 80046A60 guMtxF2L(mf, m): float matrix to the RSP's 16.16 fixed point ---- */
void mt_native_80046A60(uint8_t* rdram, recomp_context* ctx) {
    uint32_t a = ctx->r4, b = ctx->r5;
    if (!KSEG0(a) || !KSEG0(b)) { func_80046A60_orig(rdram, ctx); return; }
    const float f0 = 65536.0f;                       /* lui 0x4780 */
    float f4 = 0, f6 = 0, f10 = 0, f16 = 0;
    uint32_t t0 = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0, t6 = 0, t7 = 0;
    for (int i = 0; i < 8; i++, a += 8, b += 4) {
        f4 = FL(a); f6 = f4 * f0; t0 = (uint32_t)TRUNC_W_S(f6);
        f10 = FL(a + 4); f16 = f10 * f0; t1 = (uint32_t)TRUNC_W_S(f16);
        t2 = t0 & 0xFFFF0000u; t3 = t1 >> 16; t4 = t2 | t3; WD(b) = t4;
        t5 = t0 << 16; t6 = t1 & 0xFFFFu; t7 = t5 | t6; WD(b + 0x20) = t7;
    }
    ctx->r4 = a; ctx->r5 = b;
    ctx->r8 = t0; ctx->r9 = t1; ctx->r10 = t2; ctx->r11 = t3; ctx->r12 = t4; ctx->r13 = t5; ctx->r14 = t6; ctx->r15 = t7;
    ctx->r24 = b; ctx->r25 = 0xFFFF0000u; ctx->r1 = 0x47800000u;
    ctx->f0.fl = f0; ctx->f4.fl = f4; ctx->f6.fl = f6; ctx->f8.u32l = t0; ctx->f10.fl = f10; ctx->f16.fl = f16; ctx->f18.u32l = t1;
}

/* ---- 800385B4 sinf(x) by the game's polynomial (table at 0x8005B968); 80032BB0 cosf(x) = sinf(x + table[3]) ---- */
static float game_sin(uint8_t* rdram, float f12, recomp_context* ctx) {
    const uint32_t T = 0x8005B968u;
    float f0, f2, f4;
    f0 = FL(T); f0 = f12 * f0;
    int32_t n = (int32_t)(uint32_t)lroundf(f0);
    f0 = bits_f((uint32_t)n);
    if (n != 0) {
        ctx->r1 = 0x80060000u;
        f0 = FL(T + 4);
        f2 = CVT_S_W((uint32_t)n);
        f2 = f2 * f0;
        if ((n & 1) == 0) f12 = f12 - f2;
        else f12 = f2 - f12;
    }
    f2 = fabsf(f12);
    f0 = FL(T + 8);
    uint32_t v0;
    if (f0 < f2) {
        f0 = FL(T + 12);
        f4 = f2 - f0;
        f0 = 0.0f;
        int neg = f12 < f0;
        f12 = 1.0f;
        f4 = f4 * f4;
        ctx->r1 = 0x3F800000u;
        if (neg) { f12 = -1.0f; ctx->r1 = 0xBF800000u; }
        v0 = T + 0x10;
    } else {
        v0 = T + 0x20;
        f4 = f12 * f12;
    }
    f2 = FL(v0 + 12); f2 = f4 * f2;
    f0 = FL(v0 + 8); f0 = f0 + f2; f0 = f4 * f0;
    f2 = FL(v0 + 4); f2 = f2 + f0; f2 = f4 * f2;
    f0 = FL(v0 + 0); f0 = f0 + f2; f0 = f4 * f0;
    f0 = f0 * f12;
    f0 = f0 + f12;
    ctx->r2 = v0; ctx->r3 = T;
    ctx->f2.fl = f2; ctx->f4.fl = f4; ctx->f12.fl = f12; ctx->f0.fl = f0;
    return f0;
}
void mt_native_800385B4(uint8_t* rdram, recomp_context* ctx) { game_sin(rdram, ctx->f12.fl, ctx); }
static float game_cos(uint8_t* rdram, float f12, recomp_context* ctx) {
    ctx->r1 = 0x80060000u;
    float f0 = FL(0x8005B974u);
    f12 = f12 + f0;
    return game_sin(rdram, f12, ctx);
}
void mt_native_80032BB0(uint8_t* rdram, recomp_context* ctx) { game_cos(rdram, ctx->f12.fl, ctx); }

/* ---- 80039DE8: rotation matrix that turns toward the direction (x, y, z) ---- */
void mt_native_80039DE8(uint8_t* rdram, recomp_context* ctx) {
    uint32_t m = ctx->r4, sp = ctx->r29 - 8;
    if (!KSEG0(m) || !KSEG0(sp)) { func_80039DE8_orig(rdram, ctx); return; }
    float f0, f2, f4, f6, f8, f10, f12, f14, f16, f18, f20;
    f16 = bits_f(ctx->r5);
    f2 = f16 * f16;
    f18 = bits_f(ctx->r7);
    f0 = f18 * f18;
    f2 = f2 + f0;
    f0 = 0.0f;
    f6 = bits_f(ctx->r6);
    store_d(rdram, sp, ctx->f20.u64);              /* sdc1 $f20, 0($sp): the old $f20 stays in RAM */
    if (f2 == f0) {
        f16 = f0;
        f20 = 1.0f;
        f6 = f16;
        f18 = -1.0f;
        f2 = f20;
    } else {
        f0 = f6 * f6;
        f0 = f2 + f0;
        f2 = sqrtf(f2);
        f0 = sqrtf(f0);
        f4 = 1.0f;
        f0 = f4 / f0;
        f2 = f2 * f0;
        f16 = f16 * f0;
        f6 = f6 * f0;
        f18 = f18 * f0;
        f20 = f4 / f2;
    }
    f12 = f16 * f20;
    f4 = -f6;
    f6 = f4 * f16;
    f8 = -f18;
    f14 = f8 * f20;
    FL(m + 0x14) = f2;
    f2 = f4 * f18;
    f10 = 1.0f;
    f0 = -f16;
    WD(m + 0x30) = 0; WD(m + 0x04) = 0; WD(m + 0x34) = 0;
    f6 = f6 * f20;
    WD(m + 0x38) = 0; WD(m + 0x0C) = 0; WD(m + 0x1C) = 0; WD(m + 0x2C) = 0;
    FL(m + 0x20) = f0;
    f2 = f2 * f20;
    FL(m + 0x24) = f4; FL(m + 0x28) = f8; FL(m + 0x3C) = f10; FL(m + 0x08) = f12; FL(m + 0x00) = f14;
    FL(m + 0x10) = f6; FL(m + 0x18) = f2;
    ctx->r1 = 0x3F800000u;
    ctx->f0.fl = f0; ctx->f2.fl = f2; ctx->f4.fl = f4; ctx->f6.fl = f6; ctx->f8.fl = f8; ctx->f10.fl = f10;
    ctx->f12.fl = f12; ctx->f14.fl = f14; ctx->f16.fl = f16; ctx->f18.fl = f18;
}

/* ---- 8003A128 guRotateF(mf, angle, x, y, z): rotation by angle degrees about (x, y, z) ---- */
void mt_native_8003A128(uint8_t* rdram, recomp_context* ctx) {
    uint32_t m = ctx->r4, sp = ctx->r29 - 0x48;
    if (!KSEG0(m) || !KSEG0(sp)) { func_8003A128_orig(rdram, ctx); return; }
    /* the prologue's stores, in order: they stay in the game's RAM */
    WD(sp + 0x10) = ctx->r16;
    store_d(rdram, sp + 0x18, ctx->f20.u64);
    WD(sp + 0x50) = ctx->r6;
    WD(sp + 0x14) = ctx->r31;
    store_d(rdram, sp + 0x40, ctx->f30.u64);
    store_d(rdram, sp + 0x38, ctx->f28.u64);
    store_d(rdram, sp + 0x30, ctx->f26.u64);
    store_d(rdram, sp + 0x28, ctx->f24.u64);
    store_d(rdram, sp + 0x20, ctx->f22.u64);
    WD(sp + 0x54) = ctx->r7;
    float f0, f2, f4, f6, f8, f10, f20, f22, f24, f26, f28, f30;
    f20 = bits_f(ctx->r5);
    normalize(rdram, sp + 0x50, sp + 0x54, sp + 0x58, ctx);
    f0 = bits_f(0x3C8EFA36u);                         /* pi / 180 */
    f20 = f20 * f0;
    f0 = game_sin(rdram, f20, ctx);
    f30 = f0;
    f0 = game_cos(rdram, f20, ctx);
    f2 = FL(sp + 0x50);
    f22 = FL(sp + 0x54);
    f28 = f2 * f22;
    f20 = FL(sp + 0x58);
    f22 = f22 * f20;
    f26 = 1.0f;
    f20 = f20 * f2;
    f24 = f0;
    f10 = f26 - f24;
    f28 = f28 * f10;
    f22 = f22 * f10;
    f20 = f20 * f10;
    ident(rdram, m);
    f0 = FL(sp + 0x50); f10 = f0 * f0; f0 = f26 - f10; f0 = f24 * f0; f0 = f10 + f0;
    FL(m + 0x00) = f0;
    f2 = FL(sp + 0x54); f10 = f2 * f2; f2 = f2 * f30;
    f4 = FL(sp + 0x50); f4 = f4 * f30;
    f6 = f26 - f10; f0 = f20 + f2; f6 = f24 * f6; f8 = f22 - f4;
    FL(m + 0x20) = f0;
    f0 = FL(sp + 0x58);
    f6 = f10 + f6; f10 = f0 * f0; f22 = f22 + f4; f20 = f20 - f2; f0 = f0 * f30;
    f26 = f26 - f10; f2 = f28 - f0; f24 = f24 * f26; f28 = f28 + f0;
    FL(m + 0x24) = f8; FL(m + 0x18) = f22; FL(m + 0x08) = f20;
    f24 = f10 + f24;
    FL(m + 0x14) = f6; FL(m + 0x10) = f2; FL(m + 0x04) = f28; FL(m + 0x28) = f24;
    /* $s0, $ra and $f20-$f30 come back from the stack unchanged; the rest as the original leaves them */
    ctx->r1 = 0x3F800000u; ctx->r4 = m; ctx->r5 = sp + 0x54; ctx->r6 = sp + 0x58; ctx->r8 = ONE_BITS;
    ctx->f0.fl = f0; ctx->f2.fl = f2; ctx->f4.fl = f4; ctx->f6.fl = f6; ctx->f8.fl = f8; ctx->f10.fl = f10;
}

#endif
