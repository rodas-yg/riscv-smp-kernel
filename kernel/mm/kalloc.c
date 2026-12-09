/*
 * kernel/mm/kalloc.c
 *
 * Per-CPU Magazine & Size-Class Slab Kernel Object Allocator (16 B..2048 B)
 * with buddy allocator fallback for oversized requests (> 2048 B).
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "pmm.h"
#include "kalloc.h"
#include "sched.h"

#define KALLOC_HDR_SIZE     64UL
#define KALLOC_MAX_SLAB_SZ  (1UL << KALLOC_MAX_SHIFT)   /* 2048 bytes */

#define KALLOC_SLAB_MAGIC   0x51ABCAFEU
#define KALLOC_BIG_MAGIC    0xB16B10CCU

#define MAG_CAPACITY        32U
#define MAG_BATCH           16U

struct kalloc_page_hdr {
    uint32_t magic;
    uint32_t class_or_order;
    uint64_t reserved[7];
};

_Static_assert(sizeof(struct kalloc_page_hdr) == KALLOC_HDR_SIZE,
               "kalloc_page_hdr must be 64 bytes for cache-line alignment");

struct free_node {
    struct free_node *next;
};

struct kalloc_magazine {
    void    *objs[MAG_CAPACITY];
    uint32_t count;
};

struct kalloc_cpu_cache {
    struct kalloc_magazine mags[KALLOC_NUM_CLASSES];
    uint64_t               fast_hits;
    uint64_t               refills;
    int64_t                active_delta;
} __attribute__((aligned(64)));

struct slab_class {
    struct spinlock   lock;
    struct free_node *free_list;
    uint64_t          free_count;
} __attribute__((aligned(64)));

static const char *const class_lock_names[KALLOC_NUM_CLASSES] = {
    "kalloc_16",
    "kalloc_32",
    "kalloc_64",
    "kalloc_128",
    "kalloc_256",
    "kalloc_512",
    "kalloc_1024",
    "kalloc_2048",
};

static struct slab_class       slab_classes[KALLOC_NUM_CLASSES];
static struct kalloc_cpu_cache cpu_caches[NCPU];

static inline uint32_t size_to_class(size_t size)
{
    uint32_t cls = 0U;
    size_t   cur = 1UL << KALLOC_MIN_SHIFT;
    while (cur < size) {
        cur <<= 1;
        cls++;
    }
    return cls;
}

static inline size_t class_to_size(uint32_t cls)
{
    return 1UL << (cls + KALLOC_MIN_SHIFT);
}

void kalloc_init(void)
{
    for (uint32_t c = 0; c < KALLOC_NUM_CLASSES; c++) {
        spin_init(&slab_classes[c].lock, class_lock_names[c]);
        slab_classes[c].free_list  = NULL;
        slab_classes[c].free_count = 0ULL;
    }

    for (int h = 0; h < NCPU; h++) {
        cpu_caches[h].fast_hits    = 0ULL;
        cpu_caches[h].refills      = 0ULL;
        cpu_caches[h].active_delta = 0LL;
        for (uint32_t c = 0; c < KALLOC_NUM_CLASSES; c++) {
            cpu_caches[h].mags[c].count = 0U;
            for (uint32_t i = 0; i < MAG_CAPACITY; i++) {
                cpu_caches[h].mags[c].objs[i] = NULL;
            }
        }
    }
}

static void *kmalloc_oversized(size_t size)
{
    size_t max_block = (size_t)PAGE_SIZE << PMM_MAX_ORDER;
    if (size > max_block - KALLOC_HDR_SIZE) {
        return NULL;
    }

    size_t   needed = size + KALLOC_HDR_SIZE;
    uint32_t order  = 0U;
    while (((size_t)PAGE_SIZE << order) < needed) {
        order++;
    }

    if (order > PMM_MAX_ORDER) {
        return NULL;
    }

    void *page = pmm_alloc_pages(order);
    if (page == NULL) {
        return NULL;
    }

    struct kalloc_page_hdr *hdr = (struct kalloc_page_hdr *)page;
    hdr->magic          = KALLOC_BIG_MAGIC;
    hdr->class_or_order = order;

    push_off();
    struct kalloc_cpu_cache *cc = &cpu_caches[cpuid()];
    __atomic_store_n(&cc->active_delta, cc->active_delta + 1LL, __ATOMIC_RELAXED);
    pop_off();

    return (void *)((uint8_t *)page + KALLOC_HDR_SIZE);
}

static void *kmalloc_refill(uint32_t cls)
{
    struct slab_class *sc = &slab_classes[cls];

    /* Attempt batch refill from the shared per-class slab free list first */
    spin_lock(&sc->lock);
    if (sc->free_list != NULL) {
        struct free_node *first = sc->free_list;
        sc->free_list = first->next;
        sc->free_count--;

        struct kalloc_cpu_cache *cc  = &cpu_caches[cpuid()];
        struct kalloc_magazine  *mag = &cc->mags[cls];

        uint32_t loaded = 0U;
        while (sc->free_list != NULL &&
               mag->count < MAG_CAPACITY &&
               loaded < (MAG_BATCH - 1U)) {
            struct free_node *node = sc->free_list;
            sc->free_list = node->next;
            sc->free_count--;
            mag->objs[mag->count++] = (void *)node;
            loaded++;
        }

        __atomic_store_n(&cc->refills, cc->refills + 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&cc->active_delta, cc->active_delta + 1LL, __ATOMIC_RELAXED);
        spin_unlock(&sc->lock);
        return (void *)first;
    }
    spin_unlock(&sc->lock);

    /* Shared free list empty: allocate and carve a fresh 4 KiB slab page */
    void *page = pmm_alloc_page();
    if (page == NULL) {
        return NULL;
    }

    struct kalloc_page_hdr *hdr = (struct kalloc_page_hdr *)page;
    hdr->magic          = KALLOC_SLAB_MAGIC;
    hdr->class_or_order = cls;

    size_t   obj_sz = class_to_size(cls);
    size_t   n_objs = (PAGE_SIZE - KALLOC_HDR_SIZE) / obj_sz;
    uint8_t *base   = (uint8_t *)page + KALLOC_HDR_SIZE;

    /* Reserve object 0 for the immediate caller */
    void *ret_obj = (void *)base;

    struct free_node *rem_head = NULL;
    struct free_node *rem_tail = NULL;
    size_t            rem_cnt  = 0UL;

    for (size_t i = 1; i < n_objs; i++) {
        struct free_node *node = (struct free_node *)(base + i * obj_sz);
        node->next = NULL;
        if (rem_tail != NULL) {
            rem_tail->next = node;
        } else {
            rem_head = node;
        }
        rem_tail = node;
        rem_cnt++;
    }

    spin_lock(&sc->lock);
    struct kalloc_cpu_cache *cc  = &cpu_caches[cpuid()];
    struct kalloc_magazine  *mag = &cc->mags[cls];

    uint32_t loaded = 0U;
    while (rem_head != NULL &&
           mag->count < MAG_CAPACITY &&
           loaded < (MAG_BATCH - 1U)) {
        struct free_node *node = rem_head;
        rem_head = node->next;
        rem_cnt--;
        mag->objs[mag->count++] = (void *)node;
        loaded++;
    }

    if (rem_head != NULL) {
        rem_tail->next = sc->free_list;
        sc->free_list  = rem_head;
        sc->free_count += (uint64_t)rem_cnt;
    }

    __atomic_store_n(&cc->refills, cc->refills + 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&cc->active_delta, cc->active_delta + 1LL, __ATOMIC_RELAXED);
    spin_unlock(&sc->lock);

    return ret_obj;
}

void *kmalloc(size_t size)
{
    if (size == 0UL) {
        return NULL;
    }

    if (size > KALLOC_MAX_SLAB_SZ) {
        return kmalloc_oversized(size);
    }

    uint32_t cls = size_to_class(size);

    /* Per-CPU fast path: O(1) pop with zero spinlock acquisition */
    push_off();
    struct kalloc_cpu_cache *cc  = &cpu_caches[cpuid()];
    struct kalloc_magazine  *mag = &cc->mags[cls];
    if (mag->count > 0U) {
        void *obj = mag->objs[--mag->count];
        __atomic_store_n(&cc->fast_hits, cc->fast_hits + 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&cc->active_delta, cc->active_delta + 1LL, __ATOMIC_RELAXED);
        pop_off();
        return obj;
    }
    pop_off();

    return kmalloc_refill(cls);
}

void *kzalloc(size_t size)
{
    void *ptr = kmalloc(size);
    if (ptr != NULL) {
        memset(ptr, 0, size);
    }
    return ptr;
}

void kfree(void *ptr)
{
    if (ptr == NULL) {
        return;
    }

    uintptr_t addr      = (uintptr_t)ptr;
    uintptr_t page_addr = ALIGN_DOWN(addr, PAGE_SIZE);
    if (page_addr < KERNBASE || page_addr >= PHYSTOP) {
        kpanic("kfree: pointer outside physical DRAM");
    }

    struct kalloc_page_hdr *hdr = (struct kalloc_page_hdr *)page_addr;

    if (hdr->magic == KALLOC_SLAB_MAGIC) {
        uint32_t cls = hdr->class_or_order;
        if (cls >= KALLOC_NUM_CLASSES) {
            kpanic("kfree: corrupted slab size class");
        }

        size_t obj_sz = class_to_size(cls);
        if (addr < page_addr + KALLOC_HDR_SIZE ||
            ((addr - (page_addr + KALLOC_HDR_SIZE)) & (obj_sz - 1UL)) != 0UL) {
            kpanic("kfree: misaligned slab object pointer");
        }

        push_off();
        struct kalloc_cpu_cache *cc  = &cpu_caches[cpuid()];
        struct kalloc_magazine  *mag = &cc->mags[cls];

        if (mag->count < MAG_CAPACITY) {
            mag->objs[mag->count++] = ptr;
            __atomic_store_n(&cc->active_delta, cc->active_delta - 1LL, __ATOMIC_RELAXED);
            pop_off();
            return;
        }

        /* Magazine full: drain half (MAG_BATCH) to a private chain, then cache ptr */
        struct free_node *flush_head = NULL;
        struct free_node *flush_tail = NULL;
        for (uint32_t i = 0; i < MAG_BATCH; i++) {
            struct free_node *node = (struct free_node *)mag->objs[--mag->count];
            node->next = flush_head;
            if (flush_tail == NULL) {
                flush_tail = node;
            }
            flush_head = node;
        }
        mag->objs[mag->count++] = ptr;
        __atomic_store_n(&cc->active_delta, cc->active_delta - 1LL, __ATOMIC_RELAXED);
        pop_off();

        struct slab_class *sc = &slab_classes[cls];
        spin_lock(&sc->lock);
        flush_tail->next = sc->free_list;
        sc->free_list    = flush_head;
        sc->free_count  += MAG_BATCH;
        spin_unlock(&sc->lock);
        return;
    }

    if (hdr->magic == KALLOC_BIG_MAGIC) {
        uint32_t order = hdr->class_or_order;
        if (order > PMM_MAX_ORDER || addr != page_addr + KALLOC_HDR_SIZE) {
            kpanic("kfree: invalid oversized block pointer");
        }

        hdr->magic = 0U;

        push_off();
        struct kalloc_cpu_cache *cc = &cpu_caches[cpuid()];
        __atomic_store_n(&cc->active_delta, cc->active_delta - 1LL, __ATOMIC_RELAXED);
        pop_off();

        pmm_free_pages((void *)page_addr, order);
        return;
    }

    kpanic("kfree: unrecognized or double-freed allocation magic");
}

void kalloc_get_stats(struct kalloc_stats *out)
{
    if (out == NULL) {
        return;
    }

    uint64_t hits    = 0ULL;
    uint64_t refills = 0ULL;
    int64_t  active  = 0LL;

    for (int h = 0; h < NCPU; h++) {
        hits    += __atomic_load_n(&cpu_caches[h].fast_hits, __ATOMIC_RELAXED);
        refills += __atomic_load_n(&cpu_caches[h].refills, __ATOMIC_RELAXED);
        active  += __atomic_load_n(&cpu_caches[h].active_delta, __ATOMIC_RELAXED);
    }

    out->cpu_fast_hits  = hits;
    out->slab_refills   = refills;
    out->active_objects = (active > 0LL) ? (uint64_t)active : 0ULL;
}

void kalloc_get_detailed_stats(struct kalloc_detailed_stats *out)
{
    if (out == NULL) {
        return;
    }

    uint64_t hits    = 0ULL;
    uint64_t refills = 0ULL;
    int64_t  active  = 0LL;

    for (int h = 0; h < NCPU; h++) {
        uint64_t hh = __atomic_load_n(&cpu_caches[h].fast_hits, __ATOMIC_RELAXED);
        uint64_t hr = __atomic_load_n(&cpu_caches[h].refills, __ATOMIC_RELAXED);
        int64_t  ha = __atomic_load_n(&cpu_caches[h].active_delta, __ATOMIC_RELAXED);

        out->per_hart_hits[h]    = hh;
        out->per_hart_refills[h] = hr;
        hits    += hh;
        refills += hr;
        active  += ha;

        for (uint32_t c = 0; c < KALLOC_NUM_CLASSES; c++) {
            out->mag_counts[h][c] = __atomic_load_n(&cpu_caches[h].mags[c].count, __ATOMIC_RELAXED);
        }
    }

    for (uint32_t c = 0; c < KALLOC_NUM_CLASSES; c++) {
        out->slab_free[c] = __atomic_load_n(&slab_classes[c].free_count, __ATOMIC_RELAXED);
    }

    out->cpu_fast_hits  = hits;
    out->slab_refills   = refills;
    out->active_objects = (active > 0LL) ? (uint64_t)active : 0ULL;
}
