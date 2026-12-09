/*
 * tests/host/kernel_host_glue.c
 *
 * Host POSIX multi-core hardware shim allowing unmodified kernel C subsystems
 * (spinlock.c, mcs_lock.c, rcu.c, pmm.c, kalloc.c, vm.c, parallel.c) to execute
 * concurrently across real host CPU cores via pthreads and mmap'd 39-bit RAM.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>

#include "types.h"
#include "riscv.h"
#include "sched.h"
#include "ipi.h"

uintptr_t host_kernbase   = 0;
uintptr_t host_etext      = 0;
uintptr_t host_erodata    = 0;
uintptr_t host_kernel_end = 0;

/* Dummy trampoline page symbol referenced by kernel/mm/vm.c */
char _trampoline[PAGE_SIZE] __attribute__((aligned(4096)));

volatile uint32_t hart_irq_flags[NCPU];

static __thread int      tls_hartid  = 0;
static __thread bool     tls_intr_en = false;
static __thread uint64_t tls_satp    = 0;

static struct cpu        host_cpus[NCPU];
static volatile uint32_t host_online_mask  = 1U;
static volatile uint32_t host_online_count = 1U;
static volatile uint64_t host_shootdowns   = 0ULL;

/* =========================================================================
 * Host CSR & Platform Primitives
 * ========================================================================= */

uint64_t host_get_tp(void)        { return (uint64_t)tls_hartid; }
void     host_set_tp(uint64_t x)  { tls_hartid = (int)x; }
bool     host_intr_get(void)      { return tls_intr_en; }
void     host_intr_on(void)       { tls_intr_en = true; }
void     host_intr_off(void)      { tls_intr_en = false; }
uint64_t host_get_satp(void)      { return tls_satp; }
void     host_set_satp(uint64_t x){ tls_satp = x; }

uint64_t host_rdtime(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t host_rdcycle(void)
{
    return host_rdtime();
}

void kpanic(const char *msg)
{
    fprintf(stderr, "\n[HOST KERNEL PANIC] hart %d: %s\n",
            tls_hartid, msg ? msg : "unknown");
    fflush(stderr);
    abort();
}

int cpuid(void)
{
    return tls_hartid;
}

struct cpu *mycpu(void)
{
    return &host_cpus[tls_hartid];
}

struct task *mytask(void)
{
    return NULL;
}

void host_register_hart(int hartid)
{
    tls_hartid  = hartid;
    tls_intr_en = false;
    host_cpus[hartid].hartid = hartid;
    host_cpus[hartid].noff   = 0;
    host_cpus[hartid].intena = false;
    host_cpus[hartid].online = true;
}

void host_set_online_harts(uint32_t num_harts)
{
    uint32_t mask = 0U;
    for (uint32_t h = 0; h < num_harts && h < NCPU; h++) {
        host_cpus[h].hartid = (int)h;
        host_cpus[h].online = true;
        mask |= (1U << h);
    }
    __atomic_store_n(&host_online_count, num_harts, __ATOMIC_RELEASE);
    __atomic_store_n(&host_online_mask, mask, __ATOMIC_RELEASE);
}

uint32_t sched_online_harts(void)
{
    return __atomic_load_n(&host_online_count, __ATOMIC_ACQUIRE);
}

uint32_t sched_online_hart_mask(void)
{
    return __atomic_load_n(&host_online_mask, __ATOMIC_ACQUIRE);
}

void sched_yield(void)
{
    cpu_relax();
}

/* =========================================================================
 * Host IPI & TLB Shootdown Hooks
 * ========================================================================= */

void ipi_broadcast_reschedule(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void ipi_handle_interrupt(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void ipi_tlb_shootdown_all(uintptr_t va, bool flush_all)
{
    (void)va;
    (void)flush_all;
    __atomic_fetch_add(&host_shootdowns, 1ULL, __ATOMIC_ACQ_REL);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

uint64_t ipi_get_shootdown_count(void)
{
    return __atomic_load_n(&host_shootdowns, __ATOMIC_ACQUIRE);
}

uint64_t ipi_get_resched_count(void)
{
    return 0ULL;
}

/* =========================================================================
 * Host POSIX Thread Backing for kthread_create_on / kthread_join (parallel.c)
 * ========================================================================= */

#define HOST_MAX_KTHREADS 64

struct host_kthread_slot {
    bool         used;
    pthread_t    pth;
    int          target_hart;
    kthread_fn_t fn;
    void        *arg;
};

static pthread_mutex_t          kt_mu = PTHREAD_MUTEX_INITIALIZER;
static struct host_kthread_slot kt_slots[HOST_MAX_KTHREADS];

static void *host_kthread_start(void *raw)
{
    struct host_kthread_slot *slot = (struct host_kthread_slot *)raw;
    host_register_hart(slot->target_hart);
    slot->fn(slot->arg);
    return NULL;
}

int kthread_create_on(int target_hart, kthread_fn_t fn, void *arg, const char *name)
{
    (void)name;
    pthread_mutex_lock(&kt_mu);
    int idx = -1;
    for (int i = 0; i < HOST_MAX_KTHREADS; i++) {
        if (!kt_slots[i].used) {
            kt_slots[i].used        = true;
            kt_slots[i].target_hart = (target_hart >= 0 && target_hart < NCPU) ? target_hart : 0;
            kt_slots[i].fn          = fn;
            kt_slots[i].arg         = arg;
            idx = i;
            break;
        }
    }
    pthread_mutex_unlock(&kt_mu);

    if (idx < 0) {
        return -1;
    }

    if (pthread_create(&kt_slots[idx].pth, NULL, host_kthread_start, &kt_slots[idx]) != 0) {
        pthread_mutex_lock(&kt_mu);
        kt_slots[idx].used = false;
        pthread_mutex_unlock(&kt_mu);
        return -1;
    }
    return idx + 1;
}

int kthread_join(int tid, int *status_out)
{
    if (tid <= 0 || tid > HOST_MAX_KTHREADS) {
        return -1;
    }
    int idx = tid - 1;
    pthread_join(kt_slots[idx].pth, NULL);

    pthread_mutex_lock(&kt_mu);
    kt_slots[idx].used = false;
    pthread_mutex_unlock(&kt_mu);

    if (status_out != NULL) {
        *status_out = 0;
    }
    return 0;
}

/* =========================================================================
 * Simulated 128 MiB Physical DRAM Pool in Canonical Sv39 (< 256 GiB) Space
 * ========================================================================= */

int host_dram_init(void)
{
    void *raw = mmap(NULL, DRAM_SIZE + PAGE_SIZE,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (raw == MAP_FAILED) {
        perror("mmap");
        return -1;
    }

    host_kernbase   = ALIGN_UP((uintptr_t)raw, PAGE_SIZE);
    host_etext      = host_kernbase + 4UL * PAGE_SIZE;
    host_erodata    = host_kernbase + 8UL * PAGE_SIZE;
    host_kernel_end = host_kernbase + 16UL * PAGE_SIZE;

    if (PHYSTOP >= MAXVA) {
        fprintf(stderr, "ERROR: mmap region 0x%lx exceeds 39-bit Sv39 MAXVA\n",
                (unsigned long)host_kernbase);
        return -1;
    }

    host_register_hart(0);
    return 0;
}
