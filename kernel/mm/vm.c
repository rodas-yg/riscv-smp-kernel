/*
 * kernel/mm/vm.c
 *
 * RISC-V Sv39 3-Level Page Table Virtual Memory Manager, Direct-Mapped Kernel
 * Address Space, Copy-on-Write (CoW) Fork & Page-Fault Promotion, and Safe
 * Kernel <-> User Memory Copy Primitives.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "pmm.h"
#include "ipi.h"
#include "vm.h"

#ifdef HOST_SMP_TEST
extern uintptr_t host_etext;
extern uintptr_t host_erodata;
#define VM_ETEXT_PA     ((uint64_t)host_etext)
#define VM_ERODATA_PA   ((uint64_t)host_erodata)
#else
extern char etext[];
extern char erodata[];
#define VM_ETEXT_PA     ((uint64_t)etext)
#define VM_ERODATA_PA   ((uint64_t)erodata)
#endif
extern char _trampoline[];

pagetable_t kernel_pagetable = NULL;

static struct spinlock cow_lock;
static uint64_t        cow_fault_count = 0ULL;

static void kvm_map(pagetable_t kpt, uint64_t va, uint64_t pa,
                    uint64_t sz, uint64_t perm)
{
    if (sz == 0UL) {
        return;
    }
    if (vm_mappages(kpt, va, sz, pa, perm) != 0) {
        kpanic("kvm_map: failed to map kernel region");
    }
}

void kvm_init(void)
{
    spin_init(&cow_lock, "vm_cow");
    __atomic_store_n(&cow_fault_count, 0ULL, __ATOMIC_RELAXED);

    pagetable_t kpt = (pagetable_t)pmm_alloc_page();
    if (kpt == NULL) {
        kpanic("kvm_init: out of memory allocating root page table");
    }

    /* MMIO device identity mappings */
    kvm_map(kpt, QEMU_TEST_FINISHER, QEMU_TEST_FINISHER, PAGE_SIZE, PTE_R | PTE_W);
    kvm_map(kpt, CLINT_BASE, CLINT_BASE, 0x10000UL, PTE_R | PTE_W);
    kvm_map(kpt, PLIC_BASE, PLIC_BASE, PLIC_SIZE, PTE_R | PTE_W);
    kvm_map(kpt, UART0_BASE, UART0_BASE, PAGE_SIZE, PTE_R | PTE_W);
    kvm_map(kpt, VIRTIO0_BASE, VIRTIO0_BASE, PAGE_SIZE, PTE_R | PTE_W);

    /* Kernel text (R+X), read-only data (R), and writable data + physical RAM (R+W) */
    kvm_map(kpt, KERNBASE, KERNBASE,
            VM_ETEXT_PA - KERNBASE, PTE_R | PTE_X);

    if (VM_ERODATA_PA > VM_ETEXT_PA) {
        kvm_map(kpt, VM_ETEXT_PA, VM_ETEXT_PA,
                VM_ERODATA_PA - VM_ETEXT_PA, PTE_R);
    }

    kvm_map(kpt, VM_ERODATA_PA, VM_ERODATA_PA,
            PHYSTOP - VM_ERODATA_PA, PTE_R | PTE_W);

    /* High shared user/supervisor trap trampoline page at top of Sv39 space */
    kvm_map(kpt, TRAMPOLINE, (uint64_t)_trampoline, PAGE_SIZE, PTE_R | PTE_X);

    kernel_pagetable = kpt;
}

void kvm_init_hart(void)
{
    sfence_vma();
    w_satp(MAKE_SATP(kernel_pagetable));
    sfence_vma();
}

pte_t *vm_walk(pagetable_t pt, uint64_t va, bool alloc)
{
    if (pt == NULL || va >= MAXVA) {
        return NULL;
    }

    for (int level = 2; level > 0; level--) {
        pte_t *pte = &pt[PX(level, va)];
        if ((*pte & PTE_V) != 0UL) {
            if ((*pte & (PTE_R | PTE_W | PTE_X)) != 0UL) {
                /* Unexpected superpage leaf at intermediate level */
                return NULL;
            }
            pt = (pagetable_t)PTE2PA(*pte);
        } else {
            if (!alloc) {
                return NULL;
            }
            pt = (pagetable_t)pmm_alloc_page();
            if (pt == NULL) {
                return NULL;
            }
            *pte = PA2PTE(pt) | PTE_V;
        }
    }

    return &pt[PX(0, va)];
}

uint64_t vm_walkaddr(pagetable_t pt, uint64_t va)
{
    if (va >= MAXVA) {
        return 0UL;
    }

    pte_t *pte = vm_walk(pt, va, false);
    if (pte == NULL) {
        return 0UL;
    }
    if ((*pte & PTE_V) == 0UL || (*pte & PTE_U) == 0UL) {
        return 0UL;
    }

    return PTE2PA(*pte);
}

int vm_mappages(pagetable_t pt, uint64_t va, uint64_t size,
                uint64_t pa, uint64_t perm)
{
    if (pt == NULL) {
        return -1;
    }
    if (size == 0UL) {
        return 0;
    }
    if (va >= MAXVA || size > (MAXVA - va)) {
        return -1;
    }

    uint64_t start_a = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t a       = start_a;
    uint64_t last    = ALIGN_DOWN(va + size - 1UL, PAGE_SIZE);
    uint64_t cur_pa  = ALIGN_DOWN(pa, PAGE_SIZE);

    for (;;) {
        pte_t *pte = vm_walk(pt, a, true);
        if (pte == NULL) {
            if (a > start_a) {
                uvm_unmap(pt, start_a, (a - start_a) / PAGE_SIZE, false);
            }
            return -1;
        }

        pte_t desired = PA2PTE(cur_pa) | perm | PTE_V;
        if ((*pte & PTE_V) != 0UL) {
            if (*pte != desired) {
                kpanic("vm_mappages: conflicting remap of valid PTE");
            }
        } else {
            *pte = desired;
        }

        if (a == last) {
            break;
        }
        a      += PAGE_SIZE;
        cur_pa += PAGE_SIZE;
    }

    return 0;
}

pagetable_t uvm_create(void)
{
    pagetable_t pt = (pagetable_t)pmm_alloc_page();
    if (pt == NULL) {
        return NULL;
    }

    if (vm_mappages(pt, TRAMPOLINE, PAGE_SIZE,
                    (uint64_t)_trampoline, PTE_R | PTE_X) < 0) {
        uvm_free(pt, 0UL);
        return NULL;
    }

    return pt;
}

void uvm_unmap(pagetable_t pt, uint64_t va, uint64_t npages, bool do_free)
{
    if (pt == NULL || npages == 0UL) {
        return;
    }
    if ((va & (PAGE_SIZE - 1UL)) != 0UL) {
        kpanic("uvm_unmap: virtual address not page-aligned");
    }

    for (uint64_t i = 0UL; i < npages; i++) {
        uint64_t a = va + i * PAGE_SIZE;
        if (a >= MAXVA) {
            break;
        }

        pte_t *pte = vm_walk(pt, a, false);
        if (pte == NULL || (*pte & PTE_V) == 0UL) {
            continue;
        }
        if ((*pte & (PTE_R | PTE_W | PTE_X)) == 0UL) {
            kpanic("uvm_unmap: encountered non-leaf PTE");
        }

        if (do_free) {
            uint64_t pa = PTE2PA(*pte);
            pmm_free_page((void *)pa);
        }
        *pte = 0UL;
    }
}

static void freewalk(pagetable_t pt)
{
    for (int i = 0; i < 512; i++) {
        pte_t pte = pt[i];
        if ((pte & PTE_V) != 0UL && (pte & (PTE_R | PTE_W | PTE_X)) == 0UL) {
            uint64_t child = PTE2PA(pte);
            freewalk((pagetable_t)child);
            pt[i] = 0UL;
        } else if ((pte & PTE_V) != 0UL) {
            kpanic("freewalk: leaf mapping still present in page table");
        }
    }
    pmm_free_page((void *)pt);
}

void uvm_free(pagetable_t pt, uint64_t sz)
{
    if (pt == NULL) {
        return;
    }

    if (sz > 0UL) {
        uint64_t npages = ALIGN_UP(sz, PAGE_SIZE) / PAGE_SIZE;
        uvm_unmap(pt, 0UL, npages, true);
    }

    /* Unmap non-owned supervisor/trap pages if still mapped */
    uvm_unmap(pt, TRAPFRAME, 1UL, false);
    uvm_unmap(pt, TRAMPOLINE, 1UL, false);

    freewalk(pt);
}

uint64_t uvm_alloc(pagetable_t pt, uint64_t oldsz, uint64_t newsz, uint64_t xperm)
{
    if (newsz < oldsz) {
        return oldsz;
    }
    if (newsz >= TRAPFRAME) {
        return 0UL;
    }

    uint64_t a_start = ALIGN_UP(oldsz, PAGE_SIZE);
    for (uint64_t a = a_start; a < newsz; a += PAGE_SIZE) {
        void *mem = pmm_alloc_page();
        if (mem == NULL) {
            uvm_dealloc(pt, a, oldsz);
            return 0UL;
        }
        if (vm_mappages(pt, a, PAGE_SIZE,
                        (uint64_t)mem, PTE_R | PTE_U | xperm) < 0) {
            pmm_free_page(mem);
            uvm_dealloc(pt, a, oldsz);
            return 0UL;
        }
    }

    return newsz;
}

uint64_t uvm_dealloc(pagetable_t pt, uint64_t oldsz, uint64_t newsz)
{
    if (newsz >= oldsz) {
        return oldsz;
    }

    uint64_t old_aligned = ALIGN_UP(oldsz, PAGE_SIZE);
    uint64_t new_aligned = ALIGN_UP(newsz, PAGE_SIZE);
    if (new_aligned < old_aligned) {
        uint64_t npages = (old_aligned - new_aligned) / PAGE_SIZE;
        uvm_unmap(pt, new_aligned, npages, true);
    }

    return newsz;
}

int uvm_copy_cow(pagetable_t old_pt, pagetable_t new_pt, uint64_t sz)
{
    if (old_pt == NULL || new_pt == NULL) {
        return -1;
    }

    uint64_t end = ALIGN_UP(sz, PAGE_SIZE);
    for (uint64_t va = 0UL; va < end; va += PAGE_SIZE) {
        pte_t *pte = vm_walk(old_pt, va, false);
        if (pte == NULL || (*pte & PTE_V) == 0UL) {
            continue;
        }

        uint64_t pa    = PTE2PA(*pte);
        uint64_t flags = PTE_FLAGS(*pte);

        if ((flags & PTE_W) != 0UL) {
            flags = (flags & ~PTE_W) | PTE_COW;
            *pte  = PA2PTE(pa) | flags;
        }

        pmm_page_ref_inc((void *)pa);
        if (vm_mappages(new_pt, va, PAGE_SIZE, pa, flags & ~PTE_V) < 0) {
            pmm_free_page((void *)pa);
            uvm_unmap(new_pt, 0UL, va / PAGE_SIZE, true);
            sfence_vma();
            ipi_tlb_shootdown_all(0UL, true);
            return -1;
        }
    }

    /* Flush stale writable TLB entries locally and across all online harts */
    sfence_vma();
    ipi_tlb_shootdown_all(0UL, true);
    return 0;
}

int uvm_handle_cow_fault(pagetable_t pt, uint64_t fault_va)
{
    if (pt == NULL || fault_va >= TRAPFRAME) {
        return -1;
    }

    uint64_t va = ALIGN_DOWN(fault_va, PAGE_SIZE);

    spin_lock(&cow_lock);

    pte_t *pte = vm_walk(pt, va, false);
    if (pte == NULL) {
        spin_unlock(&cow_lock);
        return -1;
    }

    pte_t entry = *pte;
    if ((entry & PTE_V) == 0UL ||
        (entry & PTE_U) == 0UL ||
        (entry & PTE_COW) == 0UL) {
        spin_unlock(&cow_lock);
        return -1;
    }

    uint64_t old_pa = PTE2PA(entry);
    uint64_t flags  = (PTE_FLAGS(entry) & ~PTE_COW) | PTE_W;
    uint32_t refs   = pmm_page_ref_get((void *)old_pa);

    if (refs == 0U) {
        spin_unlock(&cow_lock);
        kpanic("uvm_handle_cow_fault: zero refcnt on mapped CoW page");
    }

    if (refs == 1U) {
        /* Sole owner remaining: promote page to writable in-place */
        *pte = PA2PTE(old_pa) | flags;
        spin_unlock(&cow_lock);
    } else {
        void *new_page = pmm_alloc_page();
        if (new_page == NULL) {
            spin_unlock(&cow_lock);
            return -1;
        }

        memcpy(new_page, (const void *)old_pa, PAGE_SIZE);
        *pte = PA2PTE((uint64_t)new_page) | flags;
        pmm_free_page((void *)old_pa);
        spin_unlock(&cow_lock);
    }

    __atomic_fetch_add(&cow_fault_count, 1ULL, __ATOMIC_RELAXED);
    sfence_vma_addr(va);
    return 0;
}

int copyout(pagetable_t pt, uint64_t dstva, const void *src, uint64_t len)
{
    if (pt == NULL || (len > 0UL && src == NULL)) {
        return -1;
    }

    const uint8_t *src_bytes = (const uint8_t *)src;

    while (len > 0UL) {
        uint64_t va0 = ALIGN_DOWN(dstva, PAGE_SIZE);
        if (va0 >= TRAPFRAME) {
            return -1;
        }

        pte_t *pte = vm_walk(pt, va0, false);
        if (pte == NULL || (*pte & PTE_V) == 0UL || (*pte & PTE_U) == 0UL) {
            return -1;
        }

        if (((*pte & PTE_W) == 0UL) && ((*pte & PTE_COW) != 0UL)) {
            if (uvm_handle_cow_fault(pt, va0) < 0) {
                return -1;
            }
            pte = vm_walk(pt, va0, false);
            if (pte == NULL || (*pte & PTE_V) == 0UL || (*pte & PTE_U) == 0UL) {
                return -1;
            }
        }

        if ((*pte & PTE_W) == 0UL) {
            return -1;
        }

        uint64_t pa0 = PTE2PA(*pte);
        uint64_t n   = PAGE_SIZE - (dstva - va0);
        if (n > len) {
            n = len;
        }

        memmove((void *)(pa0 + (dstva - va0)), src_bytes, (size_t)n);

        len       -= n;
        src_bytes += n;
        dstva     += n;
    }

    return 0;
}

int copyin(pagetable_t pt, void *dst, uint64_t srcva, uint64_t len)
{
    if (pt == NULL || (len > 0UL && dst == NULL)) {
        return -1;
    }

    uint8_t *dst_bytes = (uint8_t *)dst;

    while (len > 0UL) {
        uint64_t va0 = ALIGN_DOWN(srcva, PAGE_SIZE);
        uint64_t pa0 = vm_walkaddr(pt, va0);
        if (pa0 == 0UL) {
            return -1;
        }

        uint64_t n = PAGE_SIZE - (srcva - va0);
        if (n > len) {
            n = len;
        }

        memmove(dst_bytes, (const void *)(pa0 + (srcva - va0)), (size_t)n);

        len       -= n;
        dst_bytes += n;
        srcva     += n;
    }

    return 0;
}

int copyinstr(pagetable_t pt, char *dst, uint64_t srcva, uint64_t max)
{
    if (pt == NULL || dst == NULL || max == 0UL) {
        return -1;
    }

    bool got_null = false;

    while (!got_null && max > 0UL) {
        uint64_t va0 = ALIGN_DOWN(srcva, PAGE_SIZE);
        uint64_t pa0 = vm_walkaddr(pt, va0);
        if (pa0 == 0UL) {
            return -1;
        }

        uint64_t n = PAGE_SIZE - (srcva - va0);
        if (n > max) {
            n = max;
        }

        const char *p = (const char *)(pa0 + (srcva - va0));
        while (n > 0UL) {
            if (*p == '\0') {
                *dst     = '\0';
                got_null = true;
                break;
            }
            *dst++ = *p++;
            n--;
            max--;
            srcva++;
        }
    }

    return got_null ? 0 : -1;
}

uint64_t vm_get_cow_fault_count(void)
{
    return __atomic_load_n(&cow_fault_count, __ATOMIC_ACQUIRE);
}
