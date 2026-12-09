/*
 * kernel/parallel/parallel.c
 *
 * Kernel Parallel Fork-Join & Work-Stealing Compute Engine.
 *
 * Splits data-parallel index ranges [0, total_items) into fine-grained chunks
 * distributed across cache-line-aligned per-worker double-ended deques. Each
 * worker thread drains its local deque head and dynamically steals chunks from
 * busy peers' deque tails until the entire range completes.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "sched.h"
#include "kalloc.h"
#include "parallel.h"

struct par_worker_deque {
    struct spinlock lock;
    uint32_t        head;
    uint32_t        tail;
} __attribute__((aligned(64)));

struct par_job;

struct par_worker_arg {
    struct par_job *job;
    uint32_t        worker_id;
};

struct par_job {
    par_range_fn_t          fn;
    void                   *arg;
    uint32_t                total_items;
    uint32_t                grain_size;
    uint32_t                num_chunks;
    uint32_t                num_workers;
    volatile uint32_t       completed_chunks;
    struct par_worker_deque deques[NCPU];
    struct par_worker_arg   worker_args[NCPU];
    int                     worker_tids[NCPU];
};

static struct spinlock fallback_job_lock;
static struct par_job  fallback_job;

void par_init(void)
{
    spin_init(&fallback_job_lock, "par_fallback");
}

static bool par_pop_local(struct par_worker_deque *dq, uint32_t *chunk_out)
{
    if (__atomic_load_n(&dq->head, __ATOMIC_RELAXED) >=
        __atomic_load_n(&dq->tail, __ATOMIC_RELAXED)) {
        return false;
    }

    bool ok = false;
    spin_lock(&dq->lock);
    if (dq->head < dq->tail) {
        *chunk_out = dq->head;
        __atomic_store_n(&dq->head, dq->head + 1U, __ATOMIC_RELEASE);
        ok = true;
    }
    spin_unlock(&dq->lock);
    return ok;
}

static bool par_steal_back(struct par_worker_deque *victim, uint32_t *chunk_out)
{
    if (__atomic_load_n(&victim->head, __ATOMIC_RELAXED) >=
        __atomic_load_n(&victim->tail, __ATOMIC_RELAXED)) {
        return false;
    }

    bool ok = false;
    spin_lock(&victim->lock);
    if (victim->head < victim->tail) {
        uint32_t new_tail = victim->tail - 1U;
        __atomic_store_n(&victim->tail, new_tail, __ATOMIC_RELEASE);
        *chunk_out = new_tail;
        ok = true;
    }
    spin_unlock(&victim->lock);
    return ok;
}

static void par_execute_chunk(struct par_job *job, uint32_t chunk_id)
{
    uint64_t start64 = (uint64_t)chunk_id * (uint64_t)job->grain_size;
    if (start64 >= (uint64_t)job->total_items) {
        return;
    }
    uint32_t start = (uint32_t)start64;
    uint64_t end64 = start64 + (uint64_t)job->grain_size;
    uint32_t end   = (end64 > (uint64_t)job->total_items)
                     ? job->total_items
                     : (uint32_t)end64;

    job->fn(start, end, job->arg);
    __atomic_fetch_add(&job->completed_chunks, 1U, __ATOMIC_ACQ_REL);
}

static void par_worker_execute(struct par_job *job, uint32_t wid)
{
    struct par_worker_deque *my_dq = &job->deques[wid];
    uint32_t chunk = 0;

    for (;;) {
        /* 1. Drain local deque from head */
        while (par_pop_local(my_dq, &chunk)) {
            par_execute_chunk(job, chunk);
        }

        if (__atomic_load_n(&job->completed_chunks, __ATOMIC_ACQUIRE) >= job->num_chunks) {
            break;
        }

        /* 2. Steal from peer workers' deque tails */
        bool stole = false;
        for (uint32_t off = 1; off < job->num_workers; off++) {
            uint32_t victim = (wid + off) % job->num_workers;
            if (par_steal_back(&job->deques[victim], &chunk)) {
                par_execute_chunk(job, chunk);
                stole = true;
                break;
            }
        }

        if (!stole) {
            /*
             * No work found across all deques. Check whether all chunks are
             * already claimed/completed; if no unclaimed chunks remain in any
             * deque, this worker's contribution is finished.
             */
            bool any_remaining = false;
            for (uint32_t w = 0; w < job->num_workers; w++) {
                if (__atomic_load_n(&job->deques[w].head, __ATOMIC_ACQUIRE) <
                    __atomic_load_n(&job->deques[w].tail, __ATOMIC_ACQUIRE)) {
                    any_remaining = true;
                    break;
                }
            }
            if (!any_remaining) {
                break;
            }
            cpu_relax();
        }
    }
}

static void par_kthread_entry(void *raw_arg)
{
    struct par_worker_arg *warg = (struct par_worker_arg *)raw_arg;
    par_worker_execute(warg->job, warg->worker_id);
}

void par_for(uint32_t total_items, uint32_t grain_size, par_range_fn_t fn, void *arg)
{
    if (total_items == 0U || fn == NULL) {
        return;
    }
    if (grain_size == 0U) {
        grain_size = 1U;
    }

    uint32_t num_chunks = (uint32_t)(((uint64_t)total_items + (uint64_t)grain_size - 1ULL) /
                                     (uint64_t)grain_size);

    /* Discover currently online harts, placing the calling hart at slot 0 */
    push_off();
    int caller_hart = cpuid();
    pop_off();

    uint32_t online_mask = sched_online_hart_mask();
    int harts[NCPU];
    uint32_t num_harts = 0;

    harts[num_harts++] = caller_hart;
    for (int h = 0; h < NCPU; h++) {
        if (h != caller_hart && (online_mask & (1U << (uint32_t)h)) != 0U) {
            harts[num_harts++] = h;
        }
    }

    if (num_harts <= 1U || num_chunks <= 1U) {
        for (uint32_t c = 0; c < num_chunks; c++) {
            uint32_t start = c * grain_size;
            uint64_t end64 = (uint64_t)start + (uint64_t)grain_size;
            uint32_t end   = (end64 > (uint64_t)total_items) ? total_items : (uint32_t)end64;
            fn(start, end, arg);
        }
        return;
    }

    uint32_t num_workers = (num_chunks < num_harts) ? num_chunks : num_harts;

    bool used_fallback = false;
    struct par_job *job = (struct par_job *)kzalloc(sizeof(struct par_job));
    if (job == NULL) {
        spin_lock(&fallback_job_lock);
        used_fallback = true;
        job = &fallback_job;
        memset(job, 0, sizeof(*job));
    }

    job->fn               = fn;
    job->arg              = arg;
    job->total_items      = total_items;
    job->grain_size       = grain_size;
    job->num_chunks       = num_chunks;
    job->num_workers      = num_workers;
    job->completed_chunks = 0U;

    /* Partition [0, num_chunks) across per-worker cache-aligned work deques */
    for (uint32_t w = 0; w < num_workers; w++) {
        uint32_t c_begin = (uint32_t)(((uint64_t)w * (uint64_t)num_chunks) /
                                      (uint64_t)num_workers);
        uint32_t c_end   = (uint32_t)(((uint64_t)(w + 1U) * (uint64_t)num_chunks) /
                                      (uint64_t)num_workers);
        spin_init(&job->deques[w].lock, "par_deque");
        job->deques[w].head            = c_begin;
        job->deques[w].tail            = c_end;
        job->worker_args[w].job        = job;
        job->worker_args[w].worker_id  = w;
        job->worker_tids[w]            = -1;
    }

    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    /* Spawn H - 1 worker kthreads seeded onto online peer harts */
    for (uint32_t w = 1; w < num_workers; w++) {
        job->worker_tids[w] = kthread_create_on(harts[w],
                                                par_kthread_entry,
                                                &job->worker_args[w],
                                                "par_worker");
    }

    /* Calling thread participates as Worker 0 (and steals if any spawn failed) */
    par_worker_execute(job, 0U);

    /* Join all spawned peer workers before tearing down job state */
    for (uint32_t w = 1; w < num_workers; w++) {
        if (job->worker_tids[w] > 0) {
            kthread_join(job->worker_tids[w], NULL);
        }
    }

    /* Ensure all chunks completed even if a worker exited early */
    while (__atomic_load_n(&job->completed_chunks, __ATOMIC_ACQUIRE) < num_chunks) {
        par_worker_execute(job, 0U);
    }

    if (used_fallback) {
        spin_unlock(&fallback_job_lock);
    } else {
        kfree(job);
    }
}

/* =========================================================================
 * SMP Matrix Multiplication Benchmark (1-Hart Sequential vs Multi-Hart SMP)
 * ========================================================================= */

struct matmul_ctx {
    const uint64_t *A;
    const uint64_t *B_T;
    uint64_t       *C;
    uint32_t        dim;
};

static void matmul_rows_worker(uint32_t row_start, uint32_t row_end, void *raw_arg)
{
    const struct matmul_ctx *ctx = (const struct matmul_ctx *)raw_arg;
    const uint32_t dim = ctx->dim;
    const uint64_t *A   = ctx->A;
    const uint64_t *B_T = ctx->B_T;
    uint64_t       *C   = ctx->C;

    for (uint32_t i = row_start; i < row_end; i++) {
        const uint64_t *a_row = &A[(size_t)i * (size_t)dim];
        uint64_t       *c_row = &C[(size_t)i * (size_t)dim];
        for (uint32_t j = 0; j < dim; j++) {
            const uint64_t *bt_row = &B_T[(size_t)j * (size_t)dim];
            uint64_t acc = 0ULL;
            for (uint32_t k = 0; k < dim; k++) {
                acc += a_row[k] * bt_row[k];
            }
            c_row[j] = acc;
        }
    }
}

void par_benchmark_matmul(uint32_t dim, struct par_matmul_result *res_out)
{
    if (res_out == NULL) {
        return;
    }

    memset(res_out, 0, sizeof(*res_out));
    if (dim == 0U) {
        res_out->verified = true;
        return;
    }

    size_t elems = (size_t)dim * (size_t)dim;
    size_t bytes = elems * sizeof(uint64_t);

    uint64_t *A     = (uint64_t *)kmalloc(bytes);
    uint64_t *B_T   = (uint64_t *)kmalloc(bytes);
    uint64_t *C_seq = (uint64_t *)kmalloc(bytes);
    uint64_t *C_par = (uint64_t *)kmalloc(bytes);

    if (A == NULL || B_T == NULL || C_seq == NULL || C_par == NULL) {
        if (C_par != NULL) {
            kfree(C_par);
        }
        if (C_seq != NULL) {
            kfree(C_seq);
        }
        if (B_T != NULL) {
            kfree(B_T);
        }
        if (A != NULL) {
            kfree(A);
        }
        res_out->verified = false;
        return;
    }

    /* Deterministically initialize A and transposed B_T (B_T[j, k] = B[k, j]) */
    for (uint32_t i = 0; i < dim; i++) {
        for (uint32_t k = 0; k < dim; k++) {
            uint64_t a_val = (((uint64_t)i * 1315423911ULL +
                               (uint64_t)k * 2654435761ULL + 17ULL) & 0xFFFFULL) + 1ULL;
            uint64_t b_val = (((uint64_t)k * 2246822519ULL +
                               (uint64_t)i * 3266489917ULL + 31ULL) & 0xFFFFULL) + 1ULL;
            A[(size_t)i * (size_t)dim + (size_t)k]   = a_val;
            B_T[(size_t)i * (size_t)dim + (size_t)k] = b_val;
        }
    }

    memset(C_seq, 0, bytes);
    memset(C_par, 0, bytes);

    /* 1. Single-hart sequential baseline */
    struct matmul_ctx seq_ctx = {
        .A   = A,
        .B_T = B_T,
        .C   = C_seq,
        .dim = dim,
    };

    __asm__ volatile("" : : : "memory");
    uint64_t seq_t0 = r_time();
    uint64_t seq_c0 = r_cycle();
    matmul_rows_worker(0U, dim, &seq_ctx);
    __asm__ volatile("" : : "r"(C_seq) : "memory");
    uint64_t seq_c1 = r_cycle();
    uint64_t seq_t1 = r_time();

    /* 2. Multi-hart parallel work-stealing execution */
    struct matmul_ctx par_ctx = {
        .A   = A,
        .B_T = B_T,
        .C   = C_par,
        .dim = dim,
    };
    uint32_t grain = (dim >= 8U) ? 2U : 1U;

    __asm__ volatile("" : : : "memory");
    uint64_t par_t0 = r_time();
    uint64_t par_c0 = r_cycle();
    par_for(dim, grain, matmul_rows_worker, &par_ctx);
    __asm__ volatile("" : : "r"(C_par) : "memory");
    uint64_t par_c1 = r_cycle();
    uint64_t par_t1 = r_time();

    /* 3. Cell-by-cell verification & deterministic checksum */
    bool verified = true;
    uint64_t checksum = 0ULL;
    for (size_t idx = 0; idx < elems; idx++) {
        if (C_par[idx] != C_seq[idx]) {
            verified = false;
        }
        checksum += C_par[idx];
    }

    res_out->seq_cycles     = (seq_c1 > seq_c0) ? (seq_c1 - seq_c0) : 1ULL;
    res_out->par_cycles     = (par_c1 > par_c0) ? (par_c1 - par_c0) : 1ULL;
    res_out->seq_time_ticks = (seq_t1 >= seq_t0) ? (seq_t1 - seq_t0) : 0ULL;
    res_out->par_time_ticks = (par_t1 >= par_t0) ? (par_t1 - par_t0) : 0ULL;
    res_out->checksum       = checksum;
    res_out->verified       = verified;

    kfree(C_par);
    kfree(C_seq);
    kfree(B_T);
    kfree(A);
}
