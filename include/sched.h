#ifndef RISCV_SMP_SCHED_H
#define RISCV_SMP_SCHED_H

#include "types.h"
#include "spinlock.h"

#define MAX_TASKS   64

/*
 * Callee-saved register context for voluntary/preemptive kernel context switches.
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

struct task {
    struct spinlock lock;
    enum task_state state;
    int             tid;
    int             bound_hart;
    uintptr_t       kstack;
    struct context  ctx;
    char            name[32];
};

/*
 * Per-hart CPU state indexed by cpuid() (tp register).
 * Padded to a 64-byte cache line boundary to prevent false sharing across harts.
 */
struct cpu {
    int             hartid;
    int             noff;           /* Depth of push_off() interrupt nesting     */
    bool            intena;         /* Were interrupts enabled before push_off?  */
    volatile bool   online;         /* Has this hart finished SMP bring-up?      */
    uint64_t        local_ticks;    /* Timer interrupts serviced by this hart    */
    struct task    *current;        /* Currently executing task (NULL if idle)   */
    struct context  sched_ctx;      /* Scheduler loop context                    */
} __attribute__((aligned(64)));

int cpuid(void);
struct cpu *mycpu(void);

void sched_init(void);
void sched_hart_online(void);
uint32_t sched_online_harts(void);
void sched_tick(void);
void scheduler(void) __attribute__((noreturn));

#endif /* RISCV_SMP_SCHED_H */
