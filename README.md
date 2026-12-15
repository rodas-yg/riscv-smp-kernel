# riscv-smp-kernel

A 64-bit multi-core RISC-V (`rv64gc`) OS kernel written from scratch in C and assembly, targeting QEMU's `virt` machine.

## Features

- **Boot & Sync:** Multi-hart boot from M-mode to S-mode, ticket spinlocks, MCS queue locks, and epoch-based RCU.
- **Memory:** Binary buddy physical allocator (with CoW refcounts), per-CPU slab allocator, Sv39 3-level paging, and synchronous cross-hart TLB shootdowns via CLINT IPIs.
- **Scheduling & Parallelism:** Preemptive work-stealing SMP scheduler for kernel threads and user processes, plus a fork-join `par_for` engine.
- **User Space:** U-mode support via a dedicated trampoline, 12 syscalls, copy-on-write `fork()`, and a small RV64I init test binary.
- **Drivers:** NS16550A UART console, PLIC interrupt routing, and a VirtIO-MMIO block driver.

## Layout

- `boot/` — Multi-hart entry, early setup, and M-to-S mode transition.
- `kernel/` — Core subsystems (`mm/`, `smp/`, `sync/`, `sched/`, `parallel/`, `trap/`, `proc/`, `dev/`).
- `include/` — Kernel headers.
- `user/` — Embedded U-mode CoW test binary and its Python generator.
- `tests/` — QEMU test suite, assembly verifier, and native host pthread stress tests.
- `linker/` — Linker script for QEMU `virt`.

## Setup

**macOS:**
```bash
brew install riscv64-elf-gcc qemu
