#ifndef RISCV_SMP_RCU_H
#define RISCV_SMP_RCU_H

#include "types.h"

/*
 * Epoch-Based Read-Copy-Update (RCU) Subsystem.
 *
 * Allows lockless, wait-free concurrent read-side critical sections with zero
 * shared cache-line writes on read entry/exit (per-hart nesting counters),
 * deferring reclamation or writer synchronization until all online harts pass
 * through a quiescent state (context switch, idle loop, or timer tick outside
 * an RCU read section).
 */

typedef void (*rcu_callback_fn)(void *arg);

struct rcu_head {
    struct rcu_head *next;
    rcu_callback_fn  func;
    void            *arg;
    uint64_t         target_gp;
};

void rcu_init(void);

/* Read-side critical section primitives (nestable, zero global atomics) */
void rcu_read_lock(void);
void rcu_read_unlock(void);
bool rcu_is_watching(void);

/* Marks a quiescent state on the calling hart (called by scheduler/timer) */
void rcu_note_quiescent_state(void);

/* Blocks/spins until all pre-existing RCU readers on all online harts finish */
void synchronize_rcu(void);

/* Registers an asynchronous callback invoked once a grace period elapses */
void call_rcu(struct rcu_head *head, rcu_callback_fn func, void *arg);

/* Polls and runs any callbacks whose target grace period has completed */
void rcu_process_callbacks(void);

uint64_t rcu_get_gp_seq(void);

/* Safe pointer publication & consumption helpers */
#define rcu_assign_pointer(p, v) \
    __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)

#define rcu_dereference(p) \
    __atomic_load_n(&(p), __ATOMIC_ACQUIRE)

#endif /* RISCV_SMP_RCU_H */
