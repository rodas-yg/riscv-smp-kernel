#ifndef RISCV_SMP_SCHED_H
#define RISCV_SMP_SCHED_H

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "trap.h"

#define MAX_TASKS           64
#define TASK_KSTACK_ORDER   2       /* 2^2 * 4 KiB = 16 KiB per task kernel stack */
#define TASK_KSTACK_SIZE    (PAGE_SIZE << TASK_KSTACK_ORDER)
#define SCHED_QUANTUM_TICKS 2U      /* Preempt running task after 2 timer ticks   */
#define RQ_CAPACITY         64

/*
 * Callee-saved register context switched by swtch(old, new) in swtch.S.
 */
struct context {
    uint64_t ra;
    uint64_t sp;
    uint64_t s0;
    uint64_t s1;
    uint64_t s2;
    uint64_t s3;
    uint64_t s4;
    uint64_t s5;
    uint64_t s6;
    uint64_t s7;
    uint64_t s8;
    uint64_t s9;
    uint64_t s10;
    uint64_t s11;
};

enum task_state {
    TASK_UNUSED = 0,
    TASK_EMBRYO,
    TASK_RUNNABLE,
    TASK_RUNNING,
    TASK_SLEEPING,
    TASK_ZOMBIE,
};

typedef void (*kthread_fn_t)(void *arg);

/*
 * Unified Kernel Thread & User Process Descriptor (Linux task_struct style).
 * Scheduled across all online harts via per-hart work-stealing runqueues.
 */
struct task {
    struct spinlock        lock;
    enum task_state        state;
    int                    tid;
    bool                   is_user;
    bool                   in_rq;
    bool                   killed;
    int                    exit_status;
    int                    last_hart;
    uint32_t               slice_ticks;
    uint64_t               run_count;
    uint64_t               stolen_count;
    void                  *sleep_chan;
    struct task           *parent;

    /* Kernel stack & context switch state */
    uintptr_t              kstack_base;
    struct context         ctx;

    /* Kernel thread payload (when is_user == false) */
    kthread_fn_t           kthread_fn;
    void                  *kthread_arg;

    /* User-mode address space (when is_user == true) */
    pagetable_t            pagetable;
    struct user_trapframe *trapframe;
    uint64_t               sz;

    char                   name[32];
};

/*
 * Per-hart CPU state (cache-line aligned to prevent false sharing).
 */
struct cpu {
    int             hartid;
    int             noff;           /* Depth of push_off() interrupt nesting     */
    bool            intena;         /* Interrupt state prior to push_off()       */
    volatile bool   online;         /* SMP bring-up complete on this hart        */
    uint64_t        local_ticks;    /* Timer interrupts serviced by this hart    */
    uint64_t        ctx_switches;   /* Context switches executed on this hart    */
    uint64_t        steals_done;    /* Tasks stolen from peer harts' runqueues   */
    struct task    *current;        /* Currently executing task (NULL if idle)   */
    struct context  sched_ctx;      /* Saved scheduler loop register context     */
} __attribute__((aligned(64)));

struct sched_stats {
    uint64_t total_ctx_switches;
    uint64_t total_steals;
    uint64_t per_hart_switches[NCPU];
    uint64_t per_hart_steals[NCPU];
};

#define SCHED_SNAP_RQ_PREVIEW 6

struct sched_hart_snapshot {
    bool     online;
    int      noff;
    uint64_t local_ticks;
    uint64_t ctx_switches;
    uint64_t steals_done;
    uint32_t rq_count;
    int      current_tid;
    bool     current_is_user;
    char     current_name[16];
    int      rq_tids[SCHED_SNAP_RQ_PREVIEW];
};

/* Low-level context switch (kernel/sched/swtch.S) */
void swtch(struct context *old_ctx, struct context *new_ctx);

int          cpuid(void);
struct cpu  *mycpu(void);
struct task *mytask(void);

void         sched_init(void);
void         sched_hart_online(void);
uint32_t     sched_online_harts(void);
uint32_t     sched_online_hart_mask(void);

/* Task allocation & kernel thread lifecycle */
struct task *task_alloc(const char *name, bool is_user);
void         task_free(struct task *t);
void         sched_enqueue(struct task *t);

int          kthread_create(kthread_fn_t fn, void *arg, const char *name);
int          kthread_create_on(int target_hart, kthread_fn_t fn, void *arg, const char *name);
void         kthread_exit(int status) __attribute__((noreturn));
int          kthread_join(int tid, int *status_out);

/* Preemption & condition synchronization */
void         sched_tick(void);
bool         sched_should_preempt(void);
#ifdef HOST_SMP_TEST
#define sched_yield kernel_sched_yield
#endif
void         sched_yield(void);
void         sched_sleep(void *chan, struct spinlock *lk);
void         sched_wakeup(void *chan);
void         scheduler(void) __attribute__((noreturn));

/* Access global task table (for proc_wait /proc_fork parent-child scans) */
struct task *sched_get_task_table(void);
struct spinlock *sched_get_wait_lock(void);
void         sched_get_stats(struct sched_stats *out);
void         sched_get_hart_snapshots(struct sched_hart_snapshot *out, int max_harts);

#endif /* RISCV_SMP_SCHED_H */
