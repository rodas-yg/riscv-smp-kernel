/*
 * kernel/sched/sched.c
 *
 * Preemptive Work-Stealing SMP Scheduler for 64-bit RISC-V.
 *
 * Features:
 * - Cache-line-aligned per-hart double-ended circular runqueues (rqs[NCPU]).
 * - Local FIFO dispatch paired with remote tail work-stealing across idle harts.
 * - SMP-safe deferred re-enqueue invariant across swtch(): a yielding task is
 *   placed back onto a runqueue ONLY after swtch() completes onto the scheduler
 *   stack while holding t->lock, preventing concurrent stack theft.
 * - Unified scheduling for kernel threads (kthread_*) and user tasks (proc_*).
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "sched.h"
#include "pmm.h"
#include "vm.h"
#include "trap.h"
#include "ipi.h"
#include "rcu.h"

struct runqueue {
    struct spinlock lock;
    struct task    *buf[RQ_CAPACITY];
    uint32_t        head;
    uint32_t        tail;
    uint32_t        count;
} __attribute__((aligned(64)));

static struct cpu      cpus[NCPU];
static struct runqueue rqs[NCPU];
static struct task     task_table[MAX_TASKS];

static struct spinlock wait_lock;
static struct spinlock tid_lock;
static int             next_tid = 1;

static volatile uint32_t online_hart_count = 0;
static volatile uint32_t online_hart_mask  = 0;
static volatile uint32_t rr_enqueue_cursor = 0;

/* =========================================================================
 * Internal Runqueue Deque Primitives (caller must hold rq->lock)
 * ========================================================================= */

static bool rq_push_back(struct runqueue *rq, struct task *t)
{
    if (rq->count >= RQ_CAPACITY) {
        return false;
    }
    rq->buf[rq->tail] = t;
    rq->tail = (rq->tail + 1U) % RQ_CAPACITY;
    __atomic_store_n(&rq->count, rq->count + 1U, __ATOMIC_RELEASE);
    return true;
}

static struct task *rq_pop_front(struct runqueue *rq)
{
    if (rq->count == 0U) {
        return NULL;
    }
    struct task *t = rq->buf[rq->head];
    rq->buf[rq->head] = NULL;
    rq->head = (rq->head + 1U) % RQ_CAPACITY;
    __atomic_store_n(&rq->count, rq->count - 1U, __ATOMIC_RELEASE);
    return t;
}

static struct task *rq_pop_back(struct runqueue *rq)
{
    if (rq->count == 0U) {
        return NULL;
    }
    rq->tail = (rq->tail + RQ_CAPACITY - 1U) % RQ_CAPACITY;
    struct task *t = rq->buf[rq->tail];
    rq->buf[rq->tail] = NULL;
    __atomic_store_n(&rq->count, rq->count - 1U, __ATOMIC_RELEASE);
    return t;
}

/*
 * Attempts to steal a runnable task from the tail of a busy online peer hart's
 * runqueue. Uses a lock-free count peek first to avoid lock contention on empty
 * peer queues.
 */
static struct task *rq_steal_from_peers(int thief_hart)
{
    for (int offset = 1; offset < NCPU; offset++) {
        int victim = (thief_hart + offset) % NCPU;
        if (!__atomic_load_n(&cpus[victim].online, __ATOMIC_ACQUIRE)) {
            continue;
        }
        if (__atomic_load_n(&rqs[victim].count, __ATOMIC_ACQUIRE) == 0U) {
            continue;
        }

        spin_lock(&rqs[victim].lock);
        struct task *stolen = rq_pop_back(&rqs[victim]);
        spin_unlock(&rqs[victim].lock);

        if (stolen != NULL) {
            __atomic_fetch_add(&cpus[thief_hart].steals_done, 1ULL, __ATOMIC_RELAXED);
            return stolen;
        }
    }
    return NULL;
}

static int alloc_tid(void)
{
    spin_lock(&tid_lock);
    int id = next_tid++;
    if (next_tid <= 0) {
        next_tid = 1;
    }
    spin_unlock(&tid_lock);
    return id;
}

static void copy_task_name(char *dst, const char *src, size_t cap)
{
    if (cap == 0) {
        return;
    }
    size_t i = 0;
    if (src != NULL) {
        while (i + 1 < cap && src[i] != '\0') {
            dst[i] = src[i];
            i++;
        }
    }
    while (i < cap) {
        dst[i++] = '\0';
    }
}

/* =========================================================================
 * Initial Task Entry Trampolines (invoked via swtch -> ret on first run)
 * ========================================================================= */

static void kthread_entry_trampoline(void)
{
    struct task *t = mycpu()->current;
    spin_unlock(&t->lock);
    intr_on();

    if (t->kthread_fn != NULL) {
        t->kthread_fn(t->kthread_arg);
    }
    kthread_exit(0);
}

static void user_entry_trampoline(void)
{
    struct task *t = mycpu()->current;
    spin_unlock(&t->lock);
    usertrapret();
}

/* =========================================================================
 * CPU Identification & Initialization
 * ========================================================================= */

int cpuid(void)
{
    return (int)r_tp();
}

struct cpu *mycpu(void)
{
    return &cpus[cpuid()];
}

struct task *mytask(void)
{
    push_off();
    struct task *t = mycpu()->current;
    pop_off();
    return t;
}

void sched_init(void)
{
    spin_init(&wait_lock, "wait_lock");
    spin_init(&tid_lock, "tid_lock");
    next_tid          = 1;
    online_hart_count = 0;
    online_hart_mask  = 0;
    rr_enqueue_cursor = 0;

    for (int i = 0; i < NCPU; i++) {
        cpus[i].hartid       = i;
        cpus[i].noff         = 0;
        cpus[i].intena       = false;
        cpus[i].online       = false;
        cpus[i].local_ticks  = 0;
        cpus[i].ctx_switches = 0;
        cpus[i].steals_done  = 0;
        cpus[i].current      = NULL;
        memset(&cpus[i].sched_ctx, 0, sizeof(cpus[i].sched_ctx));

        spin_init(&rqs[i].lock, "runqueue");
        for (uint32_t j = 0; j < RQ_CAPACITY; j++) {
            rqs[i].buf[j] = NULL;
        }
        rqs[i].head  = 0;
        rqs[i].tail  = 0;
        rqs[i].count = 0;
    }

    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &task_table[i];
        spin_init(&t->lock, "task");
        t->state        = TASK_UNUSED;
        t->tid          = 0;
        t->is_user      = false;
        t->in_rq        = false;
        t->killed       = false;
        t->exit_status  = 0;
        t->last_hart    = -1;
        t->slice_ticks  = 0;
        t->run_count    = 0;
        t->stolen_count = 0;
        t->sleep_chan   = NULL;
        t->parent       = NULL;
        t->kstack_base  = 0;
        memset(&t->ctx, 0, sizeof(t->ctx));
        t->kthread_fn   = NULL;
        t->kthread_arg  = NULL;
        t->pagetable    = NULL;
        t->trapframe    = NULL;
        t->sz           = 0;
        memset(t->name, 0, sizeof(t->name));
    }
}

void sched_hart_online(void)
{
    int hart = cpuid();
    struct cpu *c = &cpus[hart];
    uint32_t bit = 1U << (uint32_t)hart;

    __atomic_store_n(&c->online, true, __ATOMIC_RELEASE);
    uint32_t prev = __atomic_fetch_or(&online_hart_mask, bit, __ATOMIC_ACQ_REL);
    if ((prev & bit) == 0U) {
        __atomic_fetch_add(&online_hart_count, 1U, __ATOMIC_ACQ_REL);
    }
}

uint32_t sched_online_harts(void)
{
    return __atomic_load_n(&online_hart_count, __ATOMIC_ACQUIRE);
}

uint32_t sched_online_hart_mask(void)
{
    return __atomic_load_n(&online_hart_mask, __ATOMIC_ACQUIRE);
}

/* =========================================================================
 * Task Allocation, Reclamation & Load-Balanced Enqueue
 * ========================================================================= */

struct task *task_alloc(const char *name, bool is_user)
{
    struct task *found = NULL;

    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &task_table[i];
        spin_lock(&t->lock);
        if (t->state == TASK_UNUSED) {
            t->state = TASK_EMBRYO;
            found = t;
            spin_unlock(&t->lock);
            break;
        }
        spin_unlock(&t->lock);
    }

    if (found == NULL) {
        return NULL;
    }

    void *kstack = pmm_alloc_pages(TASK_KSTACK_ORDER);
    if (kstack == NULL) {
        spin_lock(&found->lock);
        found->state = TASK_UNUSED;
        spin_unlock(&found->lock);
        return NULL;
    }

    int tid = alloc_tid();

    spin_lock(&found->lock);
    found->tid          = tid;
    found->is_user      = is_user;
    found->in_rq        = false;
    found->killed       = false;
    found->exit_status  = 0;
    found->last_hart    = -1;
    found->slice_ticks  = 0;
    found->run_count    = 0;
    found->stolen_count = 0;
    found->sleep_chan   = NULL;
    found->parent       = NULL;
    found->kstack_base  = (uintptr_t)kstack;
    found->kthread_fn   = NULL;
    found->kthread_arg  = NULL;
    found->pagetable    = NULL;
    found->trapframe    = NULL;
    found->sz           = 0;

    memset(&found->ctx, 0, sizeof(found->ctx));
    found->ctx.sp = found->kstack_base + TASK_KSTACK_SIZE;
    found->ctx.ra = is_user ? (uint64_t)user_entry_trampoline
                            : (uint64_t)kthread_entry_trampoline;

    copy_task_name(found->name, name != NULL ? name : "task", sizeof(found->name));
    spin_unlock(&found->lock);

    return found;
}

void task_free(struct task *t)
{
    if (t == NULL) {
        return;
    }

    bool already_held = spin_holding(&t->lock);
    if (!already_held) {
        spin_lock(&t->lock);
    }

    if (t->in_rq) {
        kpanic("task_free: freeing task still present in runqueue");
    }

    uintptr_t             kstack = t->kstack_base;
    struct user_trapframe *tf    = t->trapframe;
    pagetable_t           pt     = t->pagetable;
    uint64_t              sz     = t->sz;

    t->kstack_base  = 0;
    t->trapframe    = NULL;
    t->pagetable    = NULL;
    t->sz           = 0;
    t->tid          = 0;
    t->is_user      = false;
    t->in_rq        = false;
    t->killed       = false;
    t->exit_status  = 0;
    t->last_hart    = -1;
    t->slice_ticks  = 0;
    t->run_count    = 0;
    t->stolen_count = 0;
    t->sleep_chan   = NULL;
    t->parent       = NULL;
    t->kthread_fn   = NULL;
    t->kthread_arg  = NULL;
    memset(&t->ctx, 0, sizeof(t->ctx));
    memset(t->name, 0, sizeof(t->name));

    if (tf != NULL) {
        pmm_free_page((void *)tf);
    }

    if (pt != NULL) {
        pte_t *pte_tramp = vm_walk(pt, TRAMPOLINE, false);
        if (pte_tramp != NULL && (*pte_tramp & PTE_V) != 0UL) {
            uvm_unmap(pt, TRAMPOLINE, 1, false);
        }
        pte_t *pte_tf = vm_walk(pt, TRAPFRAME, false);
        if (pte_tf != NULL && (*pte_tf & PTE_V) != 0UL) {
            uvm_unmap(pt, TRAPFRAME, 1, false);
        }
        uvm_free(pt, sz);
    }

    if (kstack != 0) {
        pmm_free_pages((void *)kstack, TASK_KSTACK_ORDER);
    }

    t->state = TASK_UNUSED;

    if (!already_held) {
        spin_unlock(&t->lock);
    }
}

static int sched_pick_target_hart(const struct task *t, int self_hart)
{
    /* Honor explicit affinity / warm cache if that hart is online and idle */
    if (t->last_hart >= 0 && t->last_hart < NCPU &&
        __atomic_load_n(&cpus[t->last_hart].online, __ATOMIC_ACQUIRE)) {
        uint32_t qlen = __atomic_load_n(&rqs[t->last_hart].count, __ATOMIC_RELAXED);
        if (qlen == 0U && cpus[t->last_hart].current == NULL) {
            return t->last_hart;
        }
    }

    /* Choose least-loaded online hart with round-robin tie-breaking */
    uint32_t start = __atomic_fetch_add(&rr_enqueue_cursor, 1U, __ATOMIC_RELAXED);
    int best_hart = -1;
    uint32_t best_load = 0xFFFFFFFFU;

    for (uint32_t off = 0; off < (uint32_t)NCPU; off++) {
        int h = (int)((start + off) % (uint32_t)NCPU);
        if (!__atomic_load_n(&cpus[h].online, __ATOMIC_ACQUIRE)) {
            continue;
        }
        uint32_t load = __atomic_load_n(&rqs[h].count, __ATOMIC_RELAXED);
        if (__atomic_load_n(&cpus[h].current, __ATOMIC_RELAXED) != NULL) {
            load += 1U;
        }
        /* Also account for boot/test caller running on self_hart outside scheduler */
        if (h == self_hart && cpus[h].current == NULL) {
            load += 1U;
        }
        if (load < best_load) {
            best_load = load;
            best_hart = h;
        }
    }

    if (best_hart < 0) {
        best_hart = (t->last_hart >= 0 && t->last_hart < NCPU) ? t->last_hart : self_hart;
    }
    return best_hart;
}

static void sched_enqueue_to_hart(struct task *t, int forced_hart)
{
    if (t == NULL) {
        return;
    }

    bool already_held = spin_holding(&t->lock);
    if (!already_held) {
        spin_lock(&t->lock);
    }

    int self = cpuid();
    t->state = TASK_RUNNABLE;

    int target = -1;
    uint32_t qcnt_after = 0;
    bool pushed = false;

    if (!t->in_rq) {
        if (forced_hart >= 0 && forced_hart < NCPU &&
            __atomic_load_n(&cpus[forced_hart].online, __ATOMIC_ACQUIRE)) {
            target = forced_hart;
        } else {
            target = sched_pick_target_hart(t, self);
        }

        spin_lock(&rqs[target].lock);
        if (rq_push_back(&rqs[target], t)) {
            t->in_rq   = true;
            pushed     = true;
            qcnt_after = rqs[target].count;
        }
        spin_unlock(&rqs[target].lock);
    }

    if (pushed) {
        if (qcnt_after > 1U) {
            /* Multiple runnable tasks queued: wake idle peers to steal surplus */
            ipi_broadcast_reschedule();
        } else if (target != self) {
            ipi_send(target, IPI_CMD_RESCHEDULE);
        }
    }

    if (!already_held) {
        spin_unlock(&t->lock);
    }
}

void sched_enqueue(struct task *t)
{
    sched_enqueue_to_hart(t, -1);
}

/* =========================================================================
 * Kernel Thread Lifecycle (create, create_on, exit, join)
 * ========================================================================= */

int kthread_create_on(int target_hart, kthread_fn_t fn, void *arg, const char *name)
{
    if (fn == NULL) {
        return -1;
    }

    struct task *t = task_alloc(name != NULL ? name : "kthread", false);
    if (t == NULL) {
        return -1;
    }

    spin_lock(&wait_lock);
    t->parent = mytask();
    spin_unlock(&wait_lock);

    spin_lock(&t->lock);
    t->kthread_fn  = fn;
    t->kthread_arg = arg;
    if (target_hart >= 0 && target_hart < NCPU) {
        t->last_hart = target_hart;
    }
    int tid = t->tid;
    sched_enqueue_to_hart(t, target_hart);
    spin_unlock(&t->lock);

    return tid;
}

int kthread_create(kthread_fn_t fn, void *arg, const char *name)
{
    return kthread_create_on(-1, fn, arg, name);
}

void kthread_exit(int status)
{
    struct task *t = mytask();
    if (t == NULL) {
        kpanic("kthread_exit: called with no running task");
    }

    if (!spin_holding(&wait_lock)) {
        spin_lock(&wait_lock);
    }

    if (t->parent != NULL) {
        sched_wakeup(t->parent);
    }
    sched_wakeup(&wait_lock);

    if (!spin_holding(&t->lock)) {
        spin_lock(&t->lock);
    }

    t->exit_status = status;
    t->state       = TASK_ZOMBIE;

    spin_unlock(&wait_lock);

    swtch(&t->ctx, &mycpu()->sched_ctx);
    kpanic("kthread_exit: zombie resumed");
}

int kthread_join(int tid, int *status_out)
{
    if (tid <= 0) {
        return -1;
    }

    spin_lock(&wait_lock);
    for (;;) {
        struct task *target = NULL;
        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *t = &task_table[i];
            spin_lock(&t->lock);
            if (t->state != TASK_UNUSED && !t->is_user && t->tid == tid) {
                target = t;
                if (t->state == TASK_ZOMBIE) {
                    int st = t->exit_status;
                    task_free(t);
                    spin_unlock(&t->lock);
                    spin_unlock(&wait_lock);
                    if (status_out != NULL) {
                        *status_out = st;
                    }
                    return 0;
                }
                spin_unlock(&t->lock);
                break;
            }
            spin_unlock(&t->lock);
        }

        if (target == NULL) {
            spin_unlock(&wait_lock);
            return -1;
        }

        if (mytask() != NULL) {
            sched_sleep(&wait_lock, &wait_lock);
        } else {
            /*
             * Supporting kthread_join() called directly from boot/test context
             * (mytask() == NULL) while peer harts execute scheduler().
             */
            spin_unlock(&wait_lock);
            push_off();
            ipi_handle_interrupt();
            pop_off();
            rcu_note_quiescent_state();
            cpu_relax();
            spin_lock(&wait_lock);
        }
    }
}

/* =========================================================================
 * Timer Preemption, Condition Synchronization & Main SMP Scheduler Loop
 * ========================================================================= */

void sched_tick(void)
{
    struct cpu *c = mycpu();
    c->local_ticks++;

    struct task *t = c->current;
    if (t != NULL) {
        t->slice_ticks++;
    }

    /*
     * A timer tick occurring outside any RCU read-side critical section
     * (verified inside rcu_note_quiescent_state via read_depth == 0) is a
     * valid RCU quiescent state on this hart.
     */
    if (c->noff == 0) {
        rcu_note_quiescent_state();
    }
}

bool sched_should_preempt(void)
{
    push_off();
    struct cpu *c = mycpu();
    struct task *t = c->current;
    bool should = (t != NULL) &&
                  (t->state == TASK_RUNNING) &&
                  (c->noff == 1) &&
                  (t->slice_ticks >= SCHED_QUANTUM_TICKS);
    pop_off();
    return should;
}

void sched_yield(void)
{
    struct task *t = mytask();
    if (t == NULL) {
        return;
    }

    spin_lock(&t->lock);
    if (mycpu()->noff != 1) {
        kpanic("sched_yield: called while holding additional spinlocks");
    }

    t->state = TASK_RUNNABLE;

    bool intena = mycpu()->intena;
    swtch(&t->ctx, &mycpu()->sched_ctx);
    mycpu()->intena = intena;

    spin_unlock(&t->lock);
}

void sched_sleep(void *chan, struct spinlock *lk)
{
    struct task *t = mytask();
    if (t == NULL) {
        kpanic("sched_sleep: no current task");
    }
    if (lk == NULL) {
        kpanic("sched_sleep: null condition spinlock");
    }

    if (lk != &t->lock) {
        spin_lock(&t->lock);
        spin_unlock(lk);
    }

    if (mycpu()->noff != 1) {
        kpanic("sched_sleep: called while holding extra spinlocks");
    }

    t->sleep_chan = chan;
    t->state      = TASK_SLEEPING;

    bool intena = mycpu()->intena;
    swtch(&t->ctx, &mycpu()->sched_ctx);
    mycpu()->intena = intena;

    t->sleep_chan = NULL;

    if (lk != &t->lock) {
        spin_unlock(&t->lock);
        spin_lock(lk);
    }
}

void sched_wakeup(void *chan)
{
    struct task *self = mytask();

    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &task_table[i];
        if (t == self) {
            continue;
        }
        spin_lock(&t->lock);
        if (t->state == TASK_SLEEPING && t->sleep_chan == chan) {
            t->sleep_chan = NULL;
            t->state      = TASK_RUNNABLE;
            sched_enqueue(t);
        }
        spin_unlock(&t->lock);
    }
}

void scheduler(void)
{
    int hart = cpuid();
    struct cpu *c = &cpus[hart];
    c->current = NULL;

    for (;;) {
        intr_on();

        rcu_note_quiescent_state();
        rcu_process_callbacks();

        bool was_stolen = false;
        spin_lock(&rqs[hart].lock);
        struct task *t = rq_pop_front(&rqs[hart]);
        spin_unlock(&rqs[hart].lock);

        if (t == NULL) {
            t = rq_steal_from_peers(hart);
            if (t != NULL) {
                was_stolen = true;
            }
        }

        if (t != NULL) {
            spin_lock(&t->lock);
            t->in_rq = false;

            if (t->state == TASK_RUNNABLE) {
                if (was_stolen) {
                    t->stolen_count++;
                }
                t->state       = TASK_RUNNING;
                t->slice_ticks = 0;
                t->last_hart   = hart;
                t->run_count++;

                c->current = t;
                __atomic_fetch_add(&c->ctx_switches, 1ULL, __ATOMIC_RELAXED);

                swtch(&c->sched_ctx, &t->ctx);

                c->current = NULL;

                /*
                 * Deferred SMP-safe re-enqueue: t has completely vacated its
                 * kernel stack onto this CPU's scheduler boot stack while we
                 * still hold t->lock, so it is now safe for any hart to pop or
                 * steal t from rqs[hart].
                 */
                if (t->state == TASK_RUNNABLE && !t->in_rq) {
                    uint32_t qcnt_after = 0;
                    spin_lock(&rqs[hart].lock);
                    if (rq_push_back(&rqs[hart], t)) {
                        t->in_rq   = true;
                        qcnt_after = rqs[hart].count;
                    }
                    spin_unlock(&rqs[hart].lock);

                    if (qcnt_after > 1U) {
                        ipi_broadcast_reschedule();
                    }
                }
            }
            spin_unlock(&t->lock);

            rcu_note_quiescent_state();
            rcu_process_callbacks();
        } else {
            /*
             * No runnable tasks locally or on peer harts. Disable interrupts
             * briefly and re-verify local queue emptiness before WFI so an IPI
             * arriving right before WFI wakes the hart without a lost wakeup.
             */
            intr_off();
            if (__atomic_load_n(&rqs[hart].count, __ATOMIC_ACQUIRE) == 0U) {
                wfi();
            }
            intr_on();
        }
    }
}

/* =========================================================================
 * Scheduler Table & Diagnostics Accessors
 * ========================================================================= */

struct task *sched_get_task_table(void)
{
    return task_table;
}

struct spinlock *sched_get_wait_lock(void)
{
    return &wait_lock;
}

void sched_get_stats(struct sched_stats *out)
{
    if (out == NULL) {
        return;
    }

    uint64_t total_sw = 0;
    uint64_t total_st = 0;

    for (int i = 0; i < NCPU; i++) {
        uint64_t sw = __atomic_load_n(&cpus[i].ctx_switches, __ATOMIC_RELAXED);
        uint64_t st = __atomic_load_n(&cpus[i].steals_done, __ATOMIC_RELAXED);
        out->per_hart_switches[i] = sw;
        out->per_hart_steals[i]   = st;
        total_sw += sw;
        total_st += st;
    }

    out->total_ctx_switches = total_sw;
    out->total_steals       = total_st;
}

void sched_get_hart_snapshots(struct sched_hart_snapshot *out, int max_harts)
{
    if (out == NULL || max_harts <= 0) {
        return;
    }

    int limit = (max_harts < NCPU) ? max_harts : NCPU;
    for (int h = 0; h < limit; h++) {
        struct sched_hart_snapshot *s = &out[h];
        memset(s, 0, sizeof(*s));

        s->online       = __atomic_load_n(&cpus[h].online, __ATOMIC_ACQUIRE);
        s->noff         = __atomic_load_n(&cpus[h].noff, __ATOMIC_RELAXED);
        s->local_ticks  = __atomic_load_n(&cpus[h].local_ticks, __ATOMIC_RELAXED);
        s->ctx_switches = __atomic_load_n(&cpus[h].ctx_switches, __ATOMIC_RELAXED);
        s->steals_done  = __atomic_load_n(&cpus[h].steals_done, __ATOMIC_RELAXED);

        struct task *cur = __atomic_load_n(&cpus[h].current, __ATOMIC_ACQUIRE);
        if (cur != NULL) {
            s->current_tid     = __atomic_load_n(&cur->tid, __ATOMIC_RELAXED);
            s->current_is_user = __atomic_load_n(&cur->is_user, __ATOMIC_RELAXED);
            strncpy(s->current_name, cur->name, sizeof(s->current_name) - 1U);
            s->current_name[sizeof(s->current_name) - 1U] = '\0';
        } else {
            s->current_tid = 0;
        }

        spin_lock(&rqs[h].lock);
        uint32_t cnt = rqs[h].count;
        s->rq_count  = cnt;
        uint32_t preview = (cnt < SCHED_SNAP_RQ_PREVIEW) ? cnt : SCHED_SNAP_RQ_PREVIEW;
        for (uint32_t i = 0; i < preview; i++) {
            uint32_t idx = (rqs[h].head + i) % RQ_CAPACITY;
            struct task *qt = rqs[h].buf[idx];
            s->rq_tids[i] = (qt != NULL) ? qt->tid : 0;
        }
        spin_unlock(&rqs[h].lock);
    }
}
