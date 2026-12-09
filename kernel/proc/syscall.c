/*
 * kernel/proc/syscall.c
 *
 * Supervisor-mode system call dispatcher for U-mode ecall traps.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "pmm.h"
#include "vm.h"
#include "trap.h"
#include "sched.h"
#include "proc.h"
#include "syscall.h"

extern struct spinlock tick_lock;
extern volatile uint64_t global_ticks;

#define SYSCALL_MAX_RW_LEN  4096UL
#define SYSCALL_CHUNK_SIZE  512UL

static void uart_emit_buffer(char *buf, size_t len)
{
    size_t pos = 0;
    while (pos < len) {
        if (buf[pos] == '\0') {
            pos++;
            continue;
        }
        size_t end = pos;
        while (end < len && buf[end] != '\0') {
            end++;
        }
        if (end < len) {
            /* buf[end] is already '\0' */
            uart_puts(&buf[pos]);
            pos = end + 1;
        } else {
            /* Temporarily NUL-terminate if caller left extra byte at buf[len] */
            buf[len] = '\0';
            uart_puts(&buf[pos]);
            pos = len;
        }
    }
}

static int64_t sys_write(int fd, uint64_t ubuf, uint64_t len)
{
    if (fd != 1 && fd != 2) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (len > SYSCALL_MAX_RW_LEN) {
        return -1;
    }

    struct task *t = mytask();
    char stack_buf[SYSCALL_CHUNK_SIZE + 1];

    if (len <= SYSCALL_CHUNK_SIZE) {
        if (copyin(t->pagetable, stack_buf, ubuf, len) != 0) {
            return -1;
        }
        uart_emit_buffer(stack_buf, (size_t)len);
        return (int64_t)len;
    }

    char *page = (char *)pmm_alloc_page();
    if (page != NULL) {
        if (copyin(t->pagetable, page, ubuf, len) != 0) {
            pmm_free_page(page);
            return -1;
        }
        if (len < PAGE_SIZE) {
            uart_emit_buffer(page, (size_t)len);
        } else {
            char last = page[PAGE_SIZE - 1];
            uart_emit_buffer(page, PAGE_SIZE - 1);
            if (last != '\0') {
                uart_putc(last);
            }
        }
        pmm_free_page(page);
        return (int64_t)len;
    }

    /* Fallback chunked transfer if no spare physical page is available */
    uint64_t transferred = 0;
    while (transferred < len) {
        uint64_t chunk = len - transferred;
        if (chunk > SYSCALL_CHUNK_SIZE) {
            chunk = SYSCALL_CHUNK_SIZE;
        }
        if (copyin(t->pagetable, stack_buf, ubuf + transferred, chunk) != 0) {
            return (transferred > 0) ? (int64_t)transferred : -1;
        }
        uart_emit_buffer(stack_buf, (size_t)chunk);
        transferred += chunk;
    }
    return (int64_t)transferred;
}

static int64_t sys_read(int fd, uint64_t ubuf, uint64_t len)
{
    if (fd != 0) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }

    struct task *t = mytask();
    if (ubuf >= MAXVA) {
        return -1;
    }

    pte_t *pte = vm_walk(t->pagetable, ubuf, false);
    if (pte == NULL || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0 ||
        ((*pte & (PTE_W | PTE_COW)) == 0)) {
        return -1;
    }

    uint64_t max_read = (len > SYSCALL_MAX_RW_LEN) ? SYSCALL_MAX_RW_LEN : len;
    uint64_t count = 0;

    while (count < max_read) {
        int ch = uart_getc_nonblock();
        if (ch < 0) {
            break;
        }
        uint8_t byte = (uint8_t)ch;
        if (copyout(t->pagetable, ubuf + count, &byte, 1) != 0) {
            return (count > 0) ? (int64_t)count : -1;
        }
        count++;
        if (byte == '\n' || byte == '\r') {
            break;
        }
    }

    return (int64_t)count;
}

static int64_t sys_sleep(uint64_t target_ticks)
{
    if (target_ticks == 0) {
        return 0;
    }

    struct task *t = mytask();
    spin_lock(&tick_lock);
    uint64_t start_ticks = global_ticks;

    while (global_ticks - start_ticks < target_ticks) {
        if (t->killed) {
            spin_unlock(&tick_lock);
            return -1;
        }
        sched_sleep((void *)&global_ticks, &tick_lock);
    }

    spin_unlock(&tick_lock);
    return 0;
}

void syscall_dispatch(void)
{
    struct task *t = mytask();
    if (t == NULL || !t->is_user || t->trapframe == NULL) {
        kpanic("syscall_dispatch: invalid user task context");
    }

    struct user_trapframe *tf = t->trapframe;
    uint64_t num = tf->a7;
    uint64_t a0  = tf->a0;
    uint64_t a1  = tf->a1;
    uint64_t a2  = tf->a2;
    uint64_t ret = (uint64_t)-1L;

    switch (num) {
    case SYS_fork:
        ret = (uint64_t)(int64_t)proc_fork_cow();
        break;
    case SYS_exit:
        proc_exit((int)a0);
        break;
    case SYS_wait:
        ret = (uint64_t)(int64_t)proc_wait(a0);
        break;
    case SYS_write:
        ret = (uint64_t)sys_write((int)a0, a1, a2);
        break;
    case SYS_read:
        ret = (uint64_t)sys_read((int)a0, a1, a2);
        break;
    case SYS_getpid:
        ret = (uint64_t)t->tid;
        break;
    case SYS_gethart:
        ret = (uint64_t)cpuid();
        break;
    case SYS_sbrk:
        ret = (uint64_t)proc_sbrk((int64_t)a0);
        break;
    case SYS_yield:
        sched_yield();
        ret = 0;
        break;
    case SYS_sleep:
        ret = (uint64_t)sys_sleep(a0);
        break;
    case SYS_uptime:
        ret = trap_get_ticks();
        break;
    case SYS_cow_faults:
        ret = vm_get_cow_fault_count();
        break;
    default:
        kprintf("[syscall] pid=%d (%s) unknown syscall %lu\n",
                t->tid, t->name, num);
        ret = (uint64_t)-1L;
        break;
    }

    tf->a0 = ret;
}
