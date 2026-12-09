#ifndef RISCV_SMP_TRAP_H
#define RISCV_SMP_TRAP_H

#include "types.h"

#define SCAUSE_INTERRUPT_MASK   (1UL << 63)
#define SCAUSE_CODE_MASK        (~SCAUSE_INTERRUPT_MASK)

/* Supervisor Interrupt Codes */
#define IRQ_S_SOFT              1UL
#define IRQ_S_TIMER             5UL
#define IRQ_S_EXT               9UL

/* Synchronous Exception Codes */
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

/* CLINT timer tick interval (~10 ms on QEMU virt 10 MHz clock) */
#define TIMER_INTERVAL_CYCLES   100000UL

#ifndef __ASSEMBLER__

/*
 * Supervisor-mode kernel trap frame saved on the interrupted kernel stack
 * by kernelvec (kernel/trap/trap.S). Total frame size: 288 bytes.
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

/*
 * Per-process user-mode trapframe mapped at TRAPFRAME (TRAMPOLINE - PAGE_SIZE).
 * Offsets 0..280 must match kernel/trap/trampoline.S exactly.
 */
struct user_trapframe {
    /*   0 */ uint64_t kernel_satp;     /* Kernel page table token        */
    /*   8 */ uint64_t kernel_sp;       /* Top of process's kernel stack  */
    /*  16 */ uint64_t kernel_trap;     /* Address of usertrap()          */
    /*  24 */ uint64_t epc;             /* Saved user program counter     */
    /*  32 */ uint64_t kernel_hartid;   /* Saved kernel tp (hartid)       */
    /*  40 */ uint64_t ra;
    /*  48 */ uint64_t sp;
    /*  56 */ uint64_t gp;
    /*  64 */ uint64_t tp;
    /*  72 */ uint64_t t0;
    /*  80 */ uint64_t t1;
    /*  88 */ uint64_t t2;
    /*  96 */ uint64_t s0;
    /* 104 */ uint64_t s1;
    /* 112 */ uint64_t a0;
    /* 120 */ uint64_t a1;
    /* 128 */ uint64_t a2;
    /* 136 */ uint64_t a3;
    /* 144 */ uint64_t a4;
    /* 152 */ uint64_t a5;
    /* 160 */ uint64_t a6;
    /* 168 */ uint64_t a7;
    /* 176 */ uint64_t s2;
    /* 184 */ uint64_t s3;
    /* 192 */ uint64_t s4;
    /* 200 */ uint64_t s5;
    /* 208 */ uint64_t s6;
    /* 216 */ uint64_t s7;
    /* 224 */ uint64_t s8;
    /* 232 */ uint64_t s9;
    /* 240 */ uint64_t s10;
    /* 248 */ uint64_t s11;
    /* 256 */ uint64_t t3;
    /* 264 */ uint64_t t4;
    /* 272 */ uint64_t t5;
    /* 280 */ uint64_t t6;
};

void     trap_init(void);
void     trap_init_hart(void);
void     kernel_trap(struct trap_regs *regs);
void     usertrap(void);
void     usertrapret(void) __attribute__((noreturn));
uint64_t trap_get_ticks(void);

#endif /* !__ASSEMBLER__ */

#endif /* RISCV_SMP_TRAP_H */
