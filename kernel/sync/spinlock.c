/*
 * kernel/sync/spinlock.c
 *
 * Fair FIFO Ticket Spinlock with per-hart interrupt nesting (push_off/pop_off).
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "sched.h"

void spin_init(struct spinlock *lk, const char *name)
{
    lk->next_ticket = 0;
    lk->now_serving = 0;
    lk->name        = name;
    lk->owner_hart  = -1;
}

void push_off(void)
{
    bool old = intr_get();
    intr_off();

    struct cpu *c = mycpu();
    if (c->noff == 0) {
        c->intena = old;
    }
    c->noff += 1;
}

void pop_off(void)
{
    struct cpu *c = mycpu();
    if (intr_get()) {
        kpanic("pop_off: interrupts enabled while lock held");
    }
    if (c->noff < 1) {
        kpanic("pop_off: nesting underflow");
    }

    c->noff -= 1;
    if (c->noff == 0 && c->intena) {
        intr_on();
    }
}

bool spin_holding(struct spinlock *lk)
{
    return (lk->next_ticket != lk->now_serving) && (lk->owner_hart == cpuid());
}

void spin_lock(struct spinlock *lk)
{
    push_off();

    if (spin_holding(lk)) {
        kpanic("spin_lock: recursive acquisition deadlock");
    }

    uint32_t ticket = __atomic_fetch_add(&lk->next_ticket, 1U, __ATOMIC_RELAXED);
    while (__atomic_load_n(&lk->now_serving, __ATOMIC_ACQUIRE) != ticket) {
        cpu_relax();
    }

    lk->owner_hart = cpuid();
}

void spin_unlock(struct spinlock *lk)
{
    if (!spin_holding(lk)) {
        kpanic("spin_unlock: lock not held by calling hart");
    }

    lk->owner_hart = -1;
    __atomic_fetch_add(&lk->now_serving, 1U, __ATOMIC_RELEASE);

    pop_off();
}
