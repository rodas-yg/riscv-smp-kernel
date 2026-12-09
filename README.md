# `riscv-smp-kernel`

A 64-bit Multi-Core Preemptive **RISC-V (`rv64gc`) Symmetric Multiprocessing (SMP) OS Kernel** with parallel runtime primitives, built from scratch in freestanding C and RV64 assembly targeting QEMU's `virt` machine.

## Key Subsystems & Parallel Engineering Highlights

1. **Multi-Hart Bare-Metal Bring-Up & Synchronization (`boot/`, `kernel/sync/`)**
   - Deterministic M-mode multi-hart boot (`0x80000000`), atomic `.bss` zeroing barrier, dedicated 16 KiB per-hart boot stacks, PMP configuration, hardware counter delegation (`mcounteren`/`scounteren`), and `mret` transition to Supervisor mode with `mhartid` pinned in `tp`.
   - **FIFO Ticket Spinlocks** (`spinlock.c`) paired with per-hart `push_off()`/`pop_off()` interrupt-disable nesting.
   - **Cache-Local MCS Queue Spinlocks** (`mcs_lock.c`), eliminating global coherence-bus cache-line bouncing under high core counts by spinning on 64-byte cache-aligned per-waiter nodes.
   - **Epoch-Based Read-Copy-Update (`rcu.c`)**: Zero-atomic, wait-free read-side critical sections (`rcu_read_lock`/`rcu_read_unlock`) with per-hart quiescent-state tracking, blocking `synchronize_rcu()`, and asynchronous `call_rcu()` deferred reclamation.

2. **Physical Memory Allocators (`kernel/mm/pmm.c`, `kernel/mm/kalloc.c`)**
   - **Binary Buddy Physical Page Allocator**: Orders `0..10` (`4 KiB` to `4 MiB` contiguous blocks), O(log N) splitting and buddy coalescing, plus atomic per-page reference counts (`refcnt`) for Copy-on-Write sharing.
   - **Per-CPU Magazine & Size-Class Slab Allocator**: Size classes `16 B .. 2048 B` served in O(1) from per-hart local magazines with zero global lock contention on the fast path, falling back to multi-page buddy blocks for oversized allocations.

3. **Sv39 Virtual Memory & Cross-Hart IPI TLB Shootdowns (`kernel/mm/vm.c`, `kernel/smp/ipi.c`)**
   - 3-level Sv39 page tables enforcing fine-grained kernel permissions (`.text` `R|X`, `.rodata` `R`, data/RAM `R|W`, MMIO devices `R|W`, and high `TRAMPOLINE` `R|X` at `MAXVA - PAGE_SIZE`).
   - **Deadlock-Free Synchronous Cross-Hart TLB Shootdowns**: Delivers hardware Inter-Processor Interrupts via `CLINT_MSIP(hart)` -> `mtrapvec` -> `SSIP`, actively polling incoming IPI mailboxes while awaiting remote `sfence.vma` acknowledgments so simultaneous bidirectional shootdowns never deadlock.

4. **Preemptive Work-Stealing SMP Scheduler & Fork-Join Compute Engine (`kernel/sched/`, `kernel/parallel/`)**
   - Unified task model (`struct task`) scheduling both kernel threads (`kthread_*`) and user-mode processes (`proc_*`).
   - Cache-line-aligned per-hart double-ended runqueues: local tasks pop from the queue head for cache locality, while idle harts dynamically **steal** runnable tasks from the tail of busy peer harts.
   - Deferred post-`swtch()` re-enqueue invariant while holding `t->lock` prevents peer harts from stealing an actively vacating kernel stack.
   - **Data-Parallel Fork-Join Engine (`parallel.c`)**: Work-stealing `par_for()` range executor and multi-core matrix multiplication benchmark (`par_benchmark_matmul`).

5. **User Mode (`U-Mode`), System Calls & Copy-on-Write `fork()` (`kernel/trap/`, `kernel/proc/`, `user/`)**
   - Dedicated 4 KiB `trampoline.S` (`uservec` / `userret`) switching `satp` cleanly across privilege boundaries.
   - 12 system calls (`SYS_fork`, `SYS_exit`, `SYS_wait`, `SYS_write`, `SYS_read`, `SYS_getpid`, `SYS_gethart`, `SYS_sbrk`, `SYS_yield`, `SYS_sleep`, `SYS_uptime`, `SYS_cow_faults`).
   - **Copy-on-Write `fork()`**: `uvm_copy_cow()` downgrades writable pages to read-only + `PTE_COW`, shares physical frames via atomic refcounts, and flushes remote TLBs; `EXC_STORE_PAGE_FAULT` traps transparently duplicate shared frames (or promote sole-owner frames in-place) under `cow_lock`.
   - Self-verifying RV64I user payload generator (`user/gen_initcode.py` -> `user/initcode.c`) that encodes, independently disassembles, and simulates the U-mode CoW test binary before emitting C.

6. **PLIC & VirtIO-MMIO Block Driver (`kernel/dev/`)**
   - QEMU `virt` PLIC routing for `UART0_IRQ` (10) and `VIRTIO0_IRQ` (1).
   - Dual-transport VirtIO-MMIO (`v1` Legacy & `v2` Modern) block device driver supporting chained 3-descriptor requests, interrupt-driven `sched_sleep`/`sched_wakeup`, and graceful probe skip when no drive is attached.

---

## Repository Layout

```text
riscv-smp-kernel/
├── Makefile                     # Cross-build, QEMU runner, syntax/ASM & native SMP targets
├── linker/virt.ld               # QEMU virt linker script @ 0x80000000 with 4 KiB trampsec
├── include/                     # Unified subsystem headers (riscv, pmm, kalloc, vm, ipi,
│                                #   spinlock, mcs_lock, rcu, sched, parallel, trap, proc, ...)
├── boot/
│   ├── entry.S                  # Multi-hart M-mode entry, atomic .bss init, per-hart stacks
│   └── start.c                  # PMP, CLINT timer/MSIP setup, M->S drop, Sv39 SMP bring-up
├── kernel/
│   ├── string.c                 # Freestanding memory & string routines
│   ├── uart.c                   # Spinlocked NS16550A console, RX ring, kprintf, qemu_exit
│   ├── mm/                      # pmm.c (Buddy PMM + CoW refs), kalloc.c (Slab), vm.c (Sv39)
│   ├── smp/ipi.c                # CLINT MSIP cross-hart IPIs & synchronous TLB shootdowns
│   ├── sync/                    # spinlock.c (Ticket), mcs_lock.c (MCS queue), rcu.c (Epoch RCU)
│   ├── sched/                   # swtch.S & sched.c (Preemptive work-stealing SMP scheduler)
│   ├── parallel/parallel.c      # Work-stealing par_for & parallel matrix multiply benchmark
│   ├── trap/                    # trap.S, trampoline.S, trap.c (M/S/U traps & CoW fault hook)
│   ├── proc/                    # proc.c (U-mode lifecycle, CoW fork, wait, sbrk) & syscall.c
│   └── dev/                     # plic.c & virtio_blk.c (VirtIO-MMIO block driver)
├── user/
│   ├── gen_initcode.py          # Self-verifying RV64I assembler, disassembler & simulator
│   └── initcode.c               # Embedded U-mode CoW fork/write/wait/exit test binary
└── tests/
    ├── test_all.c               # 6-stage bare-metal QEMU SMP & parallel benchmark suite
    ├── test_boot.c              # Standalone Milestone 1 boot & spinlock test harness
    ├── qemu_runner.sh           # Headless QEMU runner with VirtIO disk & watchdog timeout
    ├── verify_asm.py            # Static RV64GC assembly & CSR verifier
    └── host/                    # Native multi-core POSIX pthread SMP verification harness
```

---

## Toolchain Installation

On **macOS (Homebrew)**:
```bash
brew install riscv64-elf-gcc qemu
```

On **Ubuntu / Debian Linux**:
```bash
sudo apt install gcc-riscv64-unknown-elf binutils-riscv64-unknown-elf qemu-system-misc
```

*(The `Makefile` auto-detects `riscv64-unknown-elf-`, `riscv64-elf-`, or `riscv64-linux-gnu-`.)*

---

## Build, Test & Run Commands

```bash
# 1. Build bare-metal RISC-V SMP kernel ELF & disassembly (build/kernel.elf, build/kernel.asm)
make

# 2. Run the full 6-stage 4-hart QEMU SMP & Parallel Benchmark Suite (with VirtIO disk)
make test SMP=4

# 3. Boot interactively in QEMU across 4 harts (Ctrl-A X to exit QEMU)
make qemu SMP=4

# 4. Run native multi-core POSIX pthread stress tests on host CPU cores (no QEMU needed)
make test-host SMP=4
make test-host SMP=8

# 5. Run strict RISC-V C cross-target typechecking (-Wall -Wextra -Werror) + RV64 ASM check
make syntax-check
```

---

## Milestones Completed

- [x] **Milestone 1:** Multi-hart bare-metal boot, FIFO Ticket & MCS Queue Spinlocks, NS16550A UART, and CLINT timer forwarding.
- [x] **Milestone 2:** Binary Buddy Physical Page Allocator, Per-CPU Magazine Slab Allocator, Sv39 3-level Virtual Memory, and Cross-Hart IPI TLB Shootdowns.
- [x] **Milestone 3:** Preemptive Work-Stealing SMP Scheduler, Epoch-Based RCU (`synchronize_rcu` / `call_rcu`), and Parallel Fork-Join Matrix Multiply Engine.
- [x] **Milestone 4:** User Mode (`U-mode`), `trampoline.S`, 12 System Calls, Copy-on-Write `fork()` & Store Page-Fault Handler, and RV64I User Init Program.
- [x] **Milestone 5:** PLIC External Interrupts, VirtIO-MMIO Block Device Driver, Automated 6-Stage QEMU Runner, and Native Multi-Core Host SMP Verification Suite.
