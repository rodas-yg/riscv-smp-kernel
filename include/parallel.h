#ifndef RISCV_SMP_PARALLEL_H
#define RISCV_SMP_PARALLEL_H

#include "types.h"

/*
 * Kernel Parallel Fork-Join & Work-Stealing Compute Engine.
 *
 * Splits data-parallel index ranges [0, count) into fine-grained tasks across
 * per-hart Chase-Lev / atomic work-stealing queues so all online RISC-V harts
 * cooperate with dynamic load balancing.
 */

typedef void (*par_range_fn_t)(uint32_t start, uint32_t end, void *arg);

struct par_matmul_result {
    uint64_t seq_cycles;
    uint64_t par_cycles;
    uint64_t seq_time_ticks;
    uint64_t par_time_ticks;
    uint64_t checksum;
    bool     verified;
};

void par_init(void);

/* Execute fn(chunk_start, chunk_end, arg) across [0, total_items) in parallel */
void par_for(uint32_t total_items, uint32_t grain_size, par_range_fn_t fn, void *arg);

/* Parallel N x N integer matrix multiplication benchmark (1-hart vs SMP) */
void par_benchmark_matmul(uint32_t dim, struct par_matmul_result *res_out);

#endif /* RISCV_SMP_PARALLEL_H */
