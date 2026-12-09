#ifndef RISCV_SMP_PROC_H
#define RISCV_SMP_PROC_H

#include "types.h"
#include "sched.h"

/*
 * User-mode process lifecycle, Copy-on-Write fork(), wait(), exit(), and sbrk().
 */
struct task *proc_create_user(const uint8_t *code, size_t code_size, const char *name);
int          proc_fork_cow(void);
void         proc_exit(int status) __attribute__((noreturn));
int          proc_wait(uint64_t status_uaddr);
int          proc_wait_kernel(int parent_tid_or_any, int *status_out);
int64_t      proc_sbrk(int64_t delta);

#endif /* RISCV_SMP_PROC_H */
