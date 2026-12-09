#ifndef RISCV_SMP_TRAP_H
#define RISCV_SMP_TRAP_H

#include "types.h"

/* scause MSB (bit 63 on RV64) indicates an asynchronous interrupt */
#define SCAUSE_INTERRUPT_MASK   (1UL << 63)
#define SCAUSE_CODE_MASK        (~SCAUSE_INTERRUPT_MASK)

/* Supervisor Interrupt Codes (when SCAUSE_INTERRUPT_MASK is set) */
#define IRQ_S_SOFT              1UL
#define IRQ_S_TIMER             5UL
#define IRQ_S_EXT               9UL

/* Synchronous Exception Codes (when SCAUSE_INTERRUPT_MASK is clear) */
#define EXC_INST_MISALIGNED     0UL
#define EXC_INST_ACCESS         1UL
#define EXC_ILLEGAL_INST        2UL
#define EXC_BREAKPOINT          3UL
#define EXC_LOAD_MISALIGNED     4UL
#define EXC_LOAD_ACCESS         5UL
#define EXC_STORE_MISALIGNED    6UL
#define EXC_STORE_ACCESS        7UL
#define EXC_ECALL_U             8UL
#define EXC_ECALL_S             9UL
#define EXC_INST_PAGE_FAULT     12UL
#define EXC_LOAD_PAGE_FAULT     13UL
#define EXC_STORE_PAGE_FAULT    15UL

/* Default CLINT timer interval (~10 ms on QEMU virt's 10 MHz timebase) */
#define TIMER_INTERVAL_CYCLES   100000UL

#ifndef __ASSEMBLER__

/*
 * Saved register frame created on the kernel stack by kernelvec (trap.S).
 * Must match the exact 288-byte layout in kernel/trap/trap.S.
 */
struct trap_regs {
    uint64_t ra;
    uint64_t sp;
    uint64_t gp;
    uint64_t tp;
    uint64_t t0, t1, t2;
    uint64_t s0, s1;
    uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
    uint64_t s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
    uint64_t t3, t4, t5, t6;
    uint64_t sepc;
    uint64_t sstatus;
    uint64_t scause;
    uint64_t stval;
};

void trap_init(void);
void trap_init_hart(void);
void kernel_trap(struct trap_regs *regs);
uint64_t trap_get_ticks(void);

#endif /* !__ASSEMBLER__ */

#endif /* RISCV_SMP_TRAP_H */
