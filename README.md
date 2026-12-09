# `riscv-smp-kernel`

A 64-bit Multi-Core Preemptive **RISC-V (`rv64gc`) Symmetric Multiprocessing (SMP) OS Kernel** built from scratch in C and RISC-V assembly targeting QEMU's `virt` machine.

## Architecture & Directory Layout

```text
riscv-smp-kernel/
├── Makefile                 # Cross-compilation & QEMU test orchestration
├── linker/
│   └── virt.ld              # Bare-metal linker script @ 0x80000000 (QEMU virt)
├── include/
│   ├── types.h              # Freestanding fixed-width types & SMP constants
│   ├── riscv.h              # QEMU MMIO map, privileged CSR helpers, Sv39 defs
│   ├── spinlock.h           # Fair FIFO ticket spinlock interface
│   ├── trap.h               # Trap frame layout & interrupt/exception codes
│   └── sched.h              # Per-hart cache-aligned CPU state & task structs
├── boot/
│   ├── entry.S              # M-mode multi-hart entry, .bss init, per-hart stacks
│   └── start.c              # M->S privilege transition, PMP, CLINT timer, kmain
├── kernel/
│   ├── uart.c               # SMP-safe NS16550A UART console & kprintf/kpanic
│   ├── trap/
│   │   ├── trap.S           # S-mode kernelvec & M-mode CLINT timervec
│   │   └── trap.c           # Interrupt & exception dispatcher
│   ├── sync/
│   │   └── spinlock.c       # Atomic ticket spinlock + push_off/pop_off nesting
│   └── sched/
│       └── sched.c          # Per-CPU tracking & preemptive scheduler skeleton
└── tests/
    ├── qemu_runner.sh       # Automated headless QEMU test runner with timeout
    └── test_boot.c          # Multi-hart rendezvous, spinlock stress & timer tests
```

## Toolchain Setup (macOS / Homebrew)

```bash
brew install riscv64-elf-gcc qemu
```

*(On Ubuntu/Debian Linux: `sudo apt install gcc-riscv64-unknown-elf binutils-riscv64-unknown-elf qemu-system-misc`)*

The `Makefile` automatically detects `riscv64-unknown-elf-gcc`, `riscv64-elf-gcc`, or `riscv64-linux-gnu-gcc`.

## Build, Run & Test

```bash
# Build kernel ELF and disassembly (build/kernel.elf, build/kernel.asm)
make

# Run automated 4-hart SMP boot, ticket-spinlock stress, and timer tests
make test

# Boot interactively in QEMU with 4 harts (Ctrl-A X to exit QEMU)
make qemu SMP=4

# Launch QEMU paused waiting for GDB on port 26000
make qemu-gdb
```

## Milestone Roadmap

- [x] **Milestone 1 — Multi-Hart Bare-Metal Boot, Ticket Spinlocks & Timer Traps**
  - Lock-free `.bss` bring-up, per-hart 16 KiB stacks, PMP & M-to-S transition, NS16550A spinlocked UART, FIFO ticket spinlocks, CLINT timer interrupt forwarding, and automated QEMU SMP test harness.
- [ ] **Milestone 2 — Physical Allocators, Sv39 Virtual Memory & IPI TLB Shootdowns**
  - Buddy page allocator + per-CPU slab caches, 3-level Sv39 kernel/user page tables, and cross-hart `sfence.vma` TLB shootdowns via CLINT MSIP/SSIP IPIs.
- [ ] **Milestone 3 — Preemptive SMP Work-Stealing Scheduler & RCU**
  - Context switching (`swtch.S`), per-hart runqueues, Chase-Lev / lock-minimized work stealing across idle harts, and epoch-based Read-Copy-Update (RCU).
- [ ] **Milestone 4 — User Space, System Calls & Copy-on-Write `fork()`**
  - `trampoline.S`, ELF loader, CoW page-fault handler with atomic page refcounts, and preemptive user-mode multitasking.
- [ ] **Milestone 5 — VirtIO Block/Net Drivers, File System & Multi-Threaded Shell**
  - PLIC external interrupts, VirtIO-MMIO ring buffers, buffer cache, and concurrent user-space benchmark programs.
