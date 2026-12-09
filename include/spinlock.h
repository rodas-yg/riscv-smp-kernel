#ifndef RISCV_SMP_SPINLOCK_H
#define RISCV_SMP_SPINLOCK_H

#include "types.h"

/*
 * Fair FIFO Ticket Spinlock for SMP synchronization.
 *
 * Uses atomic ticket issuance (amoadd.w) and acquire/release memory ordering
 * to prevent hart starvation under high multi-core contention, paired with
 * per-hart interrupt-disable nesting (push_off / pop_off).
 */
struct spinlock {
    volatile uint32_t next_ticket;
    volatile uint32_t now_serving;
    const char       *name;
    int               owner_hart;
};

void spin_init(struct spinlock *lk, const char *name);
void spin_lock(struct spinlock *lk);
void spin_unlock(struct spinlock *lk);
bool spin_holding(struct spinlock *lk);

/* Per-hart interrupt disable/restore with nesting depth tracking */
void push_off(void);
void pop_off(void);

#endif /* RISCV_SMP_SPINLOCK_H */
