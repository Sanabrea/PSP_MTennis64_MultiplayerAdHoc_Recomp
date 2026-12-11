/* The PSP renderer's time per drawn task (us) from that task's work, for the Mac's simulation
 * of the PSP (MT_GFX_SLOW=psp). Written by tools/psp-sim/fit.py from 64 windows of PSP logs
 * (builds 27938bc, 44ee5fa): error 2.1 ms rms, 5.1 at most, per 300-VI window. */
#define PSP_COST_CONST 6554.3f
#define PSP_COST_CMDS 0.9189f
#define PSP_COST_VERTS 0.0000f
#define PSP_COST_TRIS 6.8674f
#define PSP_COST_RECTS 51.5891f
#define PSP_COST_BATCHES 0.0000f
#define PSP_COST_TMEM_REC 35.7358f
#define PSP_COST_TMEM_NOW 0.0000f
#define PSP_COST_DEC_KB 360.9676f
#define PSP_COST_GI_TRIS 5.2088f
#define PSP_COST_MIX 178.7186f
#define PSP_COST_SCR 0.0000f
#define PSP_COST_DFILL 4.3491f
