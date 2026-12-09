#ifndef RISCV_SMP_KALLOC_H
#define RISCV_SMP_KALLOC_H

#include "types.h"

/*
 * Per-CPU Magazine & Size-Class Slab Kernel Object Allocator.
 *
 * Fast-path allocations (16 B .. 2048 B) are served directly from the calling
 * hart's local magazine cache with interrupts briefly disabled and ZERO global
 * spinlock contention. Oversized requests (> 2048 B) fall back to pmm_alloc_pages.
 */

#define KALLOC_MIN_SHIFT    4   /* 16 bytes   */
#define KALLOC_MAX_SHIFT    11  /* 2048 bytes */
#define KALLOC_NUM_CLASSES  (KALLOC_MAX_SHIFT - KALLOC_MIN_SHIFT + 1)

struct kalloc_stats {
    uint64_t cpu_fast_hits;
    uint64_t slab_refills;
    uint64_t active_objects;
};

void  kalloc_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void  kfree(void *ptr);

void  kalloc_get_stats(struct kalloc_stats *out);

struct kalloc_detailed_stats {
    uint64_t cpu_fast_hits;
    uint64_t slab_refills;
    uint64_t active_objects;
    uint64_t per_hart_hits[NCPU];
    uint64_t per_hart_refills[NCPU];
    uint32_t mag_counts[NCPU][KALLOC_NUM_CLASSES];
    uint64_t slab_free[KALLOC_NUM_CLASSES];
};

void  kalloc_get_detailed_stats(struct kalloc_detailed_stats *out);

#endif /* RISCV_SMP_KALLOC_H */
