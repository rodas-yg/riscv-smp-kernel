/*
 * kernel/trap/trap.S
 *
 * Low-level Supervisor-mode kernel trap vector (kernelvec) and Machine-mode
 * CLINT timer + MSIP cross-hart IPI interrupt forwarder (mtrapvec / timervec).
 */

#include "riscv.h"

.section .text

/* =========================================================================
 * kernelvec: S-mode trap entry point (stvec, direct mode, 4-byte aligned)
 * Saves all GPRs + trap CSRs into struct trap_regs (288 bytes) on the stack.
 * ========================================================================= */
.global kernelvec
.balign 4
kernelvec:
    addi    sp, sp, -288

    sd      ra,   0(sp)
    sd      gp,  16(sp)
    sd      tp,  24(sp)
    sd      t0,  32(sp)
    sd      t1,  40(sp)
    sd      t2,  48(sp)
    sd      s0,  56(sp)
    sd      s1,  64(sp)
    sd      a0,  72(sp)
    sd      a1,  80(sp)
    sd      a2,  88(sp)
    sd      a3,  96(sp)
    sd      a4, 104(sp)
    sd      a5, 112(sp)
    sd      a6, 120(sp)
    sd      a7, 128(sp)
    sd      s2, 136(sp)
    sd      s3, 144(sp)
    sd      s4, 152(sp)
    sd      s5, 160(sp)
    sd      s6, 168(sp)
    sd      s7, 176(sp)
    sd      s8, 184(sp)
    sd      s9, 192(sp)
    sd      s10, 200(sp)
    sd      s11, 208(sp)
    sd      t3, 216(sp)
    sd      t4, 224(sp)
    sd      t5, 232(sp)
    sd      t6, 240(sp)

    /* Record pre-trap stack pointer and S-mode trap CSRs */
    addi    t0, sp, 288
    sd      t0,   8(sp)
    csrr    t0, sepc
    sd      t0, 248(sp)
    csrr    t0, sstatus
    sd      t0, 256(sp)
    csrr    t0, scause
    sd      t0, 264(sp)
    csrr    t0, stval
    sd      t0, 272(sp)

    /* Dispatch to C handler: kernel_trap(struct trap_regs *regs) */
    mv      a0, sp
    call    kernel_trap

    /* Restore potentially updated sepc and sstatus */
    ld      t0, 248(sp)
    csrw    sepc, t0
    ld      t0, 256(sp)
    csrw    sstatus, t0

    ld      ra,   0(sp)
    ld      gp,  16(sp)
    /* tp (hartid) intentionally preserved across cross-hart migrations */
    ld      t0,  32(sp)
    ld      t1,  40(sp)
    ld      t2,  48(sp)
    ld      s0,  56(sp)
    ld      s1,  64(sp)
    ld      a0,  72(sp)
    ld      a1,  80(sp)
    ld      a2,  88(sp)
    ld      a3,  96(sp)
    ld      a4, 104(sp)
    ld      a5, 112(sp)
    ld      a6, 120(sp)
    ld      a7, 128(sp)
    ld      s2, 136(sp)
    ld      s3, 144(sp)
    ld      s4, 152(sp)
    ld      s5, 160(sp)
    ld      s6, 168(sp)
    ld      s7, 176(sp)
    ld      s8, 184(sp)
    ld      s9, 192(sp)
    ld      s10, 200(sp)
    ld      s11, 208(sp)
    ld      t3, 216(sp)
    ld      t4, 224(sp)
    ld      t5, 232(sp)
    ld      t6, 240(sp)

    addi    sp, sp, 288
    sret

/* =========================================================================
 * mtrapvec (alias timervec): M-mode interrupt forwarder (mtvec)
 *
 * Per-hart mscratch layout (boot/start.c mtrap_scratch[hart][8]):
 *    0(a0) : saved a1
 *    8(a0) : saved a2
 *   16(a0) : saved a3
 *   24(a0) : CLINT_MTIMECMP(hart) physical address
 *   32(a0) : TIMER_INTERVAL_CYCLES
 *   40(a0) : CLINT_MSIP(hart) physical address
 *   48(a0) : &hart_irq_flags[hart] physical address
 * ========================================================================= */
.global mtrapvec
.global timervec
.balign 4
mtrapvec:
timervec:
    csrrw   a0, mscratch, a0
    sd      a1,  0(a0)
    sd      a2,  8(a0)
    sd      a3, 16(a0)

    /* Verify asynchronous M-mode interrupt (MSB == 1) and extract cause code */
    csrr    a1, mcause
    bgez    a1, .Lmtrap_done
    slli    a1, a1, 1
    srli    a1, a1, 1

    li      a2, 7               /* Machine Timer Interrupt */
    beq     a1, a2, .Lmtrap_timer

    li      a2, 3               /* Machine Software Interrupt (Cross-Hart IPI) */
    beq     a1, a2, .Lmtrap_ipi

    j       .Lmtrap_done

.Lmtrap_timer:
    /* Re-arm CLINT_MTIMECMP(hart) = *(uint64_t *)CLINT_MTIME + interval */
    ld      a1, 24(a0)
    ld      a2, 32(a0)
    li      a3, CLINT_MTIME
    ld      a3,  0(a3)
    add     a3, a3, a2
    sd      a3,  0(a1)

    /* Atomically set HART_IRQ_TIMER (1) and raise S-mode SSIP (2) */
    ld      a1, 48(a0)
    li      a2, 1
    amoor.w zero, a2, (a1)
    li      a1, 2
    csrs    mip, a1
    j       .Lmtrap_done

.Lmtrap_ipi:
    /* Acknowledge CLINT_MSIP(hart), set HART_IRQ_IPI (2), and raise SSIP (2) */
    ld      a1, 40(a0)
    sw      zero, 0(a1)

    ld      a1, 48(a0)
    li      a2, 2
    amoor.w zero, a2, (a1)
    li      a1, 2
    csrs    mip, a1

.Lmtrap_done:
    ld      a3, 16(a0)
    ld      a2,  8(a0)
    ld      a1,  0(a0)
    csrrw   a0, mscratch, a0
    mret
