/*
 * boot/start.c
 *
 * M-mode hardware initialization, CLINT timer setup, privilege drop (M -> S),
 * and coordinated SMP hart bring-up in kmain().
 */

#include "types.h"
#include "riscv.h"
#include "trap.h"
#include "sched.h"

/* Defined in kernel/trap/trap.S */
extern void timervec(void);

/* Per-hart scratch area used by M-mode timervec [a1, a2, a3, mtimecmp_pa, interval] */
static uint64_t timer_scratch[NCPU][5] __attribute__((aligned(16)));

/* Barrier flag releasing secondary harts once hart 0 initializes core subsystems */
static volatile uint32_t smp_boot_released = 0;

/*
 * Default no-op test hook. Linked test binaries (build/kernel_test.elf)
 * override this strong symbol via tests/test_boot.c.
 */
__attribute__((weak)) void kernel_run_tests(void)
{
}

void kmain(void) __attribute__((noreturn));

static void timer_init_hart(uint64_t hartid)
{
    volatile uint64_t *mtime    = (volatile uint64_t *)CLINT_MTIME;
    volatile uint64_t *mtimecmp = (volatile uint64_t *)CLINT_MTIMECMP(hartid);

    *mtimecmp = *mtime + TIMER_INTERVAL_CYCLES;

    uint64_t *scratch = timer_scratch[hartid];
    scratch[3] = CLINT_MTIMECMP(hartid);
    scratch[4] = TIMER_INTERVAL_CYCLES;
    w_mscratch((uint64_t)scratch);

    w_mtvec((uint64_t)timervec);
    w_mstatus(r_mstatus() | MSTATUS_MIE);
    w_mie(r_mie() | MIE_MTIE);
}

/*
 * Executed in M-mode by every hart immediately after boot/entry.S.
 */
void start(void)
{
    uint64_t hartid = r_mhartid();

    /* Set M-mode Previous Privilege to Supervisor Mode for mret */
    uint64_t mstatus = r_mstatus();
    mstatus &= ~MSTATUS_MPP_MASK;
    mstatus |= MSTATUS_MPP_S;
    w_mstatus(mstatus);

    /* Jump to kmain() upon executing mret */
    w_mepc((uint64_t)kmain);

    /* Disable virtual memory paging initially (identity physical mapping) */
    w_satp(0);

    /* Delegate synchronous exceptions and supervisor interrupts to S-mode */
    w_medeleg(0xffffUL);
    w_mideleg(0xffffUL);
    w_sie(r_sie() | SIE_SEIE | SIE_STIE | SIE_SSIE);

    /* Configure Physical Memory Protection (PMP) to grant S-mode full access */
    w_pmpaddr0(0x3fffffffffffffUL);
    w_pmpcfg0(0x0fUL);

    /* Arm per-hart CLINT timer in M-mode */
    timer_init_hart(hartid);

    /* Store hart ID in tp register for S-mode cpuid() */
    w_tp(hartid);

    /* Transition to S-mode and jump to kmain() */
    __asm__ volatile("mret");
}

/*
 * Supervisor-mode kernel entry point executed by all harts.
 */
void kmain(void)
{
    int hart = cpuid();

    if (hart == 0) {
        uart_init();
        sched_init();
        trap_init();
        trap_init_hart();

        kprintf("\n====================================================\n");
        kprintf(" riscv-smp-kernel: 64-bit RISC-V Preemptive SMP OS\n");
        kprintf("====================================================\n");
        kprintf("[boot] hart 0 initialized UART, traps, and scheduler\n");

        sched_hart_online();
        __atomic_store_n(&smp_boot_released, 1U, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&smp_boot_released, __ATOMIC_ACQUIRE) == 0U) {
            cpu_relax();
        }
        trap_init_hart();
        sched_hart_online();
        kprintf("[boot] hart %d online (sp=0x%lx)\n", hart, r_sp());
    }

    /* Execute linked boot test harness if built in test mode */
    kernel_run_tests();

    /* Enter per-hart preemptive scheduler loop */
    scheduler();
}
