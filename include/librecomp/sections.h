/* C version of librecomp's sections.h: just what RecompiledFuncs/recomp_overlays.inl needs. */
#ifndef LIBRECOMP_SECTIONS_H
#define LIBRECOMP_SECTIONS_H

#include <stddef.h>
#include <stdint.h>
#include "recomp.h"

#define ARRLEN(x) (sizeof(x) / sizeof((x)[0]))
#ifndef __cplusplus
#define nullptr NULL
#endif

typedef struct {
    recomp_func_t* func;
    uint32_t offset;
    uint32_t rom_size;
} FuncEntry;

/* Relocations of relocatable sections. The generated code applies them itself through
 * section_addresses[] (RELOC_HI16/LO16 in recomp.h); the table is only kept for completeness. */
enum { R_MIPS_NONE = 0, R_MIPS_16 = 1, R_MIPS_32 = 2, R_MIPS_26 = 4, R_MIPS_HI16 = 5, R_MIPS_LO16 = 6 };
typedef struct {
    uint32_t offset;
    uint32_t target_section_offset;
    uint16_t target_section;
    uint8_t type;
} RelocEntry;

typedef struct {
    uint32_t rom_addr;
    uint32_t ram_addr;
    uint32_t size;
    FuncEntry* funcs;
    size_t num_funcs;
    RelocEntry* relocs;
    size_t num_relocs;
    size_t index;
} SectionTableEntry;

#endif
