/*
 * kernel/sched/sched.c
 *
 * Per-hart CPU descriptors, SMP online tracking, and preemptive scheduler
 * entry skeleton (Milestone 1 foundation for Milestone 3 work-stealing SMP).
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "sched.h"

static struct cpu cpus[NCPU];
static struct task task_table[MAX_TASKS];
static volatile uint32_t online_hart_count = 0;

int cpuid(void)
{
    return (int)r_tp();
}

struct cpu *mycpu(void)
{
    int id = cpuid();
    return &cpus[id];
}

void sched_init(void)
{
    for (int i = 0; i < NCPU; i++) {
        cpus[i].hartid      = i;
        cpus[i].noff        = 0;
        cpus[i].intena      = false;
        cpus[i].online      = false;
        cpus[i].local_ticks = 0;
        cpus[i].current     = NULL;
    }

    for (int i = 0; i < MAX_TASKS; i++) {
        spin_init(&task_table[i].lock, "task");
        task_table[i].state      = TASK_UNUSED;
        task_table[i].tid        = i + 1;
        task_table[i].bound_hart = -1;
        task_table[i].kstack     = 0;
    }
}

void sched_hart_online(void)
{
    struct cpu *c = mycpu();
    __atomic_store_n(&c->online, true, __ATOMIC_RELEASE);
    __atomic_fetch_add(&online_hart_count, 1U, __ATOMIC_ACQUIRE);
}

uint32_t sched_online_harts(void)
{
    return __atomic_load_n(&online_hart_count, __ATOMIC_ACQUIRE);
}

void sched_tick(void)
{
    struct cpu *c = mycpu();
    c->local_ticks++;
}

void scheduler(void)
{
    struct cpu *c = mycpu();
    c->current = NULL;

    for (;;) {
        /* Enable interrupts while idling so timer & IPI traps wake this hart */
        intr_on();
        wfi();
    }
}
