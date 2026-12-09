/*
 * boot/entry.S
 *
 * Bare-metal M-mode entry point at 0x80000000 for QEMU 'virt' (-bios none).
 * Every configured hart begins execution here simultaneously with a0/mhartid
 * identifying the hardware thread.
 */

#include "types.h"

.section .text.entry
.global _entry
_entry:
    /* Initialize global pointer without linker relaxation */
.option push
.option norelax
    la      gp, __global_pointer$
.option pop

    /* Park any harts beyond compile-time NCPU capacity */
    csrr    t0, mhartid
    li      t1, NCPU
    bgeu    t0, t1, .Lpark_hart

    /* Assign per-hart 16 KiB stack: sp = boot_stacks + (mhartid + 1) * KSTACK_SIZE */
    la      sp, boot_stacks
    li      t1, KSTACK_SIZE
    addi    t2, t0, 1
    mul     t1, t1, t2
    add     sp, sp, t1

    /* Hart 0 zeroes .bss and releases secondary harts */
    bnez    t0, .Lwait_bss

    la      t1, __bss_start
    la      t2, __bss_end
.Lbss_zero_loop:
    bgeu    t1, t2, .Lbss_done
    sd      zero, 0(t1)
    addi    t1, t1, 8
    j       .Lbss_zero_loop

.Lbss_done:
    la      t1, __bss_ready
    li      t2, 1
    amoswap.w.rl zero, t2, (t1)
    j       .Lenter_start

.Lwait_bss:
    la      t1, __bss_ready
.Lwait_bss_spin:
    lw      t2, 0(t1)
    beqz    t2, .Lwait_bss_spin
    fence   r, rw

.Lenter_start:
    mv      fp, zero
    call    start

.Lpark_hart:
    wfi
    j       .Lpark_hart

.section .data
.balign 4
__bss_ready:
    .word 0

.section .stacks, "aw", @nobits
.balign 4096
.global boot_stacks
boot_stacks:
    .space NCPU * KSTACK_SIZE
