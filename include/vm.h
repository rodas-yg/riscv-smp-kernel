#ifndef RISCV_SMP_VM_H
#define RISCV_SMP_VM_H

#include "types.h"
#include "riscv.h"

extern pagetable_t kernel_pagetable;

/* Kernel Sv39 direct-mapped page table initialization */
void        kvm_init(void);
void        kvm_init_hart(void);

/* Core Sv39 page table walk and mapping operations */
pte_t      *vm_walk(pagetable_t pt, uint64_t va, bool alloc);
uint64_t    vm_walkaddr(pagetable_t pt, uint64_t va);
int         vm_mappages(pagetable_t pt, uint64_t va, uint64_t size, uint64_t pa, uint64_t perm);

/* User address space management & Copy-on-Write (CoW) fork support */
pagetable_t uvm_create(void);
void        uvm_unmap(pagetable_t pt, uint64_t va, uint64_t npages, bool do_free);
void        uvm_free(pagetable_t pt, uint64_t sz);
uint64_t    uvm_alloc(pagetable_t pt, uint64_t oldsz, uint64_t newsz, uint64_t xperm);
uint64_t    uvm_dealloc(pagetable_t pt, uint64_t oldsz, uint64_t newsz);
int         uvm_copy_cow(pagetable_t old_pt, pagetable_t new_pt, uint64_t sz);
int         uvm_handle_cow_fault(pagetable_t pt, uint64_t fault_va);

/* Safe kernel <-> user data transfer helpers (CoW-aware on copyout) */
int         copyout(pagetable_t pt, uint64_t dstva, const void *src, uint64_t len);
int         copyin(pagetable_t pt, void *dst, uint64_t srcva, uint64_t len);
int         copyinstr(pagetable_t pt, char *dst, uint64_t srcva, uint64_t max);

uint64_t    vm_get_cow_fault_count(void);

#endif /* RISCV_SMP_VM_H */
