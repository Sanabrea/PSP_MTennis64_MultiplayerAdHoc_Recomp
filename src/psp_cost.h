/* The PSP renderer's time per drawn task (us) from that task's work, for the Mac's simulation
 * of the PSP (MT_GFX_SLOW=psp). Written by tools/psp-sim/fit.py from 70 windows of PSP logs
 * (builds a5b0b63, fccb1f4): error 1.8 ms rms, 5.0 at most, per 300-VI window. */
#define PSP_COST_CONST 6602.8f
#define PSP_COST_CMDS 0.0000f
#define PSP_COST_VERTS 0.0000f
#define PSP_COST_TRIS 8.2500f
#define PSP_COST_RECTS 71.0822f
#define PSP_COST_BATCHES 49.2281f
#define PSP_COST_TMEM_REC 27.1204f
#define PSP_COST_TMEM_NOW 6.6398f
#define PSP_COST_DEC_KB 427.6857f
#define PSP_COST_GI_TRIS 4.5924f
#define PSP_COST_MIX 186.6362f
#define PSP_COST_SCR 0.0000f
#define PSP_COST_DFILL 0.0000f
/* The game's own CPU on the PSP, in us per thousand of the Mac's instructions (each game thread's
 * own count, leaving out the renderer's and the audio tasks' threads): the PSP's log of a5b0b63 (in
 * matches, 10.0-10.6 ms a game frame in singles, 12.4-13.8 in doubles) against the Mac's (981 and
 * 1294 thousand instructions a game frame, the same in every run; its CPU clock for them went from 55
 * to 78 us by the core it ran on, which made the simulation's speed vary by 10%). */
#define PSP_GAME_K 10.0f
