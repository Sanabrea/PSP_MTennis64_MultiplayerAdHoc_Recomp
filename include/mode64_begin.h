/* For the few functions that use 64-bit registers (uint64_t locals holding sign-extended 32-bit
 * values, as on the N64). Ends with mode64_end.h. */
#undef SIGNED
#undef ADD32
#undef SUB32
#define SIGNED(val) ((int64_t)(val))
#define ADD32(a, b) ((uint64_t)(int64_t)(int32_t)((a) + (b)))
#define SUB32(a, b) ((uint64_t)(int64_t)(int32_t)((a) - (b)))
#define do_lwl(...) ((uint64_t)(int64_t)(int32_t)(do_lwl)(__VA_ARGS__))
#define do_lwr(...) ((uint64_t)(int64_t)(int32_t)(do_lwr)(__VA_ARGS__))
