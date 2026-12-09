#ifndef RISCV_SMP_PMM_H
#define RISCV_SMP_PMM_H

#include "types.h"

/*
 * Binary Buddy Physical Memory Allocator (Orders 0..PMM_MAX_ORDER).
 *
 * Order 0 = 4 KiB (1 page), Order 10 = 4 MiB (1024 contiguous pages).
 * Tracks per-page atomic reference counts to support Copy-on-Write (CoW) fork().
 */
#define PMM_MAX_ORDER   10

struct pmm_stats {
    uint64_t total_pages;
    uint64_t free_pages;
    uint64_t order_free_blocks[PMM_MAX_ORDER + 1];
};

void  pmm_init(void);

/* Allocate/free 2^order contiguous 4 KiB physical pages (zeroed on alloc) */
void *pmm_alloc_pages(uint32_t order);
void  pmm_free_pages(void *pa, uint32_t order);

/* Single 4 KiB page convenience wrappers */
void *pmm_alloc_page(void);
void  pmm_free_page(void *pa);

/* Atomic page reference counting for Copy-on-Write (CoW) shared mappings */
uint32_t pmm_page_ref_inc(void *pa);
uint32_t pmm_page_ref_dec(void *pa);
uint32_t pmm_page_ref_get(void *pa);

void     pmm_get_stats(struct pmm_stats *out);
uint64_t pmm_free_page_count(void);

#endif /* RISCV_SMP_PMM_H */
