/*
 * kernel/mm/pmm.c
 *
 * Binary Buddy Physical Memory Manager (Orders 0..PMM_MAX_ORDER, 4 KiB..4 MiB)
 * with atomic per-page reference counting for Copy-on-Write (CoW) fork().
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "pmm.h"

#ifdef HOST_SMP_TEST
extern uintptr_t host_kernel_end;
#define PMM_KERNEL_END_PA       host_kernel_end
#else
extern char __kernel_end[];
#define PMM_KERNEL_END_PA       ((uintptr_t)__kernel_end)
#endif

#define PMM_TOTAL_DRAM_PAGES    ((uint32_t)(DRAM_SIZE / PAGE_SIZE))

struct page_meta {
    int32_t  prev;
    int32_t  next;
    uint32_t refcnt;
    uint8_t  is_free;
    uint8_t  order;
    uint16_t reserved;
};

static struct page_meta pages[PMM_TOTAL_DRAM_PAGES];
static int32_t          free_head[PMM_MAX_ORDER + 1];
static uint64_t         free_block_count[PMM_MAX_ORDER + 1];

static struct spinlock  pmm_lock;
static uintptr_t        first_managed_pa;
static uint32_t         first_managed_page;
static uint64_t         managed_total_pages;
static uint64_t         current_free_pages;

static inline uint32_t pa_to_page_idx(const void *pa)
{
    uintptr_t addr = (uintptr_t)pa;
    if (addr < first_managed_pa || addr >= PHYSTOP) {
        kpanic("pmm: physical address outside managed DRAM range");
    }
    return (uint32_t)((addr - KERNBASE) / PAGE_SIZE);
}

static inline void *page_idx_to_pa(uint32_t idx)
{
    return (void *)(KERNBASE + ((uintptr_t)idx * PAGE_SIZE));
}

static void list_push(uint32_t order, uint32_t idx)
{
    pages[idx].is_free = 1U;
    pages[idx].order   = (uint8_t)order;
    pages[idx].prev    = -1;
    pages[idx].next    = free_head[order];

    if (free_head[order] >= 0) {
        pages[free_head[order]].prev = (int32_t)idx;
    }
    free_head[order] = (int32_t)idx;
    free_block_count[order]++;
}

static void list_remove(uint32_t order, uint32_t idx)
{
    int32_t prev = pages[idx].prev;
    int32_t next = pages[idx].next;

    if (prev >= 0) {
        pages[prev].next = next;
    } else {
        free_head[order] = next;
    }

    if (next >= 0) {
        pages[next].prev = prev;
    }

    pages[idx].prev    = -1;
    pages[idx].next    = -1;
    pages[idx].is_free = 0U;
    free_block_count[order]--;
}

static int32_t list_pop(uint32_t order)
{
    int32_t idx = free_head[order];
    if (idx < 0) {
        return -1;
    }
    list_remove(order, (uint32_t)idx);
    return idx;
}

void pmm_init(void)
{
    spin_init(&pmm_lock, "pmm_buddy");

    for (uint32_t o = 0; o <= PMM_MAX_ORDER; o++) {
        free_head[o]        = -1;
        free_block_count[o] = 0ULL;
    }

    for (uint32_t i = 0; i < PMM_TOTAL_DRAM_PAGES; i++) {
        pages[i].prev     = -1;
        pages[i].next     = -1;
        pages[i].refcnt   = 0U;
        pages[i].is_free  = 0U;
        pages[i].order    = 0U;
        pages[i].reserved = 0U;
    }

    first_managed_pa = ALIGN_UP(PMM_KERNEL_END_PA, PAGE_SIZE);
    if (first_managed_pa < KERNBASE || first_managed_pa >= PHYSTOP) {
        kpanic("pmm_init: invalid __kernel_end physical boundary");
    }

    first_managed_page  = (uint32_t)((first_managed_pa - KERNBASE) / PAGE_SIZE);
    managed_total_pages = (uint64_t)(PMM_TOTAL_DRAM_PAGES - first_managed_page);
    current_free_pages  = 0ULL;

    /*
     * Populate the buddy pool with maximally coalesced, naturally aligned
     * power-of-two blocks spanning [first_managed_page, PMM_TOTAL_DRAM_PAGES).
     * Inserting from top down places lower physical addresses near list heads.
     */
    uint32_t end_idx = PMM_TOTAL_DRAM_PAGES;
    while (end_idx > first_managed_page) {
        uint32_t best_order = 0U;
        for (uint32_t o = PMM_MAX_ORDER; o > 0U; o--) {
            uint32_t blk_pages = 1U << o;
            if (end_idx >= blk_pages &&
                (end_idx - blk_pages) >= first_managed_page &&
                (((end_idx - blk_pages) & (blk_pages - 1U)) == 0U)) {
                best_order = o;
                break;
            }
        }
        uint32_t blk_pages = 1U << best_order;
        end_idx -= blk_pages;
        list_push(best_order, end_idx);
        current_free_pages += (uint64_t)blk_pages;
    }
}

void *pmm_alloc_pages(uint32_t order)
{
    if (order > PMM_MAX_ORDER) {
        return NULL;
    }

    spin_lock(&pmm_lock);

    uint32_t cur_order = order;
    while (cur_order <= PMM_MAX_ORDER && free_head[cur_order] < 0) {
        cur_order++;
    }

    if (cur_order > PMM_MAX_ORDER) {
        spin_unlock(&pmm_lock);
        return NULL;
    }

    int32_t popped = list_pop(cur_order);
    if (popped < 0) {
        spin_unlock(&pmm_lock);
        return NULL;
    }

    uint32_t idx = (uint32_t)popped;
    while (cur_order > order) {
        cur_order--;
        uint32_t right_buddy = idx + (1U << cur_order);
        list_push(cur_order, right_buddy);
    }

    uint32_t npages = 1U << order;
    for (uint32_t i = 0; i < npages; i++) {
        __atomic_store_n(&pages[idx + i].refcnt, 1U, __ATOMIC_RELEASE);
    }

    __atomic_store_n(&current_free_pages,
                     current_free_pages - (uint64_t)npages,
                     __ATOMIC_RELEASE);

    spin_unlock(&pmm_lock);

    void *pa = page_idx_to_pa(idx);
    memset(pa, 0, (size_t)PAGE_SIZE << order);
    return pa;
}

void pmm_free_pages(void *pa, uint32_t order)
{
    if (pa == NULL) {
        return;
    }

    uintptr_t addr = (uintptr_t)pa;
    if (order > PMM_MAX_ORDER ||
        (addr & (PAGE_SIZE - 1UL)) != 0UL ||
        addr < first_managed_pa ||
        addr > PHYSTOP ||
        ((uintptr_t)PAGE_SIZE << order) > (PHYSTOP - addr)) {
        kpanic("pmm_free_pages: invalid physical address or order");
    }

    uint32_t idx = (uint32_t)((addr - KERNBASE) / PAGE_SIZE);
    if ((idx & ((1U << order) - 1U)) != 0U) {
        kpanic("pmm_free_pages: block address not aligned to order");
    }

    if (order == 0U) {
        uint32_t old_ref = __atomic_fetch_sub(&pages[idx].refcnt, 1U, __ATOMIC_ACQ_REL);
        if (old_ref == 0U) {
            kpanic("pmm_free_pages: double free detected (refcnt == 0)");
        }
        if (old_ref > 1U) {
            return;
        }
    } else {
        uint32_t npages = 1U << order;
        for (uint32_t i = 0; i < npages; i++) {
            __atomic_store_n(&pages[idx + i].refcnt, 0U, __ATOMIC_RELEASE);
        }
    }

    spin_lock(&pmm_lock);

    if (pages[idx].is_free != 0U) {
        spin_unlock(&pmm_lock);
        kpanic("pmm_free_pages: block already on free list");
    }

    uint32_t cur_idx   = idx;
    uint32_t cur_order = order;

    while (cur_order < PMM_MAX_ORDER) {
        uint32_t buddy_idx = cur_idx ^ (1U << cur_order);
        if (buddy_idx < first_managed_page ||
            buddy_idx + (1U << cur_order) > PMM_TOTAL_DRAM_PAGES) {
            break;
        }
        if (pages[buddy_idx].is_free == 0U ||
            pages[buddy_idx].order != (uint8_t)cur_order) {
            break;
        }

        list_remove(cur_order, buddy_idx);
        if (buddy_idx < cur_idx) {
            cur_idx = buddy_idx;
        }
        cur_order++;
    }

    list_push(cur_order, cur_idx);
    __atomic_store_n(&current_free_pages,
                     current_free_pages + (1ULL << order),
                     __ATOMIC_RELEASE);

    spin_unlock(&pmm_lock);
}

void *pmm_alloc_page(void)
{
    return pmm_alloc_pages(0U);
}

void pmm_free_page(void *pa)
{
    pmm_free_pages(pa, 0U);
}

uint32_t pmm_page_ref_inc(void *pa)
{
    uint32_t idx = pa_to_page_idx(pa);
    return __atomic_add_fetch(&pages[idx].refcnt, 1U, __ATOMIC_ACQ_REL);
}

uint32_t pmm_page_ref_dec(void *pa)
{
    uint32_t idx = pa_to_page_idx(pa);
    uint32_t old = __atomic_fetch_sub(&pages[idx].refcnt, 1U, __ATOMIC_ACQ_REL);
    if (old == 0U) {
        kpanic("pmm_page_ref_dec: reference count underflow");
    }
    return old - 1U;
}

uint32_t pmm_page_ref_get(void *pa)
{
    uint32_t idx = pa_to_page_idx(pa);
    return __atomic_load_n(&pages[idx].refcnt, __ATOMIC_ACQUIRE);
}

void pmm_get_stats(struct pmm_stats *out)
{
    if (out == NULL) {
        return;
    }

    spin_lock(&pmm_lock);
    out->total_pages = managed_total_pages;
    out->free_pages  = current_free_pages;
    for (uint32_t o = 0; o <= PMM_MAX_ORDER; o++) {
        out->order_free_blocks[o] = free_block_count[o];
    }
    spin_unlock(&pmm_lock);
}

uint64_t pmm_free_page_count(void)
{
    return __atomic_load_n(&current_free_pages, __ATOMIC_ACQUIRE);
}
