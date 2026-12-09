/*
 * tests/host/host_smp_test.c
 *
 * Native Multi-Core POSIX Hardware Verification & Benchmark Suite.
 *
 * Compiles and stress-tests 7 unmodified RISC-V SMP kernel subsystems across
 * real host CPU cores via pthreads:
 *   1. kernel/sync/spinlock.c  (FIFO Ticket Spinlock)
 *   2. kernel/sync/mcs_lock.c  (Cache-Local MCS Queue Spinlock)
 *   3. kernel/mm/pmm.c         (Binary Buddy Page Allocator + CoW Atomic Refcounts)
 *   4. kernel/mm/kalloc.c      (Per-CPU Magazine & Size-Class Slab Allocator)
 *   5. kernel/mm/vm.c          (Sv39 3-Level Page Tables + Concurrent CoW Faults)
 *   6. kernel/sync/rcu.c       (Epoch-Based Read-Copy-Update Grace Periods)
 *   7. kernel/parallel/parallel.c (Work-Stealing par_for & 128x128 MatMul Speedup)
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "mcs_lock.h"
#include "pmm.h"
#include "kalloc.h"
#include "vm.h"
#include "rcu.h"
#include "parallel.h"

int  host_dram_init(void);
void host_register_hart(int hartid);
void host_set_online_harts(uint32_t num_harts);

#ifndef HOST_HARTS
#define HOST_HARTS      4
#endif

#define LOCK_ITERS      150000ULL
#define PMM_ROUNDS      64U
#define SLAB_ROUNDS     300U
#define RCU_READ_ITERS  4000U
#define RCU_WRITE_EPOCHS 24U
#define MATMUL_DIM      128U

/* Sense-reversing pthread barrier (macOS lacks pthread_barrier_t) */
struct host_barrier {
    volatile uint32_t arrived;
    volatile uint32_t phase;
};

static void barrier_wait(struct host_barrier *b, uint32_t n)
{
    uint32_t p = __atomic_load_n(&b->phase, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&b->arrived, 1U, __ATOMIC_ACQ_REL) == n) {
        __atomic_store_n(&b->arrived, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&b->phase, p + 1U, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&b->phase, __ATOMIC_ACQUIRE) == p) {
            cpu_relax();
        }
    }
}

/* =========================================================================
 * Stage 1 & 2: Ticket Spinlock vs. MCS Queue Spinlock Contention
 * ========================================================================= */
static struct host_barrier g_bar = { 0, 0 };
static struct spinlock     g_ticket_lk;
static struct mcs_lock     g_mcs_lk;
static volatile uint64_t   g_ticket_cnt = 0;
static volatile uint64_t   g_ticket_chk = 0;
static volatile uint64_t   g_mcs_cnt    = 0;
static volatile uint64_t   g_mcs_chk    = 0;

static void *lock_stress_worker(void *arg)
{
    int hart = (int)(uintptr_t)arg;
    host_register_hart(hart);

    barrier_wait(&g_bar, HOST_HARTS);
    for (uint64_t i = 0; i < LOCK_ITERS; i++) {
        spin_lock(&g_ticket_lk);
        uint64_t a = g_ticket_cnt;
        uint64_t b = g_ticket_chk;
        if (a != b) {
            kpanic("Ticket spinlock race detected");
        }
        g_ticket_cnt = a + 1;
        g_ticket_chk = b + 1;
        spin_unlock(&g_ticket_lk);
    }

    barrier_wait(&g_bar, HOST_HARTS);
    for (uint64_t i = 0; i < LOCK_ITERS; i++) {
        struct mcs_node node;
        mcs_lock(&g_mcs_lk, &node);
        uint64_t a = g_mcs_cnt;
        uint64_t b = g_mcs_chk;
        if (a != b) {
            kpanic("MCS spinlock race detected");
        }
        g_mcs_cnt = a + 1;
        g_mcs_chk = b + 1;
        mcs_unlock(&g_mcs_lk, &node);
    }
    return NULL;
}

/* =========================================================================
 * Stage 3 & 4: Binary Buddy PMM + Per-CPU Magazine Slab Stress
 * ========================================================================= */
static void *volatile g_shared_cow_pa = NULL;

static void *mm_stress_worker(void *arg)
{
    int hart = (int)(uintptr_t)arg;
    host_register_hart(hart);

    barrier_wait(&g_bar, HOST_HARTS);

    for (uint32_t r = 0; r < PMM_ROUNDS; r++) {
        uint32_t order = (r + (uint32_t)hart) % 5U; /* 4 KiB .. 64 KiB */
        uint8_t *blk = (uint8_t *)pmm_alloc_pages(order);
        if (blk == NULL) {
            kpanic("pmm_alloc_pages returned NULL");
        }
        size_t bytes = (size_t)PAGE_SIZE << order;
        blk[0] = (uint8_t)(hart ^ r);
        blk[bytes - 1] = (uint8_t)~(hart ^ r);
        if (blk[0] != (uint8_t)(hart ^ r) || blk[bytes - 1] != (uint8_t)~(hart ^ r)) {
            kpanic("buddy block corruption");
        }
        pmm_free_pages(blk, order);
    }

    /* Cross-hart CoW refcount race check */
    barrier_wait(&g_bar, HOST_HARTS);
    if (hart != 0) {
        pmm_page_ref_inc(g_shared_cow_pa);
    }
    barrier_wait(&g_bar, HOST_HARTS);
    if (hart != 0) {
        pmm_free_page(g_shared_cow_pa);
    }
    barrier_wait(&g_bar, HOST_HARTS);

    /* Per-CPU magazine & size-class slab stress (16 B .. 4096 B) */
    static const size_t classes[] = { 16, 32, 64, 128, 256, 512, 1024, 2048, 4096 };
    for (uint32_t r = 0; r < SLAB_ROUNDS; r++) {
        uint8_t *ptrs[ARRAY_SIZE(classes)];
        for (size_t c = 0; c < ARRAY_SIZE(classes); c++) {
            ptrs[c] = (uint8_t *)kmalloc(classes[c]);
            if (ptrs[c] == NULL) {
                kpanic("kmalloc returned NULL");
            }
            ptrs[c][0] = (uint8_t)(hart + c + r);
            ptrs[c][classes[c] - 1] = (uint8_t)~(hart + c + r);
        }
        for (size_t c = 0; c < ARRAY_SIZE(classes); c++) {
            if (ptrs[c][0] != (uint8_t)(hart + c + r) ||
                ptrs[c][classes[c] - 1] != (uint8_t)~(hart + c + r)) {
                kpanic("slab object corruption");
            }
            kfree(ptrs[c]);
        }
    }
    return NULL;
}

/* =========================================================================
 * Stage 5: Sv39 3-Level Page Tables & Multi-Core CoW Fault Resolution
 * ========================================================================= */
static pagetable_t g_cow_pts[HOST_HARTS];

static void *cow_fault_worker(void *arg)
{
    int hart = (int)(uintptr_t)arg;
    host_register_hart(hart);

    barrier_wait(&g_bar, HOST_HARTS);

    /* All harts simultaneously trigger CoW store fault on shared page 0 */
    if (uvm_handle_cow_fault(g_cow_pts[hart], 0UL) != 0) {
        kpanic("uvm_handle_cow_fault failed under concurrent fault stress");
    }

    uint64_t my_val = 0xC000000000000000ULL | (uint64_t)hart;
    if (copyout(g_cow_pts[hart], 0UL, &my_val, sizeof(my_val)) != 0) {
        kpanic("copyout after CoW fault failed");
    }

    barrier_wait(&g_bar, HOST_HARTS);

    uint64_t readback = 0;
    if (copyin(g_cow_pts[hart], &readback, 0UL, sizeof(readback)) != 0 ||
        readback != my_val) {
        kpanic("CoW private page isolation violated across harts");
    }
    return NULL;
}

/* =========================================================================
 * Stage 6: Epoch-Based RCU Reader/Writer Multi-Core Stress
 * ========================================================================= */
struct rcu_item {
    volatile uint64_t live_magic;
    uint64_t          epoch;
    uint64_t          mirror;
    struct rcu_head   rcu;
};

static struct rcu_item *volatile g_rcu_ptr      = NULL;
static volatile bool             g_rcu_done     = false;
static volatile uint64_t         g_rcu_cb_count = 0;
static volatile uint64_t         g_rcu_reads    = 0;

static void host_rcu_cb(void *arg)
{
    struct rcu_item *it = (struct rcu_item *)arg;
    if (it->live_magic != 0x1122334455667788ULL) {
        kpanic("RCU callback double-free or corruption");
    }
    it->live_magic = 0xDEADDEADDEADDEADULL;
    kfree(it);
    __atomic_fetch_add(&g_rcu_cb_count, 1ULL, __ATOMIC_ACQ_REL);
}

static void *rcu_reader_thread(void *arg)
{
    int hart = (int)(uintptr_t)arg;
    host_register_hart(hart);

    uint64_t local_reads = 0;
    while (!__atomic_load_n(&g_rcu_done, __ATOMIC_ACQUIRE) || local_reads < RCU_READ_ITERS) {
        rcu_read_lock();
        struct rcu_item *p = rcu_dereference(g_rcu_ptr);
        if (p == NULL || p->live_magic != 0x1122334455667788ULL ||
            p->mirror != (p->epoch ^ 0xF0F0F0F00F0F0F0FULL)) {
            kpanic("RCU reader observed reclaimed or torn state");
        }
        rcu_read_unlock();
        local_reads++;

        if ((local_reads & 31ULL) == 0ULL) {
            rcu_note_quiescent_state();
        }
    }

    /* Continue reporting quiescent states until writer finishes final sync */
    rcu_note_quiescent_state();
    __atomic_fetch_add(&g_rcu_reads, local_reads, __ATOMIC_ACQ_REL);
    return NULL;
}

int main(void)
{
    if (host_dram_init() != 0) {
        return 1;
    }

    host_set_online_harts(HOST_HARTS);
    printf("================================================================\n");
    printf(" riscv-smp-kernel: Native Multi-Core Host SMP Verification (%d cores)\n",
           HOST_HARTS);
    printf("================================================================\n");

    /* 1 & 2. Ticket Spinlock & MCS Queue Spinlock */
    spin_init(&g_ticket_lk, "host_ticket");
    mcs_init(&g_mcs_lk, "host_mcs");

    pthread_t th[HOST_HARTS];
    uint64_t t0 = r_time();
    for (int h = 0; h < HOST_HARTS; h++) {
        pthread_create(&th[h], NULL, lock_stress_worker, (void *)(uintptr_t)h);
    }
    for (int h = 0; h < HOST_HARTS; h++) {
        pthread_join(th[h], NULL);
    }
    uint64_t t1 = r_time();
    host_register_hart(0);

    uint64_t exp_locks = (uint64_t)HOST_HARTS * LOCK_ITERS;
    if (g_ticket_cnt != exp_locks || g_mcs_cnt != exp_locks) {
        kpanic("Lock counter mismatch");
    }
    printf("[PASS] 1/6 Ticket Spinlock & MCS Queue Spinlock: %llu + %llu critical sections (%.1f ms)\n",
           (unsigned long long)g_ticket_cnt, (unsigned long long)g_mcs_cnt,
           (double)(t1 - t0) / 1e6);

    /* 3 & 4. Binary Buddy PMM + CoW Refcounting + Per-CPU Magazine Slab */
    pmm_init();
    kalloc_init();

    uint64_t baseline_pages = pmm_free_page_count();
    g_shared_cow_pa = pmm_alloc_page();

    /* Warm per-CPU slab magazines across all harts */
    for (int h = 0; h < HOST_HARTS; h++) {
        host_register_hart(h);
        void *w = kmalloc(64);
        kfree(w);
    }
    host_register_hart(0);

    for (int h = 0; h < HOST_HARTS; h++) {
        pthread_create(&th[h], NULL, mm_stress_worker, (void *)(uintptr_t)h);
    }
    for (int h = 0; h < HOST_HARTS; h++) {
        pthread_join(th[h], NULL);
    }
    host_register_hart(0);

    if (pmm_page_ref_get(g_shared_cow_pa) != 1U) {
        kpanic("Shared CoW page refcount != 1 after peer releases");
    }
    pmm_free_page(g_shared_cow_pa);

    struct kalloc_stats kst;
    kalloc_get_stats(&kst);
    if (kst.active_objects != 0ULL || kst.cpu_fast_hits == 0ULL) {
        kpanic("Slab allocator leak or zero magazine fast hits");
    }
    printf("[PASS] 2/6 Binary Buddy PMM & Per-CPU Magazine Slab: active_objs=%llu, magazine_fast_hits=%llu, free_pages=%llu/%llu\n",
           (unsigned long long)kst.active_objects,
           (unsigned long long)kst.cpu_fast_hits,
           (unsigned long long)pmm_free_page_count(),
           (unsigned long long)baseline_pages);

    /* 5. Sv39 3-Level Page Tables & Concurrent Copy-on-Write Faults */
    kvm_init();
    uint64_t vm_base_pages = pmm_free_page_count();

    g_cow_pts[0] = uvm_create();
    if (uvm_alloc(g_cow_pts[0], 0, 2 * PAGE_SIZE, PTE_W) != 2 * PAGE_SIZE) {
        kpanic("uvm_alloc failed");
    }
    const char *hello = "Sv39 Copy-on-Write Kernel Verification";
    if (copyout(g_cow_pts[0], 0UL, hello, strlen(hello) + 1) != 0) {
        kpanic("initial copyout failed");
    }
    char str_check[64];
    if (copyinstr(g_cow_pts[0], str_check, 0UL, sizeof(str_check)) != 0 ||
        strncmp(str_check, hello, sizeof(str_check)) != 0) {
        kpanic("copyinstr verification failed");
    }

    for (int h = 1; h < HOST_HARTS; h++) {
        g_cow_pts[h] = uvm_create();
        if (uvm_copy_cow(g_cow_pts[0], g_cow_pts[h], 2 * PAGE_SIZE) != 0) {
            kpanic("uvm_copy_cow failed");
        }
    }

    for (int h = 0; h < HOST_HARTS; h++) {
        pthread_create(&th[h], NULL, cow_fault_worker, (void *)(uintptr_t)h);
    }
    for (int h = 0; h < HOST_HARTS; h++) {
        pthread_join(th[h], NULL);
    }
    host_register_hart(0);

    for (int h = 0; h < HOST_HARTS; h++) {
        uvm_free(g_cow_pts[h], 2 * PAGE_SIZE);
    }
    if (pmm_free_page_count() != vm_base_pages) {
        fprintf(stderr, "VM page leak: free=%llu expected=%llu\n",
                (unsigned long long)pmm_free_page_count(),
                (unsigned long long)vm_base_pages);
        kpanic("Sv39 CoW page leak detected");
    }
    printf("[PASS] 3/6 Sv39 3-Level Page Tables & Concurrent CoW Faults: cow_faults=%llu, 0 pages leaked\n",
           (unsigned long long)vm_get_cow_fault_count());

    /* 6. Epoch-Based Read-Copy-Update (RCU) */
    rcu_init();
    struct rcu_item *init_it = (struct rcu_item *)kzalloc(sizeof(*init_it));
    init_it->live_magic = 0x1122334455667788ULL;
    init_it->epoch      = 1ULL;
    init_it->mirror     = 1ULL ^ 0xF0F0F0F00F0F0F0FULL;
    rcu_assign_pointer(g_rcu_ptr, init_it);

    for (int h = 1; h < HOST_HARTS; h++) {
        pthread_create(&th[h], NULL, rcu_reader_thread, (void *)(uintptr_t)h);
    }

    uint64_t sync_reclaimed = 0;
    for (uint64_t ep = 2; ep < 2 + RCU_WRITE_EPOCHS; ep++) {
        struct rcu_item *next = (struct rcu_item *)kzalloc(sizeof(*next));
        next->live_magic = 0x1122334455667788ULL;
        next->epoch      = ep;
        next->mirror     = ep ^ 0xF0F0F0F00F0F0F0FULL;

        struct rcu_item *old = g_rcu_ptr;
        rcu_assign_pointer(g_rcu_ptr, next);

        if ((ep & 1ULL) == 0ULL) {
            synchronize_rcu();
            old->live_magic = 0xDEADDEADDEADDEADULL;
            kfree(old);
            sync_reclaimed++;
        } else {
            call_rcu(&old->rcu, host_rcu_cb, old);
        }
    }

    __atomic_store_n(&g_rcu_done, true, __ATOMIC_RELEASE);
    for (int h = 1; h < HOST_HARTS; h++) {
        pthread_join(th[h], NULL);
    }
    /* Mark finished reader harts offline or record final QS for drain */
    host_set_online_harts(1);
    synchronize_rcu();
    rcu_process_callbacks();
    kfree(g_rcu_ptr);

    if (sync_reclaimed + g_rcu_cb_count != RCU_WRITE_EPOCHS) {
        kpanic("RCU reclamation count mismatch");
    }
    printf("[PASS] 4/6 Epoch-Based RCU: gp_seq=%llu, lockless_reads=%llu, sync_freed=%llu, async_cb_freed=%llu\n",
           (unsigned long long)rcu_get_gp_seq(),
           (unsigned long long)g_rcu_reads,
           (unsigned long long)sync_reclaimed,
           (unsigned long long)g_rcu_cb_count);

    /* 7. Parallel Work-Stealing Fork-Join Compute Engine (128x128 MatMul) */
    host_set_online_harts(HOST_HARTS);
    par_init();
    struct par_matmul_result mm;
    par_benchmark_matmul(MATMUL_DIM, &mm);
    if (!mm.verified) {
        kpanic("Parallel matrix multiply verification failed");
    }
    double speedup = (mm.par_time_ticks > 0)
                     ? ((double)mm.seq_time_ticks / (double)mm.par_time_ticks)
                     : 1.0;
    printf("[PASS] 5/6 Parallel Work-Stealing %ux%u MatMul: seq=%.2f ms, par=%.2f ms (%.2fx speedup, checksum=0x%llx)\n",
           MATMUL_DIM, MATMUL_DIM,
           (double)mm.seq_time_ticks / 1e6,
           (double)mm.par_time_ticks / 1e6,
           speedup,
           (unsigned long long)mm.checksum);

    /* 8. Verify RV64I User Initcode Image Integrity */
    extern const uint8_t user_initcode[];
    extern const size_t  user_initcode_size;
    if (user_initcode_size == 0 || user_initcode[4] != 0x73) {
        kpanic("Embedded RV64I user_initcode validation failed");
    }
    printf("[PASS] 6/6 Embedded RV64I CoW User Init Payload verified (%zu bytes)\n",
           user_initcode_size);

    printf("================================================================\n");
    printf(" ALL HOST MULTI-CORE SMP KERNEL SUBSYSTEM TESTS PASSED!\n");
    printf("================================================================\n");
    return 0;
}
