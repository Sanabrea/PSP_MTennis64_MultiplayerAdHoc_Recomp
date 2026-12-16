# TLB slow path for the PSP (see mt_xlat in include/recomp.h).
#
# Every memory access in the recompiled code checks for KSEG0 inline; any other address comes here
# through `jal mt_xlat_stub` with the address in $v1 and gets the KSEG0 address back in $v1. Unlike a
# C call, this preserves every register except $at (and $ra, set by the jal), so the compiler can keep
# values in caller-saved registers across memory accesses instead of spilling them to the stack.
#
# Same logic and counter as mt_xlat_slow in src/tlb.c: KSEG1 -> KSEG0 (inside the game's RAM), mapped
# KUSEG pages through mt_page_table (0x80000000 | physical page, or 0xFFFFFFFF), anything else to
# mt_xlat_rare (C) with the caller's $ra.

# The game's RAM: 4 MiB (MT_RDRAM_KB, as in include/recomp.h and src/rt.h); KSEG0 past it goes to the
# rare path, which keeps the port's area after it and sends the rest to the trash page.
#ifndef MT_RDRAM_KB
#define MT_RDRAM_KB 4096
#endif
#if MT_RDRAM_KB == 4096
#define RAM_SHIFT 22
#elif MT_RDRAM_KB == 8192
#define RAM_SHIFT 23
#else
#error "xlat_psp.S: MT_RDRAM_KB must be 4096 or 8192"
#endif

    .set    noreorder
    .set    noat
    .text
    .align  2
    .globl  mt_xlat_stub
    .ent    mt_xlat_stub
mt_xlat_stub:
    addiu   $sp, $sp, -8
    sw      $a0, 0($sp)
    lui     $a0, %hi(mt_xlat_count)
    lw      $at, %lo(mt_xlat_count)($a0)
    addiu   $at, $at, 1
    sw      $at, %lo(mt_xlat_count)($a0)
    srl     $at, $v1, 29
    xori    $at, $at, 5                 # KSEG1: 0xA0000000-0xBFFFFFFF
    bnez    $at, 1f
    lui     $a0, 0x2000                 # (delay slot)
    subu    $v1, $v1, $a0               # KSEG1 -> KSEG0
    srl     $at, $v1, RAM_SHIFT
    xori    $at, $at, (0x80000000 >> RAM_SHIFT)
    beqz    $at, 9f                     # in the game's RAM
    nop
    b       8f                          # past it: the rare path decides (tlb.c)
    nop
1:  bltz    $v1, 8f                     # KSEG0 past the game's RAM, 0xC0000000 and up: rare path
    srl     $at, $v1, 12                # (delay slot) page number
    sll     $at, $at, 2
    lui     $a0, %hi(mt_page_table)
    addu    $at, $at, $a0
    lw      $at, %lo(mt_page_table)($at)
    addiu   $a0, $at, 1
    beqz    $a0, 8f                     # unmapped page: rare path
    ext     $a0, $v1, 0, 12             # (delay slot) offset in the page
    or      $v1, $at, $a0
9:  lw      $a0, 0($sp)
    jr      $ra
    addiu   $sp, $sp, 8                 # (delay slot)

# Rare path: save everything a C function may change, call mt_xlat_rare($v1).
8:  addiu   $sp, $sp, -224
    sw      $ra, 0($sp)
    sw      $v0, 4($sp)
    sw      $a1, 8($sp)
    sw      $a2, 12($sp)
    sw      $a3, 16($sp)
    sw      $t0, 20($sp)
    sw      $t1, 24($sp)
    sw      $t2, 28($sp)
    sw      $t3, 32($sp)
    sw      $t4, 36($sp)
    sw      $t5, 40($sp)
    sw      $t6, 44($sp)
    sw      $t7, 48($sp)
    sw      $t8, 52($sp)
    sw      $t9, 56($sp)
    mfhi    $at
    sw      $at, 60($sp)
    mflo    $at
    sw      $at, 64($sp)
    swc1    $f0, 72($sp)
    swc1    $f1, 76($sp)
    swc1    $f2, 80($sp)
    swc1    $f3, 84($sp)
    swc1    $f4, 88($sp)
    swc1    $f5, 92($sp)
    swc1    $f6, 96($sp)
    swc1    $f7, 100($sp)
    swc1    $f8, 104($sp)
    swc1    $f9, 108($sp)
    swc1    $f10, 112($sp)
    swc1    $f11, 116($sp)
    swc1    $f12, 120($sp)
    swc1    $f13, 124($sp)
    swc1    $f14, 128($sp)
    swc1    $f15, 132($sp)
    swc1    $f16, 136($sp)
    swc1    $f17, 140($sp)
    swc1    $f18, 144($sp)
    swc1    $f19, 148($sp)
    cfc1    $at, $31
    sw      $at, 152($sp)
    move    $a1, $ra                    # the game code that made the access (logged)
    jal     mt_xlat_rare
    move    $a0, $v1                    # (delay slot)
    move    $v1, $v0
    lw      $at, 152($sp)
    ctc1    $at, $31
    lwc1    $f19, 148($sp)
    lwc1    $f18, 144($sp)
    lwc1    $f17, 140($sp)
    lwc1    $f16, 136($sp)
    lwc1    $f15, 132($sp)
    lwc1    $f14, 128($sp)
    lwc1    $f13, 124($sp)
    lwc1    $f12, 120($sp)
    lwc1    $f11, 116($sp)
    lwc1    $f10, 112($sp)
    lwc1    $f9, 108($sp)
    lwc1    $f8, 104($sp)
    lwc1    $f7, 100($sp)
    lwc1    $f6, 96($sp)
    lwc1    $f5, 92($sp)
    lwc1    $f4, 88($sp)
    lwc1    $f3, 84($sp)
    lwc1    $f2, 80($sp)
    lwc1    $f1, 76($sp)
    lwc1    $f0, 72($sp)
    lw      $at, 64($sp)
    mtlo    $at
    lw      $at, 60($sp)
    mthi    $at
    lw      $t9, 56($sp)
    lw      $t8, 52($sp)
    lw      $t7, 48($sp)
    lw      $t6, 44($sp)
    lw      $t5, 40($sp)
    lw      $t4, 36($sp)
    lw      $t3, 32($sp)
    lw      $t2, 28($sp)
    lw      $t1, 24($sp)
    lw      $t0, 20($sp)
    lw      $a3, 16($sp)
    lw      $a2, 12($sp)
    lw      $a1, 8($sp)
    lw      $v0, 4($sp)
    lw      $ra, 0($sp)
    b       9b
    addiu   $sp, $sp, 224               # (delay slot)
    .end    mt_xlat_stub
