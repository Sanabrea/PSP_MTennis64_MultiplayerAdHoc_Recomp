/* The system's default exception handler while the game runs (registered by mek.c). The PSP calls
 * it for a CPU exception nothing else handles, with the faulting thread's registers as they were,
 * except v0 and v1, which it keeps in COP0 control registers 4 and 5. For a user-mode thread, with
 * the EBOOT's crash block armed: the registers go into the block (me_share.h, struct MtCrash) and
 * the thread returns from the exception into the block's entry (EBOOT code) instead of the faulting
 * instruction. Otherwise (a kernel-mode exception, no block, a second exception): the handler that
 * was registered before. The same save sequence as pspsdk's _pspDebugExceptionHandler. */
    .set noreorder
    .set noat
    .text
    .globl mt_exc_handler
    .ent mt_exc_handler
mt_exc_handler:
    nop                                     /* two words first, as pspsdk's handler */
    nop
    lui     $v0, %hi(mt_crash_blk_k)
    lw      $v0, %lo(mt_crash_blk_k)($v0)
    beq     $v0, $zero, 9f                  /* no crash block */
    nop
    lw      $v1, 0($v0)
    bne     $v1, $zero, 9f                  /* a report in progress, or off */
    nop
    mfc0    $v1, $12                        /* Status: the mode the exception came from */
    andi    $v1, $v1, 0x10
    beq     $v1, $zero, 9f                  /* kernel mode: not ours */
    nop
    li      $v1, 1
    sw      $v1, 0($v0)                     /* state: a report in progress */
    sw      $zero, 16+0*4($v0)
    sw      $at,  16+1*4($v0)
    cfc0    $at, $4
    sw      $at,  16+2*4($v0)               /* v0 as it was */
    cfc0    $at, $5
    sw      $at,  16+3*4($v0)               /* v1 as it was */
    sw      $a0,  16+4*4($v0)
    sw      $a1,  16+5*4($v0)
    sw      $a2,  16+6*4($v0)
    sw      $a3,  16+7*4($v0)
    sw      $t0,  16+8*4($v0)
    sw      $t1,  16+9*4($v0)
    sw      $t2,  16+10*4($v0)
    sw      $t3,  16+11*4($v0)
    sw      $t4,  16+12*4($v0)
    sw      $t5,  16+13*4($v0)
    sw      $t6,  16+14*4($v0)
    sw      $t7,  16+15*4($v0)
    sw      $s0,  16+16*4($v0)
    sw      $s1,  16+17*4($v0)
    sw      $s2,  16+18*4($v0)
    sw      $s3,  16+19*4($v0)
    sw      $s4,  16+20*4($v0)
    sw      $s5,  16+21*4($v0)
    sw      $s6,  16+22*4($v0)
    sw      $s7,  16+23*4($v0)
    sw      $t8,  16+24*4($v0)
    sw      $t9,  16+25*4($v0)
    sw      $k0,  16+26*4($v0)
    sw      $k1,  16+27*4($v0)
    sw      $gp,  16+28*4($v0)
    sw      $sp,  16+29*4($v0)
    sw      $fp,  16+30*4($v0)
    sw      $ra,  16+31*4($v0)
    mfc0    $v1, $12
    sw      $v1, 144($v0)                   /* Status */
    mfc0    $v1, $13
    sw      $v1, 148($v0)                   /* Cause */
    mfc0    $v1, $14
    sw      $v1, 152($v0)                   /* EPC */
    mfc0    $v1, $8
    sw      $v1, 156($v0)                   /* BadVAddr */
    mflo    $v1
    sw      $v1, 160($v0)
    mfhi    $v1
    sw      $v1, 164($v0)
    lw      $v1, 4($v0)                     /* the EBOOT's entry */
    mtc0    $v1, $14
    nop
    nop
    eret
    nop
9:  lui     $v0, %hi(mt_prev_handler)
    lw      $v0, %lo(mt_prev_handler)($v0)
    beq     $v0, $zero, 8f                  /* none before: stop here, as the PSP would */
    nop
    jr      $v0
    nop
8:  b       8b
    nop
    .end mt_exc_handler
