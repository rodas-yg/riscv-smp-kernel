/*
 * kernel/sync/mcs_lock.c
 *
 * Mellor-Crummey and Scott (MCS) Cache-Local Queue Spinlock.
 *
 * Eliminates coherence-bus traffic bursts under multi-hart contention by
 * chaining waiters into a FIFO linked queue of 64-byte cache-aligned local
 * nodes, so each waiting hart spins strictly on its own private cache line.
 * Paired with push_off()/pop_off() per-hart interrupt-disable nesting.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "mcs_lock.h"

void mcs_init(struct mcs_lock *lk, const char *name)
{
    if (lk == NULL) {
        kpanic("mcs_init: null lock");
    }
    __atomic_store_n(&lk->tail, (struct mcs_node *)NULL, __ATOMIC_RELAXED);
    lk->name = name;
}

void mcs_lock(struct mcs_lock *lk, struct mcs_node *local_node)
{
    if (lk == NULL || local_node == NULL) {
        kpanic("mcs_lock: null lock or node");
    }

    push_off();

    __atomic_store_n(&local_node->next, (struct mcs_node *)NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&local_node->locked, 1U, __ATOMIC_RELAXED);

    /*
     * Atomically append local_node at the tail of the queue.
     * ACQ_REL ensures local_node initialization is visible before publication
     * and synchronizes with a prior uncontended RELEASE unlock on lk->tail.
     */
    struct mcs_node *prev = __atomic_exchange_n(&lk->tail, local_node, __ATOMIC_ACQ_REL);
    if (prev != NULL) {
        __atomic_store_n(&prev->next, local_node, __ATOMIC_RELEASE);
        while (__atomic_load_n(&local_node->locked, __ATOMIC_ACQUIRE) != 0U) {
            cpu_relax();
        }
    }
}

void mcs_unlock(struct mcs_lock *lk, struct mcs_node *local_node)
{
    if (lk == NULL || local_node == NULL) {
        kpanic("mcs_unlock: null lock or node");
    }

    struct mcs_node *next = __atomic_load_n(&local_node->next, __ATOMIC_ACQUIRE);
    if (next == NULL) {
        struct mcs_node *expected_self = local_node;
        if (__atomic_compare_exchange_n(&lk->tail,
                                        &expected_self,
                                        (struct mcs_node *)NULL,
                                        false,
                                        __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
            pop_off();
            return;
        }

        /*
         * Another hart already swapped lk->tail behind us; wait for it to
         * finish publishing its pointer into local_node->next.
         */
        do {
            cpu_relax();
            next = __atomic_load_n(&local_node->next, __ATOMIC_ACQUIRE);
        } while (next == NULL);
    }

    __atomic_store_n(&next->locked, 0U, __ATOMIC_RELEASE);
    pop_off();
}
