/* The RSP for the recompiled audio microcode (rsp/aspMain.cpp, made by N64Recomp's RSPRecomp from
 * the game's NAudio microcode): DMEM, its DMA, the scalar helpers and the vector unit, in plain
 * C++ with no SIMD, so the same code runs on the Mac and on the PSP's Media Engine (which has no
 * VFPU). This replaces N64ModernRuntime's librecomp/rsp.hpp and rsp_vu_impl.hpp (SSE) for this port;
 * only the instructions aspMain uses are here. Semantics as documented for the RSP (n64brew, and
 * as ares implements them): elements are 16 bits, element 0 the most significant (first in DMEM);
 * the accumulator is 48 bits per element.
 *
 * Nothing here calls the OS: the Media Engine has none. DMA goes through rsp_dma_read/write
 * (src/audio_rsp.cpp), which read the game's RAM and keep the writes aside for the main CPU. */
#ifndef MT_RSP_HPP
#define MT_RSP_HPP
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#ifdef __psp__
#define printf(...) ((void)0)   /* the microcode's message on an unhandled jump: no OS on the Media Engine */
#endif          /* aspMain prints an unknown jump target (never on the Media Engine) */

enum class RspExitReason { Invalid, Broke, ImemOverrun, UnhandledJumpTarget, Unsupported };

#include "../../audio_rsp.h"   /* rsp_dmem */
/* DMEM in the layout of the game's RAM (g_rdram): byte a at rsp_dmem[a ^ 3], so DMA is a copy of
 * 32-bit words and an even address's 16-bit sample is a native int16 at rsp_dmem + (a ^ 2). */
#define DMB(a) rsp_dmem[((a) & 0xFFF) ^ 3]
extern "C" void rsp_dma_read(uint32_t mem, uint32_t dram, uint32_t len);
extern "C" void rsp_dma_write(uint32_t mem, uint32_t dram, uint32_t len);

#define RSP_MEM_BU(off, addr) ((uint32_t)DMB((off) + (addr)))
#define RSP_MEM_B(off, addr) ((uint32_t)(int32_t)(int8_t)DMB((off) + (addr)))
static inline uint32_t RSP_MEM_W_LOAD(uint32_t off, uint32_t addr) {
    uint32_t a = off + addr;
    return (uint32_t)DMB(a) << 24 | (uint32_t)DMB(a + 1) << 16 |
           (uint32_t)DMB(a + 2) << 8 | DMB(a + 3);
}
static inline void RSP_MEM_W_STORE(uint32_t off, uint32_t addr, uint32_t v) {
    uint32_t a = off + addr;
    DMB(a) = (uint8_t)(v >> 24); DMB(a + 1) = (uint8_t)(v >> 16);
    DMB(a + 2) = (uint8_t)(v >> 8); DMB(a + 3) = (uint8_t)v;
}
static inline uint32_t RSP_MEM_HU_LOAD(uint32_t off, uint32_t addr) {
    uint32_t a = off + addr;
    return (uint32_t)DMB(a) << 8 | DMB(a + 1);
}
static inline uint32_t RSP_MEM_H_LOAD(uint32_t off, uint32_t addr) { return (uint32_t)(int32_t)(int16_t)RSP_MEM_HU_LOAD(off, addr); }
static inline void RSP_MEM_H_STORE(uint32_t off, uint32_t addr, uint32_t v) {
    uint32_t a = off + addr;
    DMB(a) = (uint8_t)(v >> 8); DMB(a + 1) = (uint8_t)v;
}
static inline void RSP_MEM_B_STORE(uint32_t off, uint32_t addr, uint32_t v) { DMB(off + addr) = (uint8_t)v; }

#define S32(v) ((int32_t)(v))
#define U32(v) ((uint32_t)(v))
#define RSP_ADD32(a, b) ((uint32_t)((uint32_t)(a) + (uint32_t)(b)))
#define RSP_SUB32(a, b) ((uint32_t)((uint32_t)(a) - (uint32_t)(b)))
#define RSP_SIGNED(v) ((int32_t)(v))
#define SET_DMA_MEM(a) (dma_mem_address = (a))
#define SET_DMA_DRAM(a) (dma_dram_address = (a))
#define DO_DMA_READ(len) rsp_dma_read(dma_mem_address, dma_dram_address, (len))
#define DO_DMA_WRITE(len) rsp_dma_write(dma_mem_address, dma_dram_address, (len))

/* A vector register: e[0] is element 0 (the most significant 16 bits, the first in DMEM). */
struct r128 {
    uint16_t e[8];
    uint8_t byte(unsigned b) const { return (b & 1) ? (uint8_t)e[(b >> 1) & 7] : (uint8_t)(e[(b >> 1) & 7] >> 8); }
    void set_byte(unsigned b, uint8_t v) {
        uint16_t& x = e[(b >> 1) & 7];
        x = (b & 1) ? (uint16_t)((x & 0xFF00) | v) : (uint16_t)((x & 0x00FF) | (uint16_t)v << 8);
    }
};

struct RSP {
    struct {
        r128 r[32];
        int64_t acc[8];                /* 48 bits, sign-extended */
        uint8_t vcoh[8], vcol[8];      /* VCO: not equal, carry */
        uint8_t vcch[8], vccl[8], vce[8];
    } vpu;

    RSP() { memset(&vpu, 0, sizeof(vpu)); }

    /* vt with element selector e: 0-1 whole, 2-3 quarters, 4-7 halves, 8-15 one element */
    template<uint8_t e> static inline void sel(r128& out, const r128& vt) {
        if (e < 2) { out = vt; return; }
        for (int i = 0; i < 8; i++) {
            int k = e < 4 ? ((i & ~1) | (e & 1)) : e < 8 ? ((i & ~3) | (e & 3)) : (e & 7);
            out.e[i] = vt.e[k];
        }
    }
    static inline int64_t sx48(int64_t v) { return (int64_t)((uint64_t)v << 16) >> 16; }
    inline uint16_t acc_h(int n) const { return (uint16_t)(vpu.acc[n] >> 32); }
    inline uint16_t acc_m(int n) const { return (uint16_t)(vpu.acc[n] >> 16); }
    inline uint16_t acc_l(int n) const { return (uint16_t)vpu.acc[n]; }
    inline void set_acc_l(int n, uint16_t v) { vpu.acc[n] = (vpu.acc[n] & ~(int64_t)0xFFFF) | v; }
    /* the accumulator's middle (slice 1) or low (slice 0) 16 bits, saturated to neg / pos when the
     * whole value does not fit */
    inline uint16_t sat(int n, int slice, uint16_t neg, uint16_t pos) const {
        int16_t h = (int16_t)acc_h(n), m = (int16_t)acc_m(n);
        if (h < 0) {
            if ((uint16_t)h != 0xFFFF || m >= 0) return neg;
        } else {
            if (h != 0 || m < 0) return pos;
        }
        return slice ? acc_m(n) : acc_l(n);
    }
    static inline uint16_t sclamp16(int32_t v) { return (uint16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

    /* ---- loads and stores (DMEM <-> a vector register) ---- */
    template<uint8_t e> void LQV(r128& vt, uint32_t rs, int8_t imm) {
        uint32_t a = rs + (int32_t)imm * 16;
        unsigned end = 16 + e - (a & 15); if (end > 16) end = 16;
        for (unsigned o = e; o < end; o++) vt.set_byte(o & 15, DMB(a++));
    }
    template<uint8_t e> void SQV(const r128& vt, uint32_t rs, int8_t imm) {
        uint32_t a = rs + (int32_t)imm * 16;
        unsigned end = e + (16 - (a & 15));
        for (unsigned o = e; o < end; o++) DMB(a++) = vt.byte(o & 15);
    }
    template<uint8_t e> void LRV(r128& vt, uint32_t rs, int8_t imm) {
        uint32_t a = rs + (int32_t)imm * 16;
        unsigned start = 16 - ((a & 15) - e);
        a &= ~15u;
        for (unsigned o = start; o < 16; o++) vt.set_byte(o & 15, DMB(a++));
    }
    template<uint8_t e> void LDV(r128& vt, uint32_t rs, int8_t imm) {
        uint32_t a = rs + (int32_t)imm * 8;
        unsigned end = e + 8; if (end > 16) end = 16;
        for (unsigned o = e; o < end; o++) vt.set_byte(o, DMB(a++));
    }
    template<uint8_t e> void SDV(const r128& vt, uint32_t rs, int8_t imm) {
        uint32_t a = rs + (int32_t)imm * 8;
        for (unsigned o = e; o < (unsigned)e + 8; o++) DMB(a++) = vt.byte(o & 15);
    }
    template<uint8_t e> void LSV(r128& vt, uint32_t rs, int8_t imm) {
        uint32_t a = rs + (int32_t)imm * 2;
        unsigned end = e + 2; if (end > 16) end = 16;
        for (unsigned o = e; o < end; o++) vt.set_byte(o, DMB(a++));
    }
    template<uint8_t e> void SSV(const r128& vt, uint32_t rs, int8_t imm) {
        uint32_t a = rs + (int32_t)imm * 2;
        for (unsigned o = e; o < (unsigned)e + 2; o++) DMB(a++) = vt.byte(o & 15);
    }
    template<uint8_t e> void MTC2(uint32_t rt, r128& vs) {
        vs.set_byte(e, (uint8_t)(rt >> 8));
        if (e != 15) vs.set_byte(e + 1, (uint8_t)rt);
    }
    template<uint8_t e> void MFC2(uint32_t& rt, const r128& vs) {
        rt = (uint32_t)(int32_t)(int16_t)((uint16_t)vs.byte(e) << 8 | vs.byte((e + 1) & 15));
    }

    /* ---- multiplies ---- */
    template<uint8_t e> void VMULF(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = sx48((int64_t)(int16_t)vs.e[n] * (int16_t)t.e[n] * 2 + 0x8000);
            vd.e[n] = sat(n, 1, 0x8000, 0x7FFF);
        }
    }
    template<uint8_t e> void VMACF(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = sx48(vpu.acc[n] + (int64_t)(int16_t)vs.e[n] * (int16_t)t.e[n] * 2);
            vd.e[n] = sat(n, 1, 0x8000, 0x7FFF);
        }
    }
    template<uint8_t e> void VMUDL(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = (int64_t)(((uint32_t)vs.e[n] * t.e[n]) >> 16);
            vd.e[n] = acc_l(n);
        }
    }
    template<uint8_t e> void VMUDM(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = (int64_t)((int32_t)(int16_t)vs.e[n] * (int32_t)t.e[n]);
            vd.e[n] = acc_m(n);
        }
    }
    template<uint8_t e> void VMUDN(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = (int64_t)((int32_t)vs.e[n] * (int32_t)(int16_t)t.e[n]);
            vd.e[n] = acc_l(n);
        }
    }
    template<uint8_t e> void VMUDH(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = sx48((int64_t)((int32_t)(int16_t)vs.e[n] * (int16_t)t.e[n]) << 16);
            vd.e[n] = sat(n, 1, 0x8000, 0x7FFF);
        }
    }
    template<uint8_t e> void VMADM(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = sx48(vpu.acc[n] + (int64_t)((int32_t)(int16_t)vs.e[n] * (int32_t)t.e[n]));
            vd.e[n] = sat(n, 1, 0x8000, 0x7FFF);
        }
    }
    template<uint8_t e> void VMADN(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = sx48(vpu.acc[n] + (int64_t)((int32_t)vs.e[n] * (int32_t)(int16_t)t.e[n]));
            vd.e[n] = sat(n, 0, 0x0000, 0xFFFF);
        }
    }
    template<uint8_t e> void VMADH(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            vpu.acc[n] = sx48(vpu.acc[n] + ((int64_t)((int32_t)(int16_t)vs.e[n] * (int16_t)t.e[n]) << 16));
            vd.e[n] = sat(n, 1, 0x8000, 0x7FFF);
        }
    }

    /* ---- adds, logic, selects ---- */
    template<uint8_t e> void VADD(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            int32_t r = (int32_t)(int16_t)vs.e[n] + (int16_t)t.e[n] + vpu.vcol[n];
            set_acc_l(n, (uint16_t)r);
            vd.e[n] = sclamp16(r);
            vpu.vcol[n] = vpu.vcoh[n] = 0;
        }
    }
    template<uint8_t e> void VSUB(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            int32_t r = (int32_t)(int16_t)vs.e[n] - (int16_t)t.e[n] - vpu.vcol[n];
            set_acc_l(n, (uint16_t)r);
            vd.e[n] = sclamp16(r);
            vpu.vcol[n] = vpu.vcoh[n] = 0;
        }
    }
    template<uint8_t e> void VADDC(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            uint32_t r = (uint32_t)vs.e[n] + t.e[n];
            set_acc_l(n, (uint16_t)r);
            vd.e[n] = (uint16_t)r;
            vpu.vcol[n] = (uint8_t)((r >> 16) & 1);
            vpu.vcoh[n] = 0;
        }
    }
    template<uint8_t e> void VAND(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) { uint16_t r = vs.e[n] & t.e[n]; set_acc_l(n, r); vd.e[n] = r; }
    }
    template<uint8_t e> void VXOR(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) { uint16_t r = vs.e[n] ^ t.e[n]; set_acc_l(n, r); vd.e[n] = r; }
    }
    template<uint8_t e> void VGE(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            int16_t a = (int16_t)vs.e[n], b = (int16_t)t.e[n];
            uint8_t c = a > b || (a == b && !(vpu.vcoh[n] && vpu.vcol[n]));
            vpu.vccl[n] = c;
            uint16_t r = c ? vs.e[n] : t.e[n];
            set_acc_l(n, r); vd.e[n] = r;
            vpu.vcch[n] = vpu.vcoh[n] = vpu.vcol[n] = 0;
        }
    }
    template<uint8_t e> void VLT(r128& vd, const r128& vs, const r128& vt) {
        r128 t; sel<e>(t, vt);
        for (int n = 0; n < 8; n++) {
            int16_t a = (int16_t)vs.e[n], b = (int16_t)t.e[n];
            uint8_t c = a < b || (a == b && vpu.vcoh[n] && vpu.vcol[n]);
            vpu.vccl[n] = c;
            uint16_t r = c ? vs.e[n] : t.e[n];
            set_acc_l(n, r); vd.e[n] = r;
            vpu.vcch[n] = vpu.vcoh[n] = vpu.vcol[n] = 0;
        }
    }
    /* the accumulator's high (8), middle (9) or low (10) slices; other elements give zeros */
    template<uint8_t e> void VSAR(r128& vd, const r128& vs) {
        (void)vs;
        for (int n = 0; n < 8; n++) vd.e[n] = e == 8 ? acc_h(n) : e == 9 ? acc_m(n) : e == 10 ? acc_l(n) : 0;
    }
};

#endif
