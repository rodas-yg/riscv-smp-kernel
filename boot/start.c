/*
 * boot/start.c
 *
 * M-mode hardware bring-up, PMP & counter delegation, CLINT timer & MSIP IPI
 * setup, privilege drop (M -> S), and coordinated multi-hart Sv39 SMP boot.
 */

#include "types.h"
#include "riscv.h"
#include "pmm.h"
#include "kalloc.h"
#include "vm.h"
#include "ipi.h"
#include "rcu.h"
#include "trap.h"
#include "sched.h"
#include "proc.h"
#include "plic.h"
#include "virtio.h"
#include "parallel.h"
#include "monitor.h"

/* Defined in kernel/trap/trap.S */
extern void mtrapvec(void);

/* Defined in user/initcode.c (embedded RV64 user init payload) */
extern const uint8_t user_initcode[];
extern const size_t  user_initcode_size;

/* Per-hart atomic M->S interrupt reason flags (HART_IRQ_TIMER | HART_IRQ_IPI) */
volatile uint32_t hart_irq_flags[NCPU];

/*
 * Per-hart M-mode scratch area used by mtrapvec:
 *   [0..2] saved a1, a2, a3
 *   [3]    CLINT_MTIMECMP(hart) physical address
 *   [4]    TIMER_INTERVAL_CYCLES
 *   [5]    CLINT_MSIP(hart) physical address
 *   [6]    &hart_irq_flags[hart] physical address
 */
static uint64_t mtrap_scratch[NCPU][8] __attribute__((aligned(64)));

static volatile uint32_t smp_boot_released = 0;

/*
 * Default boot hook for standalone interactive kernel (spawns user init).
 * Overridden by strong kernel_run_tests() in tests/test_all.c during 'make test'.
 */
__attribute__((weak)) void kernel_run_tests(void)
{
    if (cpuid() == 0) {
        if (user_initcode_size > 0) {
            struct task *init = proc_create_user(user_initcode, user_initcode_size, "init");
            if (init != NULL) {
                kprintf("[boot] spawned user-mode init process (pid=%d, size=%lu B)\n",
                        init->tid, (uint64_t)user_initcode_size);
            }
        }
        monitor_start();
    }
}

void kmain(void) __attribute__((noreturn));

static void mtrap_init_hart(uint64_t hartid)
{
    volatile uint64_t *mtime    = (volatile uint64_t *)CLINT_MTIME;
    volatile uint64_t *mtimecmp = (volatile uint64_t *)CLINT_MTIMECMP(hartid);
    volatile uint32_t *msip     = (volatile uint32_t *)CLINT_MSIP(hartid);

    *msip     = 0;
    *mtimecmp = *mtime + TIMER_INTERVAL_CYCLES;
    hart_irq_flags[hartid] = 0;

    uint64_t *scratch = mtrap_scratch[hartid];
    scratch[3] = CLINT_MTIMECMP(hartid);
    scratch[4] = TIMER_INTERVAL_CYCLES;
    scratch[5] = CLINT_MSIP(hartid);
    scratch[6] = (uint64_t)&hart_irq_flags[hartid];
    w_mscratch((uint64_t)scratch);

    w_mtvec((uint64_t)mtrapvec);
    w_mstatus(r_mstatus() | MSTATUS_MIE);
    w_mie(r_mie() | MIE_MTIE | MIE_MSIE);
}

void start(void)
{
    uint64_t hartid = r_mhartid();

    /* Configure mret target privilege = Supervisor Mode */
    uint64_t mstatus = r_mstatus();
    mstatus &= ~MSTATUS_MPP_MASK;
    mstatus |= MSTATUS_MPP_S;
    w_mstatus(mstatus);

    w_mepc((uint64_t)kmain);
    w_satp(0);

    /* Delegate exceptions & supervisor interrupts to S-mode */
    w_medeleg(0xffffUL);
    w_mideleg(0xffffUL);
    w_sie(r_sie() | SIE_SEIE | SIE_STIE | SIE_SSIE);

    /* Permit S-mode and U-mode access to cycle/time/instret counters */
    w_mcounteren(0x7UL);
    w_scounteren(0x7UL);

    /* Open PMP range across physical address space for S-mode */
    w_pmpaddr0(0x3fffffffffffffUL);
    w_pmpcfg0(0x0fUL);

    /* Arm M-mode CLINT timer and MSIP cross-hart IPI vector */
    mtrap_init_hart(hartid);

    /* Pin hartid in tp for S-mode cpuid() */
    w_tp(hartid);

    __asm__ volatile("mret");
}

void kmain(void)
{
    int hart = cpuid();

    if (hart == 0) {
        uart_init();
        kprintf("\n========================================================\n");
        kprintf(" riscv-smp-kernel: 64-bit RISC-V Preemptive SMP Kernel\n");
        kprintf("========================================================\n");

        pmm_init();
        kalloc_init();
        kvm_init();
        kvm_init_hart();

        ipi_init();
        rcu_init();
        sched_init();
        trap_init();
        trap_init_hart();
        plic_init();
        plic_init_hart();
        virtio_blk_init();
        par_init();

        sched_hart_online();
        kprintf("[boot] hart 0 online (Sv39 paging enabled, free_pages=%lu)\n",
                pmm_free_page_count());

        __atomic_store_n(&smp_boot_released, 1U, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&smp_boot_released, __ATOMIC_ACQUIRE) == 0U) {
            cpu_relax();
        }
        kvm_init_hart();
        trap_init_hart();
        plic_init_hart();
        sched_hart_online();
        kprintf("[boot] hart %d online (Sv39 satp=0x%lx, sp=0x%lx)\n",
                hart, r_satp(), r_sp());
    }

    kernel_run_tests();
    scheduler();
}
