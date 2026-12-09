#ifndef RISCV_SMP_RISCV_H
#define RISCV_SMP_RISCV_H

#include "types.h"

/* =========================================================================
 * QEMU 'virt' Machine Physical Memory Map
 * ========================================================================= */
#define QEMU_TEST_FINISHER  0x00100000UL
#define FINISHER_PASS       0x5555U
#define FINISHER_FAIL       0x3333U

#define CLINT_BASE          0x02000000UL
#define CLINT_MSIP(hart)    (CLINT_BASE + 4UL * (uint64_t)(hart))
#define CLINT_MTIMECMP(h)   (CLINT_BASE + 0x4000UL + 8UL * (uint64_t)(h))
#define CLINT_MTIME         (CLINT_BASE + 0xBFF8UL)

#define PLIC_BASE           0x0c000000UL
#define UART0_BASE          0x10000000UL

#define KERNBASE            0x80000000UL
#define PHYSTOP             (KERNBASE + 128UL * 1024UL * 1024UL)

/* =========================================================================
 * RISC-V Privileged Architecture CSR Bit Definitions
 * ========================================================================= */

/* Machine Status (mstatus) */
#define MSTATUS_MPP_MASK    (3UL << 11)
#define MSTATUS_MPP_M       (3UL << 11)
#define MSTATUS_MPP_S       (1UL << 11)
#define MSTATUS_MPP_U       (0UL << 11)
#define MSTATUS_MIE         (1UL << 3)

/* Machine Interrupt Enable (mie) */
#define MIE_MEIE            (1UL << 11)
#define MIE_MTIE            (1UL << 7)
#define MIE_MSIE            (1UL << 3)

/* Supervisor Status (sstatus) */
#define SSTATUS_SPP         (1UL << 8)  /* Previous mode: 1 = Supervisor, 0 = User */
#define SSTATUS_SPIE        (1UL << 5)  /* Supervisor Previous Interrupt Enable    */
#define SSTATUS_UPIE        (1UL << 4)
#define SSTATUS_SIE         (1UL << 1)  /* Supervisor Interrupt Enable             */
#define SSTATUS_UIE         (1UL << 0)

/* Supervisor Interrupt Enable / Pending (sie / sip) */
#define SIE_SEIE            (1UL << 9)  /* External   */
#define SIE_STIE            (1UL << 5)  /* Timer      */
#define SIE_SSIE            (1UL << 1)  /* Software   */

#define SIP_SSIP            (1UL << 1)

/* Sv39 Page Table Constants (for Milestone 2 Virtual Memory) */
#define SATP_SV39           (8UL << 60)
#define MAKE_SATP(pagetable) (SATP_SV39 | (((uint64_t)(pagetable)) >> 12))

#ifndef __ASSEMBLER__

/* =========================================================================
 * Inline CSR & CPU Control Helpers
 * ========================================================================= */

static inline uint64_t r_mhartid(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, mhartid" : "=r"(x));
    return x;
}

static inline uint64_t r_mstatus(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, mstatus" : "=r"(x));
    return x;
}

static inline void w_mstatus(uint64_t x)
{
    __asm__ volatile("csrw mstatus, %0" : : "r"(x));
}

static inline void w_mepc(uint64_t x)
{
    __asm__ volatile("csrw mepc, %0" : : "r"(x));
}

static inline uint64_t r_mie(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, mie" : "=r"(x));
    return x;
}

static inline void w_mie(uint64_t x)
{
    __asm__ volatile("csrw mie, %0" : : "r"(x));
}

static inline void w_mtvec(uint64_t x)
{
    __asm__ volatile("csrw mtvec, %0" : : "r"(x));
}

static inline void w_medeleg(uint64_t x)
{
    __asm__ volatile("csrw medeleg, %0" : : "r"(x));
}

static inline void w_mideleg(uint64_t x)
{
    __asm__ volatile("csrw mideleg, %0" : : "r"(x));
}

static inline void w_mscratch(uint64_t x)
{
    __asm__ volatile("csrw mscratch, %0" : : "r"(x));
}

static inline void w_pmpaddr0(uint64_t x)
{
    __asm__ volatile("csrw pmpaddr0, %0" : : "r"(x));
}

static inline void w_pmpcfg0(uint64_t x)
{
    __asm__ volatile("csrw pmpcfg0, %0" : : "r"(x));
}

static inline uint64_t r_sstatus(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, sstatus" : "=r"(x));
    return x;
}

static inline void w_sstatus(uint64_t x)
{
    __asm__ volatile("csrw sstatus, %0" : : "r"(x));
}

static inline uint64_t r_sip(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, sip" : "=r"(x));
    return x;
}

static inline void w_sip(uint64_t x)
{
    __asm__ volatile("csrw sip, %0" : : "r"(x));
}

static inline uint64_t r_sie(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, sie" : "=r"(x));
    return x;
}

static inline void w_sie(uint64_t x)
{
    __asm__ volatile("csrw sie, %0" : : "r"(x));
}

static inline uint64_t r_stvec(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, stvec" : "=r"(x));
    return x;
}

static inline void w_stvec(uint64_t x)
{
    __asm__ volatile("csrw stvec, %0" : : "r"(x));
}

static inline uint64_t r_scause(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, scause" : "=r"(x));
    return x;
}

static inline uint64_t r_sepc(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, sepc" : "=r"(x));
    return x;
}

static inline void w_sepc(uint64_t x)
{
    __asm__ volatile("csrw sepc, %0" : : "r"(x));
}

static inline uint64_t r_stval(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, stval" : "=r"(x));
    return x;
}

static inline uint64_t r_satp(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, satp" : "=r"(x));
    return x;
}

static inline void w_satp(uint64_t x)
{
    __asm__ volatile("csrw satp, %0" : : "r"(x));
}

/*
 * Each hart stores its hart ID in tp (x4) during M-mode start() before
 * dropping to S-mode, allowing O(1) lockless cpuid() lookups in S-mode.
 */
static inline uint64_t r_tp(void)
{
    uint64_t x;
    __asm__ volatile("mv %0, tp" : "=r"(x));
    return x;
}

static inline void w_tp(uint64_t x)
{
    __asm__ volatile("mv tp, %0" : : "r"(x));
}

static inline uint64_t r_sp(void)
{
    uint64_t x;
    __asm__ volatile("mv %0, sp" : "=r"(x));
    return x;
}

static inline uint64_t r_time(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, time" : "=r"(x));
    return x;
}

static inline void sfence_vma(void)
{
    __asm__ volatile("sfence.vma zero, zero" : : : "memory");
}

static inline void intr_on(void)
{
    w_sstatus(r_sstatus() | SSTATUS_SIE);
}

static inline void intr_off(void)
{
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
}

static inline bool intr_get(void)
{
    return (r_sstatus() & SSTATUS_SIE) != 0;
}

static inline void cpu_relax(void)
{
    __asm__ volatile("" : : : "memory");
}

static inline void wfi(void)
{
    __asm__ volatile("wfi");
}

/* =========================================================================
 * Console / UART & QEMU Test Finisher Prototypes (implemented in kernel/uart.c)
 * ========================================================================= */
void uart_init(void);
void uart_putc_raw(char c);
void uart_putc(char c);
void uart_puts(const char *s);
void kprintf(const char *fmt, ...);
void kpanic(const char *msg) __attribute__((noreturn));
void qemu_exit(int exit_code) __attribute__((noreturn));

#endif /* !__ASSEMBLER__ */

#endif /* RISCV_SMP_RISCV_H */
