#ifndef RISCV_SMP_RISCV_H
#define RISCV_SMP_RISCV_H

#include "types.h"

/* =========================================================================
 * QEMU 'virt' Machine Physical Memory & IRQ Map
 * ========================================================================= */
#define QEMU_TEST_FINISHER  0x00100000UL
#define FINISHER_PASS       0x5555U
#define FINISHER_FAIL       0x3333U

#define CLINT_BASE          0x02000000UL
#define CLINT_MSIP(hart)    (CLINT_BASE + 4UL * (uint64_t)(hart))
#define CLINT_MTIMECMP(h)   (CLINT_BASE + 0x4000UL + 8UL * (uint64_t)(h))
#define CLINT_MTIME         (CLINT_BASE + 0xBFF8UL)

#define PLIC_BASE           0x0c000000UL
#define PLIC_SIZE           0x00400000UL

#define UART0_BASE          0x10000000UL
#define VIRTIO0_BASE        0x10001000UL

#define VIRTIO0_IRQ         1
#define UART0_IRQ           10

#define DRAM_SIZE           (128UL * 1024UL * 1024UL)
#ifdef HOST_SMP_TEST
extern uintptr_t host_kernbase;
#define KERNBASE            host_kernbase
#else
#define KERNBASE            0x80000000UL
#endif
#define PHYSTOP             (KERNBASE + DRAM_SIZE)

/* =========================================================================
 * Sv39 Virtual Address Space Layout & PTE Flags
 * ========================================================================= */
#define MAXVA               (1UL << (9 + 9 + 9 + 12 - 1))   /* 0x4000000000 */
#define TRAMPOLINE          (MAXVA - PAGE_SIZE)
#define TRAPFRAME           (TRAMPOLINE - PAGE_SIZE)

#define SATP_SV39           (8UL << 60)
#define MAKE_SATP(pt)       (SATP_SV39 | (((uint64_t)(pt)) >> 12))

#define PTE_V               (1UL << 0)
#define PTE_R               (1UL << 1)
#define PTE_W               (1UL << 2)
#define PTE_X               (1UL << 3)
#define PTE_U               (1UL << 4)
#define PTE_G               (1UL << 5)
#define PTE_A               (1UL << 6)
#define PTE_D               (1UL << 7)
#define PTE_COW             (1UL << 8)  /* Software RSW bit: Copy-on-Write */

#define PA2PTE(pa)          ((((uint64_t)(pa)) >> 12) << 10)
#define PTE2PA(pte)         ((((uint64_t)(pte)) >> 10) << 12)
#define PTE_FLAGS(pte)      ((uint64_t)(pte) & 0x3FFUL)

#define PXMASK              0x1FFUL
#define PXSHIFT(level)      (12 + (9 * (level)))
#define PX(level, va)       ((((uint64_t)(va)) >> PXSHIFT(level)) & PXMASK)

/* Per-hart M->S interrupt forwarding reason flags */
#define HART_IRQ_TIMER      (1U << 0)
#define HART_IRQ_IPI        (1U << 1)

/* =========================================================================
 * RISC-V Privileged Architecture CSR Bit Definitions
 * ========================================================================= */
#define MSTATUS_MPP_MASK    (3UL << 11)
#define MSTATUS_MPP_M       (3UL << 11)
#define MSTATUS_MPP_S       (1UL << 11)
#define MSTATUS_MPP_U       (0UL << 11)
#define MSTATUS_MIE         (1UL << 3)

#define MIE_MEIE            (1UL << 11)
#define MIE_MTIE            (1UL << 7)
#define MIE_MSIE            (1UL << 3)

#define SSTATUS_SPP         (1UL << 8)
#define SSTATUS_SPIE        (1UL << 5)
#define SSTATUS_UPIE        (1UL << 4)
#define SSTATUS_SIE         (1UL << 1)
#define SSTATUS_UIE         (1UL << 0)

#define SIE_SEIE            (1UL << 9)
#define SIE_STIE            (1UL << 5)
#define SIE_SSIE            (1UL << 1)

#define SIP_SSIP            (1UL << 1)

#ifndef __ASSEMBLER__

typedef uint64_t pte_t;
typedef uint64_t *pagetable_t;

extern volatile uint32_t hart_irq_flags[NCPU];

/* =========================================================================
 * Inline CSR & CPU Control Helpers
 * ========================================================================= */

#ifdef HOST_SMP_TEST

#include <string.h>

uint64_t host_get_tp(void);
void     host_set_tp(uint64_t x);
bool     host_intr_get(void);
void     host_intr_on(void);
void     host_intr_off(void);
uint64_t host_rdtime(void);
uint64_t host_rdcycle(void);
uint64_t host_get_satp(void);
void     host_set_satp(uint64_t x);

static inline uint64_t r_tp(void)                  { return host_get_tp(); }
static inline void     w_tp(uint64_t x)            { host_set_tp(x); }
static inline bool     intr_get(void)              { return host_intr_get(); }
static inline void     intr_on(void)               { host_intr_on(); }
static inline void     intr_off(void)              { host_intr_off(); }
static inline uint64_t r_time(void)                { return host_rdtime(); }
static inline uint64_t r_cycle(void)               { return host_rdcycle(); }
static inline uint64_t r_satp(void)                { return host_get_satp(); }
static inline void     w_satp(uint64_t x)          { host_set_satp(x); }
static inline void     sfence_vma(void)            { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void     sfence_vma_addr(uintptr_t va) { (void)va; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void     cpu_relax(void)             { __asm__ volatile("" : : : "memory"); }
static inline void     wfi(void)                   { __asm__ volatile("" : : : "memory"); }

#else /* !HOST_SMP_TEST */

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

static inline void w_mcounteren(uint64_t x)
{
    __asm__ volatile("csrw mcounteren, %0" : : "r"(x));
}

static inline void w_scounteren(uint64_t x)
{
    __asm__ volatile("csrw scounteren, %0" : : "r"(x));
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

static inline uint64_t r_cycle(void)
{
    uint64_t x;
    __asm__ volatile("csrr %0, cycle" : "=r"(x));
    return x;
}

static inline void sfence_vma(void)
{
    __asm__ volatile("sfence.vma zero, zero" : : : "memory");
}

static inline void sfence_vma_addr(uintptr_t va)
{
    __asm__ volatile("sfence.vma %0, zero" : : "r"(va) : "memory");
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

#endif /* !HOST_SMP_TEST */

/* =========================================================================
 * Console / UART & QEMU Finisher Prototypes (kernel/uart.c)
 * ========================================================================= */
void uart_init(void);
void uart_putc_raw(char c);
void uart_putc(char c);
void uart_puts(const char *s);
int  uart_getc_nonblock(void);
void uart_intr(void);
void kprintf(const char *fmt, ...);
void kpanic(const char *msg) __attribute__((noreturn));
void qemu_exit(int exit_code) __attribute__((noreturn));

#ifndef HOST_SMP_TEST
/* =========================================================================
 * Freestanding Memory & String Primitives (kernel/string.c)
 * ========================================================================= */
void  *memset(void *dst, int c, size_t n);
void  *memcpy(void *dst, const void *src, size_t n);
void  *memmove(void *dst, const void *src, size_t n);
int    memcmp(const void *s1, const void *s2, size_t n);
size_t strlen(const char *s);
char  *strncpy(char *dst, const char *src, size_t n);
int    strncmp(const char *p, const char *q, size_t n);
#endif /* !HOST_SMP_TEST */

#endif /* !__ASSEMBLER__ */

#endif /* RISCV_SMP_RISCV_H */
