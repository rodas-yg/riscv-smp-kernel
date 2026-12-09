#ifndef RISCV_SMP_TYPES_H
#define RISCV_SMP_TYPES_H

/* System-wide SMP and memory geometry constants (usable in C and assembly) */
#define NCPU            8
#define KSTACK_SIZE     16384
#define PAGE_SIZE       4096

#ifndef SMP_HARTS
#define SMP_HARTS       4
#endif

#ifndef __ASSEMBLER__

#ifdef HOST_SMP_TEST
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#else
typedef unsigned char       uint8_t;
typedef unsigned short      uint16_t;
typedef unsigned int        uint32_t;
typedef unsigned long       uint64_t;

typedef signed char         int8_t;
typedef signed short        int16_t;
typedef signed int          int32_t;
typedef signed long         int64_t;

typedef unsigned long       uintptr_t;
typedef unsigned long       size_t;
typedef long                ssize_t;

#if !defined(__STDC_VERSION__) || (__STDC_VERSION__ < 202311L)
typedef _Bool               bool;
#define true                1
#define false               0
#endif

#ifndef NULL
#define NULL                ((void *)0)
#endif
#endif /* HOST_SMP_TEST */

#define ARRAY_SIZE(arr)     (sizeof(arr) / sizeof((arr)[0]))
#define ALIGN_UP(x, a)      (((x) + ((a) - 1)) & ~((uintptr_t)(a) - 1))
#define ALIGN_DOWN(x, a)    ((x) & ~((uintptr_t)(a) - 1))

#endif /* !__ASSEMBLER__ */

#endif /* RISCV_SMP_TYPES_H */
