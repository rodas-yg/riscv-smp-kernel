/*
 * kernel/trap/trap.c
 *
 * Supervisor-mode interrupt & exception dispatcher.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "trap.h"
#include "sched.h"

extern void kernelvec(void);

static struct spinlock tick_lock;
static volatile uint64_t global_ticks = 0;

void trap_init(void)
{
    spin_init(&tick_lock, "time_ticks");
}

void trap_init_hart(void)
{
    w_stvec((uint64_t)kernelvec);
}

uint64_t trap_get_ticks(void)
{
    return __atomic_load_n(&global_ticks, __ATOMIC_ACQUIRE);
}

static void handle_timer_tick(void)
{
    /* Acknowledge forwarded M-mode timer software interrupt */
    w_sip(r_sip() & ~SIP_SSIP);

    if (cpuid() == 0) {
        spin_lock(&tick_lock);
        global_ticks++;
        spin_unlock(&tick_lock);
    }

    sched_tick();
}

void kernel_trap(struct trap_regs *regs)
{
    uint64_t scause  = regs->scause;
    uint64_t sepc    = regs->sepc;
    uint64_t sstatus = regs->sstatus;

    if ((sstatus & SSTATUS_SPP) == 0) {
        kpanic("kernel_trap: trap did not originate from Supervisor mode");
    }

    if (intr_get()) {
        kpanic("kernel_trap: interrupts unexpectedly enabled on trap entry");
    }

    if (scause & SCAUSE_INTERRUPT_MASK) {
        uint64_t irq = scause & SCAUSE_CODE_MASK;
        switch (irq) {
        case IRQ_S_SOFT:
        case IRQ_S_TIMER:
            handle_timer_tick();
            break;
        case IRQ_S_EXT:
            /* Milestone 4+: PLIC external device interrupt dispatch */
            break;
        default:
            kprintf("[trap] hart %d unhandled IRQ code=%lu sepc=0x%lx\n",
                    cpuid(), irq, sepc);
            kpanic("unhandled supervisor interrupt");
        }
    } else {
        kprintf("\n[EXCEPTION] hart %d scause=%lu sepc=0x%lx stval=0x%lx\n",
                cpuid(), scause, sepc, regs->stval);
        kpanic("fatal kernel exception");
    }

    regs->sepc    = sepc;
    regs->sstatus = sstatus;
}
