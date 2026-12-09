/* Register macros for 32-bit registers (the default; see tools/regs_local.py). Included by
 * recomp.h and again by mode64_end.h. */
#undef SIGNED
#undef ADD32
#undef SUB32
#define SIGNED(val) ((int32_t)(val))
#define ADD32(a, b) ((gpr)((a) + (b)))
#define SUB32(a, b) ((gpr)((a) - (b)))
#undef do_lwl
#undef do_lwr
