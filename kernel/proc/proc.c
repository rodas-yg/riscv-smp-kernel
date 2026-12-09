/*
 * kernel/proc/proc.c
 *
 * User-mode process lifecycle management: initial user image creation,
 * Copy-on-Write fork(), zombie exit & reparenting, user/kernel wait(), and
 * dynamic heap growth/shrinkage via sbrk().
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "pmm.h"
#include "vm.h"
#include "trap.h"
#include "sched.h"
#include "proc.h"

extern char trampoline[];

/*
 * Records whether uvm_create() maps TRAMPOLINE internally (1) or leaves it
 * unmapped (0), ensuring balanced mapping/unmapping across uvm_create/uvm_free.
 */
static volatile int uvm_manages_trampoline = -1;

static bool proc_setup_special_mappings(pagetable_t pt, struct user_trapframe *tf)
{
    pte_t *tramp_pte = vm_walk(pt, TRAMPOLINE, false);
    bool already_mapped = (tramp_pte != NULL && (*tramp_pte & PTE_V) != 0);

    if (__atomic_load_n(&uvm_manages_trampoline, __ATOMIC_RELAXED) == -1) {
        __atomic_store_n(&uvm_manages_trampoline, already_mapped ? 1 : 0, __ATOMIC_RELAXED);
    }

    if (!already_mapped) {
        if (vm_mappages(pt, TRAMPOLINE, PAGE_SIZE,
                        (uint64_t)trampoline, PTE_R | PTE_X) != 0) {
            return false;
        }
    }

    if (vm_mappages(pt, TRAPFRAME, PAGE_SIZE,
                    (uint64_t)tf, PTE_R | PTE_W) != 0) {
        if (!already_mapped) {
            uvm_unmap(pt, TRAMPOLINE, 1, false);
        }
        return false;
    }

    return true;
}

static void proc_free_address_space(struct task *t)
{
    if (t->pagetable != NULL) {
        pte_t *tf_pte = vm_walk(t->pagetable, TRAPFRAME, false);
        if (tf_pte != NULL && (*tf_pte & PTE_V) != 0) {
            uvm_unmap(t->pagetable, TRAPFRAME, 1, false);
        }

        if (__atomic_load_n(&uvm_manages_trampoline, __ATOMIC_RELAXED) == 0) {
            pte_t *tr_pte = vm_walk(t->pagetable, TRAMPOLINE, false);
            if (tr_pte != NULL && (*tr_pte & PTE_V) != 0) {
                uvm_unmap(t->pagetable, TRAMPOLINE, 1, false);
            }
        }

        uvm_free(t->pagetable, t->sz);
        t->pagetable = NULL;
    }

    if (t->trapframe != NULL) {
        pmm_free_page(t->trapframe);
        t->trapframe = NULL;
    }

    t->sz = 0;
}

struct task *proc_create_user(const uint8_t *code, size_t code_size, const char *name)
{
    if (code == NULL || code_size == 0) {
        return NULL;
    }

    struct task *t = task_alloc(name != NULL ? name : "user", true);
    if (t == NULL) {
        return NULL;
    }

    t->trapframe = (struct user_trapframe *)pmm_alloc_page();
    if (t->trapframe == NULL) {
        task_free(t);
        return NULL;
    }
    memset(t->trapframe, 0, PAGE_SIZE);

    t->pagetable = uvm_create();
    if (t->pagetable == NULL) {
        pmm_free_page(t->trapframe);
        t->trapframe = NULL;
        task_free(t);
        return NULL;
    }

    if (!proc_setup_special_mappings(t->pagetable, t->trapframe)) {
        proc_free_address_space(t);
        task_free(t);
        return NULL;
    }

    /*
     * Allocate code/data pages + 1 guard/heap page + 1 user stack page.
     */
    uint64_t code_aligned = ALIGN_UP((uint64_t)code_size, PAGE_SIZE);
    uint64_t total_sz = code_aligned + 2UL * PAGE_SIZE;

    uint64_t alloc_sz = uvm_alloc(t->pagetable, 0, total_sz,
                                  PTE_R | PTE_W | PTE_X | PTE_U);
    if (alloc_sz != total_sz) {
        t->sz = alloc_sz;
        proc_free_address_space(t);
        task_free(t);
        return NULL;
    }
    t->sz = total_sz;

    if (copyout(t->pagetable, 0, code, (uint64_t)code_size) != 0) {
        proc_free_address_space(t);
        task_free(t);
        return NULL;
    }

    t->trapframe->epc = 0;
    t->trapframe->sp  = total_sz;
    t->parent         = NULL;

    sched_enqueue(t);
    return t;
}

int proc_fork_cow(void)
{
    struct task *p = mytask();
    if (p == NULL || !p->is_user || p->pagetable == NULL || p->trapframe == NULL) {
        return -1;
    }

    struct task *np = task_alloc(p->name, true);
    if (np == NULL) {
        return -1;
    }

    np->trapframe = (struct user_trapframe *)pmm_alloc_page();
    if (np->trapframe == NULL) {
        task_free(np);
        return -1;
    }

    np->pagetable = uvm_create();
    if (np->pagetable == NULL) {
        pmm_free_page(np->trapframe);
        np->trapframe = NULL;
        task_free(np);
        return -1;
    }

    if (!proc_setup_special_mappings(np->pagetable, np->trapframe)) {
        proc_free_address_space(np);
        task_free(np);
        return -1;
    }

    if (uvm_copy_cow(p->pagetable, np->pagetable, p->sz) != 0) {
        np->sz = 0;
        proc_free_address_space(np);
        task_free(np);
        return -1;
    }

    /* Flush local TLB so parent sees downgraded read-only CoW PTEs immediately */
    sfence_vma();

    np->sz = p->sz;
    memcpy(np->trapframe, p->trapframe, sizeof(struct user_trapframe));
    np->trapframe->a0 = 0; /* Child sees fork() return 0 */

    int child_pid = np->tid;

    struct spinlock *wait_lock = sched_get_wait_lock();
    spin_lock(wait_lock);
    np->parent = p;
    spin_unlock(wait_lock);

    sched_enqueue(np);
    return child_pid;
}

void proc_exit(int status)
{
    struct task *p = mytask();
    if (p == NULL) {
        kpanic("proc_exit: null current task");
    }

    struct spinlock *wait_lock = sched_get_wait_lock();
    struct task *table = sched_get_task_table();

    spin_lock(wait_lock);

    /* Reparent any surviving or uncollected children to NULL (top-level reaper) */
    for (int i = 0; i < MAX_TASKS; i++) {
        if (table[i].parent == p) {
            table[i].parent = NULL;
        }
    }

    if (p->parent != NULL) {
        sched_wakeup(p->parent);
    }
    sched_wakeup(wait_lock);

    spin_lock(&p->lock);
    p->exit_status = status;
    p->state       = TASK_ZOMBIE;

    spin_unlock(wait_lock);

    /* Switch back to this hart's scheduler context with p->lock held */
    swtch(&p->ctx, &mycpu()->sched_ctx);
    kpanic("proc_exit: zombie task resumed");
}

int proc_wait(uint64_t status_uaddr)
{
    struct task *p = mytask();
    if (p == NULL || !p->is_user) {
        return -1;
    }

    struct spinlock *wait_lock = sched_get_wait_lock();
    struct task *table = sched_get_task_table();

    spin_lock(wait_lock);

    for (;;) {
        bool have_kids = false;

        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *child = &table[i];
            if (child->parent != p) {
                continue;
            }

            spin_lock(&child->lock);
            if (child->parent != p || child->state == TASK_UNUSED) {
                spin_unlock(&child->lock);
                continue;
            }

            have_kids = true;

            if (child->state == TASK_ZOMBIE) {
                int pid     = child->tid;
                int xstatus = child->exit_status;

                if (status_uaddr != 0 &&
                    copyout(p->pagetable, status_uaddr,
                            &xstatus, sizeof(xstatus)) != 0) {
                    spin_unlock(&child->lock);
                    spin_unlock(wait_lock);
                    return -1;
                }

                child->parent = NULL;
                spin_unlock(&child->lock);

                proc_free_address_space(child);
                task_free(child);

                spin_unlock(wait_lock);
                return pid;
            }

            spin_unlock(&child->lock);
        }

        if (!have_kids || p->killed) {
            spin_unlock(wait_lock);
            return -1;
        }

        sched_sleep(p, wait_lock);
    }
}

int proc_wait_kernel(int target_pid, int *status_out)
{
    struct spinlock *wait_lock = sched_get_wait_lock();
    struct task *table = sched_get_task_table();
    struct task *caller = mytask();

    spin_lock(wait_lock);

    for (;;) {
        bool found = false;

        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *child = &table[i];
            if (!child->is_user) {
                continue;
            }
            if (target_pid > 0 && child->tid != target_pid) {
                continue;
            }
            if (child->parent != NULL && child->parent != caller) {
                continue;
            }

            spin_lock(&child->lock);
            if (!child->is_user || child->state == TASK_UNUSED ||
                (target_pid > 0 && child->tid != target_pid) ||
                (child->parent != NULL && child->parent != caller)) {
                spin_unlock(&child->lock);
                continue;
            }

            found = true;

            if (child->state == TASK_ZOMBIE) {
                int pid     = child->tid;
                int xstatus = child->exit_status;
                child->parent = NULL;
                spin_unlock(&child->lock);

                proc_free_address_space(child);
                task_free(child);

                spin_unlock(wait_lock);

                if (status_out != NULL) {
                    *status_out = xstatus;
                }
                return pid;
            }

            spin_unlock(&child->lock);
        }

        if (!found || (caller != NULL && caller->killed)) {
            spin_unlock(wait_lock);
            return -1;
        }

        sched_sleep(wait_lock, wait_lock);
    }
}

int64_t proc_sbrk(int64_t delta)
{
    struct task *p = mytask();
    if (p == NULL || !p->is_user || p->pagetable == NULL) {
        return -1;
    }

    uint64_t old_sz = p->sz;
    if (delta == 0) {
        return (int64_t)old_sz;
    }

    if (delta > 0) {
        uint64_t grow = (uint64_t)delta;
        if (grow > TRAPFRAME - old_sz) {
            return -1;
        }
        uint64_t new_sz = old_sz + grow;
        uint64_t res = uvm_alloc(p->pagetable, old_sz, new_sz,
                                 PTE_R | PTE_W | PTE_U);
        if (res != new_sz) {
            return -1;
        }
        p->sz = new_sz;
    } else {
        uint64_t shrink = (delta == (-9223372036854775807L - 1L))
                              ? ((uint64_t)9223372036854775807UL + 1UL)
                              : (uint64_t)(-delta);
        if (shrink > old_sz) {
            return -1;
        }
        uint64_t new_sz = old_sz - shrink;
        p->sz = uvm_dealloc(p->pagetable, old_sz, new_sz);
        sfence_vma();
    }

    return (int64_t)old_sz;
}
