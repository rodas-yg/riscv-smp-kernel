/*
 * tests/test_all.c
 *
 * Comprehensive 6-Stage Multi-Core RISC-V SMP Verification & Parallel
 * Speedup Benchmark Suite.
 *
 * Overrides weak kernel_run_tests() in boot/start.c when linked into
 * build/kernel_test.elf:
 *   - Stage 1: Multi-Hart Bare-Metal SMP Rendezvous & Ticket vs. MCS Spinlock Benchmark
 *   - Stage 2: Concurrent Binary Buddy PMM, CoW Refcounting & Per-CPU Slab Stress
 *   - Stage 3: Sv39 Paging, CLINT Per-Hart Timers & Bidirectional IPI TLB Shootdowns
 *   - Stage 4: Preemptive Work-Stealing Scheduler, Epoch RCU & Parallel 48x48 MatMul
 *   - Stage 5: User-Mode (U-mode) Execution, Syscalls & Copy-on-Write fork()
 *   - Stage 6: VirtIO-MMIO Block Device Probe & Sector Read/Write Integrity
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "mcs_lock.h"
#include "rcu.h"
#include "pmm.h"
#include "kalloc.h"
#include "ipi.h"
#include "vm.h"
#include "trap.h"
#include "sched.h"
#include "proc.h"
#include "syscall.h"
#include "plic.h"
#include "virtio.h"
#include "parallel.h"

extern const uint8_t user_initcode[];
extern const size_t  user_initcode_size;

#define BARRIER_SPIN_LIMIT      200000000UL
#define STAGE1_LOCK_ITERS       4000U
#define STAGE2_BUDDY_ROUNDS     24U
#define STAGE2_SLAB_ROUNDS      96U
#define STAGE3_SHOOTDOWN_ITERS  8U
#define STAGE4_NUM_WORKERS      16
#define STAGE4_WORKER_ITERS     400U
#define STAGE4_WRITER_EPOCHS    12U
#define STAGE4_MATMUL_DIM       160U

/* =========================================================================
 * Reusable Sense-Reversing Multi-Hart SMP Barrier
 * ========================================================================= */
struct smp_barrier {
    volatile uint32_t arrived;
    volatile uint32_t phase;
};

static struct smp_barrier g_boot_barrier = { 0U, 0U };

static void smp_barrier_sync(struct smp_barrier *b, uint32_t total_harts)
{
    uint32_t cur_phase = __atomic_load_n(&b->phase, __ATOMIC_ACQUIRE);
    uint32_t count     = __atomic_add_fetch(&b->arrived, 1U, __ATOMIC_ACQ_REL);

    if (count == total_harts) {
        __atomic_store_n(&b->arrived, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&b->phase, cur_phase + 1U, __ATOMIC_RELEASE);
    } else {
        uint64_t spins = 0;
        while (__atomic_load_n(&b->phase, __ATOMIC_ACQUIRE) == cur_phase) {
            cpu_relax();
            if (++spins > BARRIER_SPIN_LIMIT) {
                kpanic("test_all: SMP barrier timeout waiting for peer harts");
            }
        }
    }
}

/* =========================================================================
 * Stage 1 Shared State (Ticket Spinlock vs. MCS Queue Spinlock)
 * ========================================================================= */
static struct spinlock   s1_ticket_lock;
static struct mcs_lock   s1_mcs_lock;
static volatile uint64_t s1_ticket_counter = 0;
static volatile uint64_t s1_mcs_counter    = 0;

/* =========================================================================
 * Stage 2 Shared State (Buddy PMM, Atomic CoW Refcount & Per-CPU Slab)
 * ========================================================================= */
#define COW_SHARED_MAGIC 0x5AFEbeefCAFE1234UL

static uint64_t            s2_pmm_baseline      = 0;
static uint64_t            s2_free_with_one     = 0;
static uint64_t            s2_slab_baseline     = 0;
static struct kalloc_stats s2_kstats_before;
static void *volatile      s2_shared_cow_page   = NULL;

static const size_t s2_alloc_sizes[] = {
    16, 32, 64, 128, 256, 512, 1024, 2048, 4096
};

/* =========================================================================
 * Stage 3 Shared State (Sv39 VM, CLINT Timers & IPI TLB Shootdowns)
 * ========================================================================= */
static uint64_t s3_base_shootdowns = 0;

/* =========================================================================
 * Stage 4 Shared State (Work-Stealing Scheduler & Epoch RCU Stress)
 * ========================================================================= */
#define RCU_MAGIC_LIVE      0x5243555F4C495645UL
#define RCU_MAGIC_DEAD      0xDEADDEADDEADDEADUL
#define RCU_INVARIANT_MASK  0xA5A5A5A55A5A5A5AUL

struct rcu_test_config {
    volatile uint64_t magic;
    uint64_t          version;
    uint64_t          payload_a;
    uint64_t          payload_b;
    struct rcu_head   rcu;
};

static struct rcu_test_config *volatile g_rcu_cfg              = NULL;
static volatile uint64_t                s4_rcu_reads_completed = 0;
static volatile uint64_t                s4_sync_rcu_reclaimed  = 0;
static volatile uint64_t                s4_call_rcu_reclaimed  = 0;
static volatile uint64_t                s4_compute_sink        = 0;

static void s4_rcu_reclaim_cb(void *arg)
{
    struct rcu_test_config *old = (struct rcu_test_config *)arg;
    if (old == NULL || old->magic != RCU_MAGIC_LIVE) {
        kpanic("Stage 4: invalid RCU object passed to call_rcu callback");
    }
    old->magic = RCU_MAGIC_DEAD;
    kfree(old);
    __atomic_fetch_add(&s4_call_rcu_reclaimed, 1UL, __ATOMIC_ACQ_REL);
}

static void s4_rcu_worker(void *arg)
{
    uint64_t worker_id = (uint64_t)(uintptr_t)arg;
    uint64_t acc       = worker_id * 0x9E3779B97F4A7C15UL;

    for (uint32_t iter = 0; iter < STAGE4_WORKER_ITERS; iter++) {
        rcu_read_lock();

        struct rcu_test_config *cfg = rcu_dereference(g_rcu_cfg);
        if (cfg == NULL || cfg->magic != RCU_MAGIC_LIVE) {
            kpanic("Stage 4: RCU reader observed NULL or reclaimed object");
        }
        if (cfg->payload_b != (cfg->version ^ RCU_INVARIANT_MASK)) {
            kpanic("Stage 4: RCU reader observed torn configuration fields");
        }

        /* Simulate CPU work inside RCU read-side critical section */
        for (uint32_t spin = 0; spin < 200U; spin++) {
            acc ^= (cfg->payload_a + spin) * 0x100000001B3UL;
            cpu_relax();
        }

        /* Verify writer never reclaimed cfg while our RCU read lock was held */
        if (cfg->magic != RCU_MAGIC_LIVE) {
            kpanic("Stage 4: RCU grace period violated while reader active");
        }

        rcu_read_unlock();

        if ((iter & 15U) == 15U) {
            rcu_note_quiescent_state();
            rcu_process_callbacks();
            sched_yield();
        }
    }

    __atomic_fetch_xor(&s4_compute_sink, acc, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s4_rcu_reads_completed, STAGE4_WORKER_ITERS, __ATOMIC_ACQ_REL);
    kthread_exit(0);
}

static void s4_rcu_writer(void *arg)
{
    (void)arg;

    for (uint64_t epoch = 2; epoch < 2 + STAGE4_WRITER_EPOCHS; epoch++) {
        struct rcu_test_config *next = (struct rcu_test_config *)kzalloc(sizeof(*next));
        if (next == NULL) {
            kpanic("Stage 4: RCU writer kzalloc failed");
        }
        next->magic     = RCU_MAGIC_LIVE;
        next->version   = epoch;
        next->payload_a = 1000UL + epoch;
        next->payload_b = epoch ^ RCU_INVARIANT_MASK;

        struct rcu_test_config *old = g_rcu_cfg;
        rcu_assign_pointer(g_rcu_cfg, next);

        if ((epoch & 1UL) == 0UL) {
            /* Synchronous grace-period wait before immediate poison & free */
            synchronize_rcu();
            if (old->magic != RCU_MAGIC_LIVE) {
                kpanic("Stage 4: old RCU object corrupted before synchronize_rcu free");
            }
            old->magic = RCU_MAGIC_DEAD;
            kfree(old);
            __atomic_fetch_add(&s4_sync_rcu_reclaimed, 1UL, __ATOMIC_ACQ_REL);
        } else {
            /* Asynchronous deferred callback reclamation */
            call_rcu(&old->rcu, s4_rcu_reclaim_cb, old);
        }

        rcu_process_callbacks();
        sched_yield();
    }

    synchronize_rcu();
    rcu_process_callbacks();
    kthread_exit(0);
}

static void s4_rcu_drain_hart(void *arg)
{
    (void)arg;
    rcu_note_quiescent_state();
    rcu_process_callbacks();
    kthread_exit(0);
}

/* =========================================================================
 * Stages 4, 5 & 6 Master Runner Thread (executes inside live SMP scheduler)
 * ========================================================================= */
static void master_scheduler_test_thread(void *arg)
{
    (void)arg;

    /* ---------------------------------------------------------------------
     * Stage 4: Preemptive Work-Stealing Scheduler, RCU & Parallel MatMul
     * --------------------------------------------------------------------- */
    uint64_t gp_before = rcu_get_gp_seq();

    struct rcu_test_config *init_cfg = (struct rcu_test_config *)kzalloc(sizeof(*init_cfg));
    if (init_cfg == NULL) {
        kpanic("Stage 4: failed to allocate initial RCU config");
    }
    init_cfg->magic     = RCU_MAGIC_LIVE;
    init_cfg->version   = 1UL;
    init_cfg->payload_a = 1001UL;
    init_cfg->payload_b = 1UL ^ RCU_INVARIANT_MASK;
    rcu_assign_pointer(g_rcu_cfg, init_cfg);

    /*
     * Queue all 16 worker threads + 1 writer thread onto Hart 0 so idle peer
     * harts dynamically steal runnable tasks from Hart 0's runqueue.
     */
    int worker_tids[STAGE4_NUM_WORKERS];
    for (int i = 0; i < STAGE4_NUM_WORKERS; i++) {
        worker_tids[i] = kthread_create_on(0, s4_rcu_worker,
                                           (void *)(uintptr_t)i, "rcu_worker");
        if (worker_tids[i] < 0) {
            kpanic("Stage 4: kthread_create_on failed for rcu_worker");
        }
    }

    int writer_tid = kthread_create_on(0, s4_rcu_writer, NULL, "rcu_writer");
    if (writer_tid < 0) {
        kpanic("Stage 4: kthread_create_on failed for rcu_writer");
    }

    int exit_code = -1;
    if (kthread_join(writer_tid, &exit_code) < 0 || exit_code != 0) {
        kpanic("Stage 4: rcu_writer join failed");
    }

    for (int i = 0; i < STAGE4_NUM_WORKERS; i++) {
        exit_code = -1;
        if (kthread_join(worker_tids[i], &exit_code) < 0 || exit_code != 0) {
            kpanic("Stage 4: rcu_worker join failed");
        }
    }

    /* Ensure any per-hart or global call_rcu callbacks have drained cleanly */
    uint64_t expected_async = STAGE4_WRITER_EPOCHS / 2UL;
    uint64_t expected_sync  = STAGE4_WRITER_EPOCHS - expected_async;

    synchronize_rcu();
    rcu_process_callbacks();

    if (__atomic_load_n(&s4_call_rcu_reclaimed, __ATOMIC_ACQUIRE) < expected_async) {
        int drain_tids[NCPU];
        uint32_t online = sched_online_harts();
        for (uint32_t h = 0; h < online && h < NCPU; h++) {
            drain_tids[h] = kthread_create_on((int)h, s4_rcu_drain_hart, NULL, "rcu_drain");
        }
        for (uint32_t h = 0; h < online && h < NCPU; h++) {
            if (drain_tids[h] >= 0) {
                int dstatus = 0;
                kthread_join(drain_tids[h], &dstatus);
            }
        }
        synchronize_rcu();
        rcu_process_callbacks();
    }

    if (__atomic_load_n(&s4_sync_rcu_reclaimed, __ATOMIC_ACQUIRE) != expected_sync ||
        __atomic_load_n(&s4_call_rcu_reclaimed, __ATOMIC_ACQUIRE) != expected_async) {
        kprintf("[FAIL] Stage 4 RCU reclaim mismatch: sync=%lu/%lu async=%lu/%lu\n",
                __atomic_load_n(&s4_sync_rcu_reclaimed, __ATOMIC_ACQUIRE), expected_sync,
                __atomic_load_n(&s4_call_rcu_reclaimed, __ATOMIC_ACQUIRE), expected_async);
        kpanic("Stage 4: RCU reclamation count mismatch");
    }

    if (__atomic_load_n(&s4_rcu_reads_completed, __ATOMIC_ACQUIRE) !=
        (uint64_t)STAGE4_NUM_WORKERS * STAGE4_WORKER_ITERS) {
        kpanic("Stage 4: RCU reader iteration count mismatch");
    }

    /* Free final live RCU config */
    struct rcu_test_config *final_cfg = g_rcu_cfg;
    rcu_assign_pointer(g_rcu_cfg, NULL);
    synchronize_rcu();
    if (final_cfg != NULL) {
        final_cfg->magic = RCU_MAGIC_DEAD;
        kfree(final_cfg);
    }

    struct sched_stats st;
    sched_get_stats(&st);
    if (SMP_HARTS > 1 && st.total_steals == 0UL) {
        kpanic("Stage 4: work-stealing scheduler recorded 0 cross-hart steals");
    }
    if (rcu_get_gp_seq() <= gp_before) {
        kpanic("Stage 4: RCU grace-period sequence did not advance");
    }

    /* Parallel Fork-Join Work-Stealing 48x48 Matrix Multiply Benchmark */
    struct par_matmul_result mm_res;
    memset(&mm_res, 0, sizeof(mm_res));
    par_benchmark_matmul(STAGE4_MATMUL_DIM, &mm_res);
    if (!mm_res.verified) {
        kpanic("Stage 4: parallel 48x48 matrix multiplication checksum mismatch");
    }

    kprintf("[PASS] Stage 4: Preemptive Work-Stealing Scheduler (steals=%lu, ctx_sw=%lu), "
            "RCU (gp=%lu, reads=%lu) & Parallel %ux%u MatMul verified "
            "(seq_cyc=%lu, par_cyc=%lu, checksum=0x%lx)\n",
            st.total_steals, st.total_ctx_switches,
            rcu_get_gp_seq(), __atomic_load_n(&s4_rcu_reads_completed, __ATOMIC_ACQUIRE),
            STAGE4_MATMUL_DIM, STAGE4_MATMUL_DIM,
            mm_res.seq_cycles, mm_res.par_cycles, mm_res.checksum);

    /* ---------------------------------------------------------------------
     * Stage 5: User-Mode (U-mode) Execution, Syscalls & Copy-on-Write fork()
     * --------------------------------------------------------------------- */
    if (user_initcode_size == 0UL) {
        kpanic("Stage 5: embedded user_initcode payload is empty");
    }

    uint64_t cow_before = vm_get_cow_fault_count();
    struct task *uproc  = proc_create_user(user_initcode, user_initcode_size, "user_cow_test");
    if (uproc == NULL) {
        kpanic("Stage 5: proc_create_user failed");
    }

    int upid    = uproc->tid;
    int ustatus = -1;
    int waited  = proc_wait_kernel(upid, &ustatus);
    if (waited < 0 || ustatus != 0) {
        kprintf("[FAIL] Stage 5: proc_wait_kernel returned %d, ustatus=%d\n",
                waited, ustatus);
        kpanic("Stage 5: user-mode CoW test process failed");
    }

    uint64_t cow_after = vm_get_cow_fault_count();
    if (cow_after < 1UL || cow_after <= cow_before) {
        kpanic("Stage 5: Copy-on-Write store page fault was not triggered");
    }

    kprintf("[PASS] Stage 5: User-Mode Syscalls & Copy-on-Write fork() verified "
            "(pid=%d, cow_faults=%lu)\n",
            upid, cow_after);

    /* ---------------------------------------------------------------------
     * Stage 6: VirtIO-MMIO Block Device Read/Write Integrity
     * --------------------------------------------------------------------- */
    if (virtio_blk_is_present()) {
        const size_t io_bytes = 2UL * VIRTIO_BLK_SECTOR_SIZE;
        uint8_t *wbuf = (uint8_t *)kzalloc(io_bytes);
        uint8_t *rbuf = (uint8_t *)kzalloc(io_bytes);
        if (wbuf == NULL || rbuf == NULL) {
            kpanic("Stage 6: failed to allocate VirtIO sector buffers");
        }

        for (size_t i = 0; i < io_bytes; i++) {
            wbuf[i] = (uint8_t)(((i * 37UL) + 0x5AUL) & 0xFFUL);
        }

        /* Write deterministic 512-byte patterns to sectors 1 and 2 */
        if (virtio_blk_rw(1UL, wbuf, 1U, true) != 0) {
            kpanic("Stage 6: VirtIO write to sector 1 failed");
        }
        if (virtio_blk_rw(2UL, wbuf + VIRTIO_BLK_SECTOR_SIZE, 1U, true) != 0) {
            kpanic("Stage 6: VirtIO write to sector 2 failed");
        }

        /* Read back single sectors into fresh zeroed buffer and verify */
        memset(rbuf, 0, io_bytes);
        if (virtio_blk_rw(1UL, rbuf, 1U, false) != 0) {
            kpanic("Stage 6: VirtIO read from sector 1 failed");
        }
        if (virtio_blk_rw(2UL, rbuf + VIRTIO_BLK_SECTOR_SIZE, 1U, false) != 0) {
            kpanic("Stage 6: VirtIO read from sector 2 failed");
        }
        if (memcmp(wbuf, rbuf, io_bytes) != 0) {
            kpanic("Stage 6: VirtIO single-sector readback data mismatch");
        }

        /* Also verify contiguous 2-sector readback */
        memset(rbuf, 0, io_bytes);
        if (virtio_blk_rw(1UL, rbuf, 2U, false) != 0) {
            kpanic("Stage 6: VirtIO 2-sector read failed");
        }
        if (memcmp(wbuf, rbuf, io_bytes) != 0) {
            kpanic("Stage 6: VirtIO multi-sector readback data mismatch");
        }

        kfree(rbuf);
        kfree(wbuf);
        kprintf("[PASS] Stage 6: VirtIO-MMIO Block Driver read/write verified (sectors 1..2)\n");
    } else {
        kprintf("[PASS] Stage 6: VirtIO-MMIO probe clean (no drive attached)\n");
    }

    kprintf("=== ALL KERNEL SMP & PARALLEL TESTS PASSED ===\n");
    kprintf("=== ALL BOOT TESTS PASSED ===\n");
    qemu_exit(0);
}

/* =========================================================================
 * Bare-Metal Multi-Hart Entry Point (Stages 1, 2 & 3 across all SMP_HARTS)
 * ========================================================================= */
void kernel_run_tests(void)
{
    int hart = cpuid();
    const uint32_t expected_harts = (uint32_t)SMP_HARTS;

    if (hart >= (int)expected_harts) {
        return;
    }

    if (hart == 0) {
        spin_init(&s1_ticket_lock, "s1_ticket");
        mcs_init(&s1_mcs_lock, "s1_mcs");
        s1_ticket_counter = 0;
        s1_mcs_counter    = 0;
    }

    /* ---------------------------------------------------------------------
     * Stage 1: Multi-Hart SMP Rendezvous & Ticket vs. MCS Spinlock Benchmark
     * --------------------------------------------------------------------- */
    smp_barrier_sync(&g_boot_barrier, expected_harts);

    if (hart == 0) {
        if (sched_online_harts() < expected_harts) {
            kpanic("Stage 1: online hart count below SMP_HARTS");
        }
    }

    /* 1A. FIFO Ticket Spinlock contention benchmark */
    smp_barrier_sync(&g_boot_barrier, expected_harts);
    uint64_t t_start = (hart == 0) ? r_cycle() : 0UL;

    for (uint32_t i = 0; i < STAGE1_LOCK_ITERS; i++) {
        spin_lock(&s1_ticket_lock);
        uint64_t cur = s1_ticket_counter;
        cpu_relax();
        s1_ticket_counter = cur + 1UL;
        spin_unlock(&s1_ticket_lock);
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);
    uint64_t ticket_cycles = (hart == 0) ? (r_cycle() - t_start) : 0UL;

    if (hart == 0) {
        uint64_t expected_total = (uint64_t)expected_harts * STAGE1_LOCK_ITERS;
        if (s1_ticket_counter != expected_total) {
            kprintf("[FAIL] Stage 1 ticket lock race: got %lu, expected %lu\n",
                    s1_ticket_counter, expected_total);
            kpanic("Stage 1: FIFO ticket spinlock mutual exclusion failed");
        }
    }

    /* 1B. MCS Cache-Local Queue Spinlock contention benchmark */
    smp_barrier_sync(&g_boot_barrier, expected_harts);
    uint64_t m_start = (hart == 0) ? r_cycle() : 0UL;

    for (uint32_t i = 0; i < STAGE1_LOCK_ITERS; i++) {
        struct mcs_node local_node;
        mcs_lock(&s1_mcs_lock, &local_node);
        uint64_t cur = s1_mcs_counter;
        cpu_relax();
        s1_mcs_counter = cur + 1UL;
        mcs_unlock(&s1_mcs_lock, &local_node);
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);
    uint64_t mcs_cycles = (hart == 0) ? (r_cycle() - m_start) : 0UL;

    if (hart == 0) {
        uint64_t expected_total = (uint64_t)expected_harts * STAGE1_LOCK_ITERS;
        if (s1_mcs_counter != expected_total) {
            kprintf("[FAIL] Stage 1 MCS lock race: got %lu, expected %lu\n",
                    s1_mcs_counter, expected_total);
            kpanic("Stage 1: MCS queue spinlock mutual exclusion failed");
        }
        kprintf("[PASS] Stage 1: SMP Rendezvous, Ticket Lock & MCS Queue Lock verified "
                "(harts=%u, ops=%lu, ticket_cyc=%lu, mcs_cyc=%lu)\n",
                expected_harts, expected_total, ticket_cycles, mcs_cycles);
        s2_pmm_baseline = pmm_free_page_count();
    }

    /* ---------------------------------------------------------------------
     * Stage 2: Concurrent Binary Buddy PMM, CoW Refcount & Per-CPU Slab
     * --------------------------------------------------------------------- */
    smp_barrier_sync(&g_boot_barrier, expected_harts);

    /* 2A. Multi-order binary buddy allocation/coalescing + per-hart CoW refs */
    for (uint32_t r = 0; r < STAGE2_BUDDY_ROUNDS; r++) {
        uint32_t order  = (r + (uint32_t)hart) & 3U; /* Orders 0..3 (4 KiB..32 KiB) */
        uint32_t npages = 1U << order;
        uint8_t *blk    = (uint8_t *)pmm_alloc_pages(order);
        if (blk == NULL) {
            kpanic("Stage 2: pmm_alloc_pages returned NULL");
        }
        if (((uintptr_t)blk & ((PAGE_SIZE << order) - 1UL)) != 0UL) {
            kpanic("Stage 2: buddy block alignment violation");
        }

        uint64_t tag = 0xB000000000000000UL | ((uint64_t)hart << 32) | ((uint64_t)r << 8) | order;
        for (uint32_t p = 0; p < npages; p++) {
            volatile uint64_t *words = (volatile uint64_t *)(blk + (size_t)p * PAGE_SIZE);
            words[0]   = tag ^ p;
            words[511] = ~(tag ^ p);
        }
        for (uint32_t p = 0; p < npages; p++) {
            volatile uint64_t *words = (volatile uint64_t *)(blk + (size_t)p * PAGE_SIZE);
            if (words[0] != (tag ^ p) || words[511] != ~(tag ^ p)) {
                kpanic("Stage 2: concurrent buddy block data corruption");
            }
        }
        pmm_free_pages(blk, order);

        /* Per-hart CoW page reference counting check (1 -> 2 -> 3 -> 2 -> 1 -> 0) */
        uint64_t *cow_pg = (uint64_t *)pmm_alloc_page();
        if (cow_pg == NULL || pmm_page_ref_get(cow_pg) != 1U) {
            kpanic("Stage 2: fresh page refcount != 1");
        }
        cow_pg[0] = tag ^ 0xC0DEC0DEUL;
        if (pmm_page_ref_inc(cow_pg) != 2U || pmm_page_ref_inc(cow_pg) != 3U) {
            kpanic("Stage 2: pmm_page_ref_inc unexpected value");
        }
        pmm_free_page(cow_pg);
        if (pmm_page_ref_get(cow_pg) != 2U || cow_pg[0] != (tag ^ 0xC0DEC0DEUL)) {
            kpanic("Stage 2: pmm_free_page freed page while refcount == 2");
        }
        pmm_free_page(cow_pg);
        if (pmm_page_ref_get(cow_pg) != 1U || cow_pg[0] != (tag ^ 0xC0DEC0DEUL)) {
            kpanic("Stage 2: pmm_free_page freed page while refcount == 1");
        }
        pmm_free_page(cow_pg);
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    /* 2B. Shared cross-hart CoW page reference count contention verification */
    if (hart == 0) {
        uint64_t *sh = (uint64_t *)pmm_alloc_page();
        if (sh == NULL) {
            kpanic("Stage 2: failed to allocate shared CoW test page");
        }
        sh[0]            = COW_SHARED_MAGIC;
        s2_shared_cow_page = sh;
        s2_free_with_one = pmm_free_page_count();
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    if (hart != 0) {
        pmm_page_ref_inc(s2_shared_cow_page);
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    if (hart == 0) {
        if (pmm_page_ref_get(s2_shared_cow_page) != expected_harts) {
            kpanic("Stage 2: shared CoW page refcount != SMP_HARTS");
        }
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    /* All peer harts drop their references concurrently; page MUST stay alive */
    if (hart != 0) {
        pmm_free_page(s2_shared_cow_page);
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    if (hart == 0) {
        uint64_t *sh = (uint64_t *)s2_shared_cow_page;
        if (pmm_page_ref_get(sh) != 1U ||
            pmm_free_page_count() != s2_free_with_one ||
            sh[0] != COW_SHARED_MAGIC) {
            kpanic("Stage 2: shared CoW page prematurely freed before final ref dropped");
        }
        /* Final release drops refcount 1 -> 0 and returns page to buddy PMM */
        pmm_free_page(sh);
        s2_shared_cow_page = NULL;
        if (pmm_free_page_count() != s2_pmm_baseline) {
            kprintf("[FAIL] Stage 2 buddy leak: free=%lu baseline=%lu\n",
                    pmm_free_page_count(), s2_pmm_baseline);
            kpanic("Stage 2: physical pages leaked after buddy + CoW stress");
        }
    }

    /* 2C. Warm per-CPU slab magazines, record baseline, then hammer 16B..4096B */
    smp_barrier_sync(&g_boot_barrier, expected_harts);

    for (size_t c = 0; c < ARRAY_SIZE(s2_alloc_sizes); c++) {
        void *p = kmalloc(s2_alloc_sizes[c]);
        if (p == NULL) {
            kpanic("Stage 2: kmalloc warmup failed");
        }
        kfree(p);
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    if (hart == 0) {
        s2_slab_baseline = pmm_free_page_count();
        kalloc_get_stats(&s2_kstats_before);
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    for (uint32_t round = 0; round < STAGE2_SLAB_ROUNDS; round++) {
        uint8_t *ptrs[ARRAY_SIZE(s2_alloc_sizes)];

        for (size_t c = 0; c < ARRAY_SIZE(s2_alloc_sizes); c++) {
            size_t sz = s2_alloc_sizes[c];
            ptrs[c] = (uint8_t *)kmalloc(sz);
            if (ptrs[c] == NULL) {
                kpanic("Stage 2: kmalloc returned NULL under SMP stress");
            }
            uint8_t pat = (uint8_t)((hart * 53U + round * 7U + c) & 0xFFU);
            ptrs[c][0]          = pat;
            ptrs[c][sz / 2UL]   = (uint8_t)(pat ^ 0x55U);
            ptrs[c][sz - 1UL]   = (uint8_t)(pat ^ 0xAAU);
        }

        for (size_t c = 0; c < ARRAY_SIZE(s2_alloc_sizes); c++) {
            size_t sz   = s2_alloc_sizes[c];
            uint8_t pat = (uint8_t)((hart * 53U + round * 7U + c) & 0xFFU);
            if (ptrs[c][0] != pat ||
                ptrs[c][sz / 2UL] != (uint8_t)(pat ^ 0x55U) ||
                ptrs[c][sz - 1UL] != (uint8_t)(pat ^ 0xAAU)) {
                kpanic("Stage 2: kmalloc object memory corruption detected");
            }
            kfree(ptrs[c]);
        }
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    if (hart == 0) {
        uint64_t pmm_after_slab = pmm_free_page_count();
        struct kalloc_stats kstats_after;
        kalloc_get_stats(&kstats_after);

        if (pmm_after_slab < s2_slab_baseline) {
            kprintf("[FAIL] Stage 2 slab page leak: after=%lu baseline=%lu\n",
                    pmm_after_slab, s2_slab_baseline);
            kpanic("Stage 2: pages leaked during concurrent kmalloc/kfree stress");
        }
        if (kstats_after.active_objects != s2_kstats_before.active_objects) {
            kprintf("[FAIL] Stage 2 active_objects=%lu expected=%lu\n",
                    kstats_after.active_objects, s2_kstats_before.active_objects);
            kpanic("Stage 2: leaked active slab objects");
        }
        if (kstats_after.cpu_fast_hits == 0UL) {
            kpanic("Stage 2: per-CPU magazine cache reported 0 fast-path hits");
        }

        kprintf("[PASS] Stage 2: Buddy PMM & Per-CPU Slab Allocator stress verified "
                "(0 pages leaked, fast_hits=%lu, free_pages=%lu)\n",
                kstats_after.cpu_fast_hits, pmm_after_slab);
    }

    /* ---------------------------------------------------------------------
     * Stage 3: Sv39 Virtual Memory, CLINT Timers & Cross-Hart IPI Shootdowns
     * --------------------------------------------------------------------- */
    if ((r_satp() >> 60) != 8UL) {
        kpanic("Stage 3: Sv39 paging mode not active on hart");
    }

    if (hart == 0) {
        pte_t *kpte = vm_walk(kernel_pagetable, KERNBASE, false);
        if (kpte == NULL || (*kpte & PTE_V) == 0UL || PTE2PA(*kpte) != KERNBASE) {
            kpanic("Stage 3: Sv39 kernel_pagetable direct mapping walk failed");
        }
        s3_base_shootdowns = ipi_get_shootdown_count();
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);

    uint64_t start_ticks = mycpu()->local_ticks;
    intr_on();

    /* Ensure all harts have SIE=1 before issuing synchronous TLB shootdowns */
    smp_barrier_sync(&g_boot_barrier, expected_harts);

    uint64_t wait_spins = 0;
    while (mycpu()->local_ticks < start_ticks + 2UL) {
        cpu_relax();
        if (++wait_spins > BARRIER_SPIN_LIMIT) {
            kpanic("Stage 3: CLINT timer interrupt did not advance on hart");
        }
    }

    /* Bidirectional concurrent TLB shootdown stress across all online harts */
    uint32_t online_mask = sched_online_hart_mask();
    for (uint32_t i = 0; i < STAGE3_SHOOTDOWN_ITERS; i++) {
        uintptr_t flush_va = KERNBASE + ((uintptr_t)hart * 16UL + i) * PAGE_SIZE;
        if (hart == 0) {
            ipi_tlb_shootdown_all(flush_va, (i & 1U) == 0U);
        } else {
            ipi_tlb_shootdown_mask(online_mask, flush_va, false);
        }
    }

    /* Keep interrupts enabled across barrier so every hart services late IPIs */
    smp_barrier_sync(&g_boot_barrier, expected_harts);
    intr_off();
    smp_barrier_sync(&g_boot_barrier, expected_harts);

    if (hart == 0) {
        uint64_t shootdowns = ipi_get_shootdown_count() - s3_base_shootdowns;
        if (expected_harts > 1U && shootdowns == 0UL) {
            kpanic("Stage 3: ipi_get_shootdown_count() did not advance");
        }
        if (trap_get_ticks() == 0UL) {
            kpanic("Stage 3: global timer ticks did not advance");
        }
        kprintf("[PASS] Stage 3: Sv39 Paging, CLINT Timers & Cross-Hart IPI TLB Shootdowns "
                "verified (shootdowns=%lu, ticks=%lu)\n",
                shootdowns, trap_get_ticks());

        /* Spawn master kernel thread for Stages 4..6 inside the SMP scheduler */
        int master_tid = kthread_create(master_scheduler_test_thread, NULL, "test_master");
        if (master_tid < 0) {
            kpanic("test_all: failed to create master_scheduler_test_thread");
        }
    }

    smp_barrier_sync(&g_boot_barrier, expected_harts);
}
