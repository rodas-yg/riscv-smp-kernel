#ifndef RISCV_SMP_MCS_LOCK_H
#define RISCV_SMP_MCS_LOCK_H

#include "types.h"

/*
 * Mellor-Crummey and Scott (MCS) Queue Spinlock.
 *
 * Unlike a global test-and-set or ticket lock where all waiting cores spin on
 * the same cache line (causing O(N) coherence invalidations per unlock), each
 * waiting hart spins strictly on its own stack/CPU-local mcs_node.
 */
struct mcs_node {
    struct mcs_node *volatile next;
    volatile uint32_t         locked;
} __attribute__((aligned(64)));

struct mcs_lock {
    struct mcs_node *volatile tail;
    const char               *name;
};

void mcs_init(struct mcs_lock *lk, const char *name);
void mcs_lock(struct mcs_lock *lk, struct mcs_node *local_node);
void mcs_unlock(struct mcs_lock *lk, struct mcs_node *local_node);

#endif /* RISCV_SMP_MCS_LOCK_H */
