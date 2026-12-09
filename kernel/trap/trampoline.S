/*
 * kernel/trap/trampoline.S
 *
 * Position-independent U-mode <-> S-mode trap trampoline page.
 * Linked into dedicated 4 KiB section 'trampsec' (_trampoline) and mapped at
 * virtual address TRAMPOLINE (MAXVA - PAGE_SIZE) in both kernel and user Sv39
 * page tables without PTE_U so supervisor transitions execute across satp
 * switches at an identical virtual address.
 */

#include "riscv.h"

.section trampsec, "ax"
.global trampoline
.balign 4
trampoline:

/* =========================================================================
 * uservec: U-mode trap entry vector
 * Entered in S-mode at TRAMPOLINE + (uservec - trampoline) while satp still
 * points to the user page table and sscratch holds TRAPFRAME.
 * ========================================================================= */
.global uservec
.balign 4
uservec:
    /* Swap user a0 with TRAPFRAME virtual address stored in sscratch */
    csrrw   a0, sscratch, a0

    /* Save user general-purpose registers into struct user_trapframe */
    sd      ra,  40(a0)
    sd      sp,  48(a0)
    sd      gp,  56(a0)
    sd      tp,  64(a0)
    sd      t0,  72(a0)
    sd      t1,  80(a0)
    sd      t2,  88(a0)
    sd      s0,  96(a0)
    sd      s1, 104(a0)
    sd      a1, 120(a0)
    sd      a2, 128(a0)
    sd      a3, 136(a0)
    sd      a4, 144(a0)
    sd      a5, 152(a0)
    sd      a6, 160(a0)
    sd      a7, 168(a0)
    sd      s2, 176(a0)
    sd      s3, 184(a0)
    sd      s4, 192(a0)
    sd      s5, 200(a0)
    sd      s6, 208(a0)
    sd      s7, 216(a0)
    sd      s8, 224(a0)
    sd      s9, 232(a0)
    sd      s10, 240(a0)
    sd      s11, 248(a0)
    sd      t3, 256(a0)
    sd      t4, 264(a0)
    sd      t5, 272(a0)
    sd      t6, 280(a0)

    /* Save original user a0 from sscratch into trapframe->a0 */
    csrr    t0, sscratch
    sd      t0, 112(a0)

    /* Load kernel stack pointer, hartid, usertrap handler, and kernel satp */
    ld      sp,   8(a0)
    ld      tp,  32(a0)
    ld      t0,  16(a0)
    ld      t1,   0(a0)

    /* Switch from user page table to kernel page table and enter usertrap() */
    sfence.vma zero, zero
    csrw    satp, t1
    sfence.vma zero, zero
    jr      t0

/* =========================================================================
 * userret(uint64_t trapframe_va, uint64_t user_satp)
 * Invoked from usertrapret() at TRAMPOLINE + (userret - trampoline) with:
 *   a0 = TRAPFRAME
 *   a1 = MAKE_SATP(t->pagetable)
 * Switches to the user page table, restores all user GPRs, arms sscratch
 * with TRAPFRAME, and executes sret into U-mode.
 * ========================================================================= */
.global userret
.balign 4
userret:
    /* Switch from kernel page table to user page table */
    sfence.vma zero, zero
    csrw    satp, a1
    sfence.vma zero, zero

    /* Stage user's a0 return value in sscratch */
    ld      t0, 112(a0)
    csrw    sscratch, t0

    /* Restore all user GPRs except a0 from struct user_trapframe */
    ld      ra,  40(a0)
    ld      sp,  48(a0)
    ld      gp,  56(a0)
    ld      tp,  64(a0)
    ld      t0,  72(a0)
    ld      t1,  80(a0)
    ld      t2,  88(a0)
    ld      s0,  96(a0)
    ld      s1, 104(a0)
    ld      a1, 120(a0)
    ld      a2, 128(a0)
    ld      a3, 136(a0)
    ld      a4, 144(a0)
    ld      a5, 152(a0)
    ld      a6, 160(a0)
    ld      a7, 168(a0)
    ld      s2, 176(a0)
    ld      s3, 184(a0)
    ld      s4, 192(a0)
    ld      s5, 200(a0)
    ld      s6, 208(a0)
    ld      s7, 216(a0)
    ld      s8, 224(a0)
    ld      s9, 232(a0)
    ld      s10, 240(a0)
    ld      s11, 248(a0)
    ld      t3, 256(a0)
    ld      t4, 264(a0)
    ld      t5, 272(a0)
    ld      t6, 280(a0)

    /* Restore user a0 while placing TRAPFRAME back into sscratch */
    csrrw   a0, sscratch, a0

    /* Return to U-mode at sepc */
    sret
