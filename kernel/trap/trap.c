/*
 * kernel/trap/trap.c
 *
 * Supervisor-mode & User-mode interrupt, syscall, and Copy-on-Write page fault
 * dispatcher, plus U-mode trampoline return preparation (usertrapret).
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "trap.h"
#include "sched.h"
#include "proc.h"
#include "syscall.h"
#include "vm.h"
#include "ipi.h"
#include "rcu.h"
#include "plic.h"
#include "virtio.h"

extern void kernelvec(void);
extern char trampoline[];
extern char uservec[];
extern char userret[];

extern struct spinlock tick_lock;
extern volatile uint64_t global_ticks;

struct spinlock tick_lock;
volatile uint64_t global_ticks = 0;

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

/*
 * Services forwarded M->S software interrupts (CLINT timer ticks and MSIP
 * cross-hart IPIs) as well as direct supervisor timer traps.
 * Returns true if the currently running task should yield the CPU.
 */
static bool handle_supervisor_soft_or_timer(bool from_user)
{
    /* Clear Supervisor Software Interrupt Pending bit */
    w_sip(r_sip() & ~SIP_SSIP);

    uint32_t flags = __atomic_exchange_n(&hart_irq_flags[cpuid()], 0U, __ATOMIC_ACQ_REL);
    if (flags == 0U) {
        /* Direct IRQ_S_TIMER or software-triggered SSIP fallback */
        flags = HART_IRQ_TIMER;
    }

    if ((flags & HART_IRQ_IPI) != 0U) {
        ipi_handle_interrupt();
    }

    if ((flags & HART_IRQ_TIMER) != 0U) {
        if (cpuid() == 0) {
            spin_lock(&tick_lock);
            uint64_t next_ticks = global_ticks + 1UL;
            __atomic_store_n(&global_ticks, next_ticks, __ATOMIC_RELEASE);
            sched_wakeup((void *)&global_ticks);
            spin_unlock(&tick_lock);
        }

        sched_tick();

        if ((from_user && mycpu()->noff == 0) ||
            (!from_user && mycpu()->noff == 0 && mytask() == NULL)) {
            rcu_note_quiescent_state();
        }
    }

    bool should_preempt = false;
    if ((flags & HART_IRQ_TIMER) != 0U && sched_should_preempt()) {
        should_preempt = true;
    }
    if ((flags & HART_IRQ_IPI) != 0U && mytask() != NULL) {
        should_preempt = true;
    }
    return should_preempt;
}

static void handle_external_irq(void)
{
    int irq = plic_claim();
    if (irq == UART0_IRQ) {
        uart_intr();
    } else if (irq == VIRTIO0_IRQ) {
        virtio_blk_intr();
    } else if (irq != 0) {
        kprintf("[trap] hart %d unexpected PLIC IRQ %d\n", cpuid(), irq);
    }

    if (irq != 0) {
        plic_complete(irq);
    }
}

void kernel_trap(struct trap_regs *regs)
{
    uint64_t scause  = regs->scause;
    uint64_t sepc    = regs->sepc;
    uint64_t sstatus = regs->sstatus;
    bool should_preempt = false;

    if ((sstatus & SSTATUS_SPP) == 0) {
        kpanic("kernel_trap: trap did not originate from Supervisor mode");
    }

    if (intr_get()) {
        kpanic("kernel_trap: interrupts unexpectedly enabled on trap entry");
    }

    if ((scause & SCAUSE_INTERRUPT_MASK) != 0) {
        uint64_t irq = scause & SCAUSE_CODE_MASK;
        switch (irq) {
        case IRQ_S_SOFT:
        case IRQ_S_TIMER:
            should_preempt = handle_supervisor_soft_or_timer(false);
            break;
        case IRQ_S_EXT:
            handle_external_irq();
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

    struct task *t = mytask();
    if (should_preempt && t != NULL && t->state == TASK_RUNNING && mycpu()->noff == 0) {
        sched_yield();
    }

    regs->sepc    = sepc;
    regs->sstatus = sstatus;
}

void usertrap(void)
{
    if ((r_sstatus() & SSTATUS_SPP) != 0) {
        kpanic("usertrap: trap did not originate from U-mode");
    }

    /* Redirect S-mode traps to kernelvec while executing inside the kernel */
    w_stvec((uint64_t)kernelvec);

    struct task *t = mytask();
    if (t == NULL || !t->is_user || t->trapframe == NULL) {
        kpanic("usertrap: missing active user task");
    }

    t->trapframe->epc = r_sepc();

    uint64_t scause = r_scause();
    bool want_yield = false;

    if (scause == EXC_ECALL_U) {
        if (t->killed) {
            proc_exit(-1);
        }
        /* Advance past 4-byte ecall instruction before enabling interrupts */
        t->trapframe->epc += 4UL;
        intr_on();
        syscall_dispatch();
    } else if (scause == EXC_STORE_PAGE_FAULT) {
        uint64_t fault_va = r_stval();
        if (uvm_handle_cow_fault(t->pagetable, fault_va) != 0) {
            kprintf("[usertrap] invalid store page fault pid=%d va=0x%lx epc=0x%lx\n",
                    t->tid, fault_va, t->trapframe->epc);
            t->killed = true;
        }
    } else if ((scause & SCAUSE_INTERRUPT_MASK) != 0) {
        uint64_t irq = scause & SCAUSE_CODE_MASK;
        if (irq == IRQ_S_SOFT || irq == IRQ_S_TIMER) {
            if (handle_supervisor_soft_or_timer(true)) {
                want_yield = true;
            }
        } else if (irq == IRQ_S_EXT) {
            handle_external_irq();
        } else {
            kprintf("[usertrap] unexpected interrupt pid=%d irq=%lu epc=0x%lx\n",
                    t->tid, irq, t->trapframe->epc);
            t->killed = true;
        }
    } else {
        kprintf("[usertrap] unexpected exception pid=%d (%s) scause=%lu sepc=0x%lx stval=0x%lx\n",
                t->tid, t->name, scause, t->trapframe->epc, r_stval());
        t->killed = true;
    }

    if (t->killed) {
        proc_exit(-1);
    }

    if (want_yield) {
        sched_yield();
    }

    usertrapret();
}

void usertrapret(void)
{
    struct task *t = mytask();
    if (t == NULL || !t->is_user || t->trapframe == NULL) {
        kpanic("usertrapret: missing active user task");
    }

    /* Disable supervisor interrupts while stvec targets uservec */
    intr_off();

    uint64_t trampoline_uservec =
        TRAMPOLINE + ((uint64_t)uservec - (uint64_t)trampoline);
    w_stvec(trampoline_uservec);

    /* Populate trapframe kernel context for next U->S transition in uservec */
    t->trapframe->kernel_satp   = r_satp();
    t->trapframe->kernel_sp     = t->kstack_base + TASK_KSTACK_SIZE;
    t->trapframe->kernel_trap   = (uint64_t)usertrap;
    t->trapframe->kernel_hartid = r_tp();

    /* Configure sstatus: SPP = 0 (U-mode), SPIE = 1 (IRQs enabled after sret) */
    uint64_t sstatus = r_sstatus();
    sstatus &= ~SSTATUS_SPP;
    sstatus |= SSTATUS_SPIE;
    w_sstatus(sstatus);

    w_sepc(t->trapframe->epc);

    uint64_t satp = MAKE_SATP(t->pagetable);
    uint64_t trampoline_userret =
        TRAMPOLINE + ((uint64_t)userret - (uint64_t)trampoline);
    void (*fn)(uint64_t, uint64_t) = (void (*)(uint64_t, uint64_t))trampoline_userret;
    fn(TRAPFRAME, satp);
    __builtin_unreachable();
}
