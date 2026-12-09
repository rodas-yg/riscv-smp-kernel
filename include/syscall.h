#ifndef RISCV_SMP_SYSCALL_H
#define RISCV_SMP_SYSCALL_H

/* System Call Numbers (passed in a7 during U-mode ecall) */
#define SYS_fork        1
#define SYS_exit        2
#define SYS_wait        3
#define SYS_write       4
#define SYS_read        5
#define SYS_getpid      6
#define SYS_gethart     7
#define SYS_sbrk        8
#define SYS_yield       9
#define SYS_sleep       10
#define SYS_uptime      11
#define SYS_cow_faults  12

#ifndef __ASSEMBLER__

#include "types.h"

void syscall_dispatch(void);

#endif /* !__ASSEMBLER__ */

#endif /* RISCV_SMP_SYSCALL_H */
