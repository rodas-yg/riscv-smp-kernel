/*
 * kernel/sync/rcu.c
 *
 * Epoch-Based Read-Copy-Update (RCU) Synchronization Subsystem.
 *
 * Read-side critical sections (rcu_read_lock / rcu_read_unlock) use per-hart
 * cache-line-aligned nesting counters paired with push_off()/pop_off(),
 * performing zero shared cache-line writes on read entry and exit.
 *
 * Grace periods track quiescent states across all online harts via a global
 * grace-period state machine and invoke deferred call_rcu() callbacks once
 * their target grace-period sequence number completes.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "rcu.h"
#include "sched.h"
#include "ipi.h"

/*
 * Per-hart cache-line-aligned RCU reader & callback queue state.
 */
struct rcu_cpu_state {
    int              read_depth;
    uint64_t         qs_seen_gp;
    struct spinlock  cb_lock;
    struct rcu_head *cb_head;
    struct rcu_head **cb_tail;
} __attribute__((aligned(64)));

/*
 * Global grace-period progression state.
 *
 * Invariants under lock:
 * - completed_gp: highest grace period where ALL target online harts passed a
 *   quiescent state strictly after that grace period began.
 * - When gp_active == true, grace period (completed_gp + 1) is currently
 *   collecting quiescent states in gp_qs_mask toward gp_target_mask, and
 *   pending_mask == (gp_target_mask & ~gp_qs_mask).
 */
struct rcu_gp_ctrl {
    struct spinlock   lock;
    volatile uint64_t completed_gp;
    uint64_t          requested_gp;
    bool              gp_active;
    uint32_t          gp_target_mask;
    uint32_t          gp_qs_mask;
    volatile uint32_t pending_mask;
};

static struct rcu_cpu_state rcu_cpus[NCPU];
static struct rcu_gp_ctrl   rcu_ctrl;

static uint32_t rcu_effective_online_mask(int self_hart)
{
    uint32_t mask = sched_online_hart_mask();
    if (mask == 0U) {
        mask = (1U << (uint32_t)self_hart);
    }
    return mask;
}

/* Must be called with rcu_ctrl.lock held */
static void rcu_start_gp_locked(int self_hart)
{
    if (!rcu_ctrl.gp_active && rcu_ctrl.requested_gp > rcu_ctrl.completed_gp) {
        uint32_t mask = rcu_effective_online_mask(self_hart);
        rcu_ctrl.gp_active      = true;
        rcu_ctrl.gp_target_mask = mask;
        rcu_ctrl.gp_qs_mask     = 0U;
        __atomic_store_n(&rcu_ctrl.pending_mask, mask, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

/*
 * Records a quiescent state for `hart` (which MUST have read_depth == 0).
 * Advances completed_gp if all required online harts have reported quiescent,
 * and starts the next requested grace period if queued.
 * Must be called with rcu_ctrl.lock held.
 */
static void rcu_record_qs_locked(int hart)
{
    uint32_t bit = 1U << (uint32_t)hart;

    while (rcu_ctrl.gp_active) {
        /* Refresh target mask to include any newly online harts */
        uint32_t cur_online = rcu_effective_online_mask(hart);
        rcu_ctrl.gp_target_mask |= cur_online;

        if ((rcu_ctrl.gp_qs_mask & bit) != 0U &&
            (rcu_ctrl.gp_qs_mask & rcu_ctrl.gp_target_mask) != rcu_ctrl.gp_target_mask) {
            break;
        }

        rcu_ctrl.gp_qs_mask |= bit;
        rcu_cpus[hart].qs_seen_gp = rcu_ctrl.completed_gp + 1ULL;

        uint32_t remaining = rcu_ctrl.gp_target_mask & ~rcu_ctrl.gp_qs_mask;
        __atomic_store_n(&rcu_ctrl.pending_mask, remaining, __ATOMIC_RELEASE);

        if (remaining != 0U) {
            break;
        }

        /* All online harts passed a quiescent state for (completed_gp + 1) */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint64_t next_done = rcu_ctrl.completed_gp + 1ULL;
        __atomic_store_n(&rcu_ctrl.completed_gp, next_done, __ATOMIC_RELEASE);
        rcu_ctrl.gp_active      = false;
        rcu_ctrl.gp_target_mask = 0U;
        rcu_ctrl.gp_qs_mask     = 0U;

        if (rcu_ctrl.requested_gp > next_done) {
            rcu_start_gp_locked(hart);
            /*
             * Since `hart` is right here with read_depth == 0 strictly after
             * the newly started GP began, loop once to record `hart`'s QS for
             * the new GP as well.
             */
            continue;
        }
        break;
    }
}

/*
 * Requests a full grace period guaranteed to start at or after this call
 * (or reuse an active GP where zero harts have reported a QS yet).
 */
static uint64_t rcu_request_gp(bool mark_caller_qs, bool *kick_peers_out)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    spin_lock(&rcu_ctrl.lock);
    int self = cpuid();

    uint64_t target;
    if (!rcu_ctrl.gp_active || rcu_ctrl.gp_qs_mask == 0U) {
        target = rcu_ctrl.completed_gp + 1ULL;
    } else {
        target = rcu_ctrl.completed_gp + 2ULL;
    }

    if (target > rcu_ctrl.requested_gp) {
        rcu_ctrl.requested_gp = target;
    }

    rcu_start_gp_locked(self);

    if (mark_caller_qs && rcu_cpus[self].read_depth == 0) {
        rcu_record_qs_locked(self);
    }

    bool need_kick = (__atomic_load_n(&rcu_ctrl.pending_mask, __ATOMIC_RELAXED) != 0U);
    spin_unlock(&rcu_ctrl.lock);

    if (kick_peers_out != NULL) {
        *kick_peers_out = need_kick;
    }
    return target;
}

void rcu_init(void)
{
    spin_init(&rcu_ctrl.lock, "rcu_gp");
    rcu_ctrl.completed_gp   = 0ULL;
    rcu_ctrl.requested_gp   = 0ULL;
    rcu_ctrl.gp_active      = false;
    rcu_ctrl.gp_target_mask = 0U;
    rcu_ctrl.gp_qs_mask     = 0U;
    rcu_ctrl.pending_mask   = 0U;

    for (int i = 0; i < NCPU; i++) {
        rcu_cpus[i].read_depth = 0;
        rcu_cpus[i].qs_seen_gp = 0ULL;
        spin_init(&rcu_cpus[i].cb_lock, "rcu_cb");
        rcu_cpus[i].cb_head = NULL;
        rcu_cpus[i].cb_tail = &rcu_cpus[i].cb_head;
    }
}

void rcu_read_lock(void)
{
    push_off();
    struct rcu_cpu_state *rcp = &rcu_cpus[cpuid()];
    rcp->read_depth += 1;
    __asm__ volatile("" : : : "memory");
}

void rcu_read_unlock(void)
{
    __asm__ volatile("" : : : "memory");
    int hart = cpuid();
    struct rcu_cpu_state *rcp = &rcu_cpus[hart];
    if (rcp->read_depth <= 0) {
        kpanic("rcu_read_unlock: nesting underflow");
    }

    int new_depth = rcp->read_depth - 1;
    rcp->read_depth = new_depth;
    pop_off();

    /*
     * Read-only fast check: zero shared cache-line writes unless a grace period
     * is actively waiting for this hart to exit its outermost RCU read section.
     */
    if (new_depth == 0 &&
        __atomic_load_n(&rcu_ctrl.pending_mask, __ATOMIC_RELAXED) != 0U) {
        push_off();
        int cur = cpuid();
        uint32_t bit = 1U << (uint32_t)cur;
        if (rcu_cpus[cur].read_depth == 0 &&
            (__atomic_load_n(&rcu_ctrl.pending_mask, __ATOMIC_RELAXED) & bit) != 0U) {
            spin_lock(&rcu_ctrl.lock);
            if (rcu_cpus[cur].read_depth == 0) {
                rcu_record_qs_locked(cur);
            }
            spin_unlock(&rcu_ctrl.lock);
        }
        pop_off();
    }
}

bool rcu_is_watching(void)
{
    push_off();
    bool active = (rcu_cpus[cpuid()].read_depth > 0);
    pop_off();
    return active;
}

void rcu_note_quiescent_state(void)
{
    push_off();
    int hart = cpuid();
    if (rcu_cpus[hart].read_depth > 0) {
        pop_off();
        return;
    }

    uint32_t bit = 1U << (uint32_t)hart;
    if ((__atomic_load_n(&rcu_ctrl.pending_mask, __ATOMIC_ACQUIRE) & bit) != 0U) {
        spin_lock(&rcu_ctrl.lock);
        if (rcu_cpus[hart].read_depth == 0) {
            rcu_record_qs_locked(hart);
        }
        spin_unlock(&rcu_ctrl.lock);
    }

    /*
     * Only invoke deferred callbacks automatically when called from normal
     * interruptible context with no locks held (not from hard IRQ handlers).
     */
    bool can_run_cbs = (mycpu()->noff == 1) && mycpu()->intena;
    pop_off();

    if (can_run_cbs) {
        rcu_process_callbacks();
    }
}

void synchronize_rcu(void)
{
    push_off();
    int start_hart = cpuid();
    if (rcu_cpus[start_hart].read_depth != 0) {
        kpanic("synchronize_rcu: illegal call inside RCU read-side critical section");
    }
    if (mycpu()->noff > 1) {
        kpanic("synchronize_rcu: illegal call while holding spinlock");
    }
    pop_off();

    bool need_kick = false;
    uint64_t target = rcu_request_gp(true, &need_kick);
    if (need_kick) {
        ipi_broadcast_reschedule();
    }

    uint64_t spins = 0;
    while (__atomic_load_n(&rcu_ctrl.completed_gp, __ATOMIC_ACQUIRE) < target) {
        /* Report our own quiescent state (handles multi-step GP progression) */
        push_off();
        int hart = cpuid();
        if (rcu_cpus[hart].read_depth == 0 &&
            (__atomic_load_n(&rcu_ctrl.pending_mask, __ATOMIC_ACQUIRE) & (1U << (uint32_t)hart)) != 0U) {
            spin_lock(&rcu_ctrl.lock);
            if (rcu_cpus[hart].read_depth == 0) {
                rcu_record_qs_locked(hart);
            }
            spin_unlock(&rcu_ctrl.lock);
        }
        /* Service incoming TLB shootdown / reschedule IPIs to prevent cross-deadlock */
        ipi_handle_interrupt();
        pop_off();

        if (__atomic_load_n(&rcu_ctrl.completed_gp, __ATOMIC_ACQUIRE) >= target) {
            break;
        }

        if ((++spins & 0xFFFULL) == 0ULL) {
            ipi_broadcast_reschedule();
        }

        if (mytask() != NULL && intr_get()) {
            sched_yield();
        } else {
            cpu_relax();
        }
    }

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    rcu_process_callbacks();
}

void call_rcu(struct rcu_head *head, rcu_callback_fn func, void *arg)
{
    if (head == NULL || func == NULL) {
        kpanic("call_rcu: null rcu_head or callback");
    }

    head->next = NULL;
    head->func = func;
    head->arg  = arg;

    bool need_kick = false;
    uint64_t target = rcu_request_gp(true, &need_kick);
    head->target_gp = target;

    push_off();
    struct rcu_cpu_state *rcp = &rcu_cpus[cpuid()];
    spin_lock(&rcp->cb_lock);
    *rcp->cb_tail = head;
    rcp->cb_tail  = &head->next;
    spin_unlock(&rcp->cb_lock);
    pop_off();

    if (need_kick) {
        ipi_broadcast_reschedule();
    }
}

static struct rcu_head *rcu_detach_ready_callbacks(struct rcu_cpu_state *rcp, uint64_t done_gp)
{
    if (__atomic_load_n(&rcp->cb_head, __ATOMIC_ACQUIRE) == NULL) {
        return NULL;
    }

    struct rcu_head *ready_head = NULL;
    struct rcu_head **ready_tail = &ready_head;

    spin_lock(&rcp->cb_lock);
    struct rcu_head **cur = &rcp->cb_head;
    while (*cur != NULL) {
        struct rcu_head *node = *cur;
        if (node->target_gp <= done_gp) {
            *cur = node->next;
            node->next = NULL;
            *ready_tail = node;
            ready_tail  = &node->next;
        } else {
            cur = &node->next;
        }
    }
    rcp->cb_tail = cur;
    spin_unlock(&rcp->cb_lock);

    return ready_head;
}

void rcu_process_callbacks(void)
{
    push_off();
    int self = cpuid();
    if (rcu_cpus[self].read_depth > 0) {
        pop_off();
        return;
    }
    pop_off();

    uint64_t done_gp = __atomic_load_n(&rcu_ctrl.completed_gp, __ATOMIC_ACQUIRE);
    if (done_gp == 0ULL) {
        return;
    }

    /*
     * Drain local hart queue first, then reclaim any matured callbacks left on
     * idle peer harts so synchronize_rcu() + rcu_process_callbacks() deterministically
     * retires all completed-epoch callbacks across the system.
     */
    for (int offset = 0; offset < NCPU; offset++) {
        int h = (self + offset) % NCPU;
        struct rcu_head *ready = rcu_detach_ready_callbacks(&rcu_cpus[h], done_gp);
        while (ready != NULL) {
            struct rcu_head *next = ready->next;
            rcu_callback_fn fn    = ready->func;
            void *arg             = ready->arg;
            ready->next           = NULL;
            fn(arg);
            ready = next;
        }
    }
}

uint64_t rcu_get_gp_seq(void)
{
    return __atomic_load_n(&rcu_ctrl.completed_gp, __ATOMIC_ACQUIRE);
}

void rcu_get_snapshot(struct rcu_snapshot *out)
{
    if (out == NULL) {
        return;
    }

    spin_lock(&rcu_ctrl.lock);
    out->completed_gp   = rcu_ctrl.completed_gp;
    out->requested_gp   = rcu_ctrl.requested_gp;
    out->gp_active      = rcu_ctrl.gp_active;
    out->gp_target_mask = rcu_ctrl.gp_target_mask;
    out->gp_qs_mask     = rcu_ctrl.gp_qs_mask;
    out->pending_mask   = __atomic_load_n(&rcu_ctrl.pending_mask, __ATOMIC_RELAXED);
    spin_unlock(&rcu_ctrl.lock);

    for (int h = 0; h < NCPU; h++) {
        out->read_depth[h] = __atomic_load_n(&rcu_cpus[h].read_depth, __ATOMIC_RELAXED);
        out->qs_seen_gp[h] = __atomic_load_n(&rcu_cpus[h].qs_seen_gp, __ATOMIC_RELAXED);
    }
}
