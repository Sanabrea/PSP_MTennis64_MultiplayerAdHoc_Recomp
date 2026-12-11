/* Media Engine start-up. mt_me.prx (mek.c) copies this to 0xbfc00040, the ME's reset entry, and lets
 * the ME out of reset: bus set-up, cache tags cleared, interrupts masked, FPU on, then a jump to the
 * entry point in the word at 0xbfc00600 with the argument at 0xbfc00604. The sequence is the one of
 * the pspsdk ME sample and mrbrown/crazyc's melib, as used by psp_mk64_portable's mk64k.prx (MIT).
 * Position independent: immediates and local branches only. */
    .set noreorder
    .set noat
    .text
    .globl me_stub
    .globl me_stub_end
    .ent me_stub
me_stub:
    li      $k0, 0xbc100000         /* system registers: the ME's bus */
    li      $t0, 7
    sw      $t0, 0x50($k0)
    li      $t0, 2
    sw      $t0, 0x40($k0)

    mtc0    $zero, $28              /* TagLo */
    mtc0    $zero, $29              /* TagHi */
    li      $t1, 8192               /* instruction cache: a clean tag at every index */
1:  addiu   $t1, $t1, -64
    bne     $t1, $zero, 1b
    cache   0x01, 0($t1)
    li      $t1, 8192               /* data cache too */
2:  addiu   $t1, $t1, -64
    bne     $t1, $zero, 2b
    cache   0x11, 0($t1)

    mtc0    $zero, $13              /* Cause */
    li      $t0, 0xbc000000         /* the ME's interrupt controller: all masked and cleared */
    li      $t1, 0xbc00002c
    li      $t2, -1
3:  sw      $t2, 0($t0)
    bne     $t0, $t1, 3b
    addiu   $t0, $t0, 4

    li      $t0, 0x20000000         /* Status: FPU on; ERL, EXL, IE off */
    mtc0    $t0, $12
    sync

    li      $t0, 0xbfc00000
    lw      $a0, 0x604($t0)         /* argument */
    lw      $k0, 0x600($t0)         /* entry point */
    li      $sp, 0x80200000         /* top of the ME's own 2 MB */
    jr      $k0
    nop
me_stub_end:
    .end me_stub

/* Where the ME waits when the EBOOT ends (copied to 0xbfc00700): its own memory, which outlives
 * the PRX. */
    .globl me_park
    .globl me_park_end
    .ent me_park
me_park:
1:  b       1b
    nop
me_park_end:
    .end me_park
