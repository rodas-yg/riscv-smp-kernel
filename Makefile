# Makefile for riscv-smp-kernel (64-bit Multi-Core Preemptive RISC-V SMP Kernel)

# Auto-detect RISC-V GNU cross-compiler prefix across macOS (Homebrew) and Linux
ifndef TOOLPREFIX
TOOLPREFIX := $(shell \
	if command -v riscv64-unknown-elf-gcc >/dev/null 2>&1; then \
		echo riscv64-unknown-elf-; \
	elif command -v riscv64-elf-gcc >/dev/null 2>&1; then \
		echo riscv64-elf-; \
	elif command -v riscv64-linux-gnu-gcc >/dev/null 2>&1; then \
		echo riscv64-linux-gnu-; \
	else \
		echo riscv64-unknown-elf-; \
	fi)
endif

CC       := $(TOOLPREFIX)gcc
LD       := $(TOOLPREFIX)ld
OBJCOPY  := $(TOOLPREFIX)objcopy
OBJDUMP  := $(TOOLPREFIX)objdump
HOST_CC  ?= clang
QEMU     ?= qemu-system-riscv64

SMP      ?= 4
MEM      ?= 128M
BUILD    := build

ARCH_FLAGS := -march=rv64gc -mabi=lp64 -mcmodel=medany -mno-relax
CFLAGS     := -Wall -Wextra -Werror -O2 -g \
              -ffreestanding -fno-common -fno-builtin -nostdlib \
              $(ARCH_FLAGS) -Iinclude -DSMP_HARTS=$(SMP)
ASFLAGS    := $(ARCH_FLAGS) -Iinclude -DSMP_HARTS=$(SMP)
LDFLAGS    := -z max-page-size=4096 -nostdlib -T linker/virt.ld

KERNEL_ASM_SRCS := \
	boot/entry.S \
	kernel/trap/trap.S \
	kernel/trap/trampoline.S \
	kernel/sched/swtch.S

KERNEL_C_SRCS := \
	boot/start.c \
	kernel/string.c \
	kernel/uart.c \
	kernel/mm/pmm.c \
	kernel/mm/kalloc.c \
	kernel/mm/vm.c \
	kernel/smp/ipi.c \
	kernel/sync/spinlock.c \
	kernel/sync/mcs_lock.c \
	kernel/sync/rcu.c \
	kernel/sched/sched.c \
	kernel/parallel/parallel.c \
	kernel/trap/trap.c \
	kernel/proc/proc.c \
	kernel/proc/syscall.c \
	kernel/dev/plic.c \
	kernel/dev/virtio_blk.c \
	kernel/monitor.c \
	user/initcode.c

KERNEL_OBJS := \
	$(patsubst %.S,$(BUILD)/%_asm.o,$(KERNEL_ASM_SRCS)) \
	$(patsubst %.c,$(BUILD)/%.o,$(KERNEL_C_SRCS))

TEST_ALL_OBJ    := $(BUILD)/tests/test_all.o
KERNEL_ELF      := $(BUILD)/kernel.elf
KERNEL_ASM_DUMP := $(BUILD)/kernel.asm
KERNEL_TEST_ELF := $(BUILD)/kernel_test.elf
FS_IMG          := $(BUILD)/fs.img
HOST_TEST_BIN   := $(BUILD)/host_smp_test

SMP_STAMP       := $(BUILD)/.smp_$(SMP)

QEMU_OPTS := -machine virt -accel tcg,thread=multi -bios none -smp $(SMP) -m $(MEM) -nographic \
             -global virtio-mmio.force-legacy=false \
             -drive file=$(FS_IMG),if=none,format=raw,id=x0 \
             -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0

.PHONY: all test test-host syntax-check qemu qemu-gdb frontend check-tools clean

all: check-tools $(KERNEL_ELF) $(KERNEL_ASM_DUMP)

check-tools:
	@command -v $(CC) >/dev/null 2>&1 || { \
		echo "ERROR: RISC-V cross-compiler '$(CC)' not found."; \
		echo "Install on macOS: brew install riscv64-elf-gcc qemu"; \
		exit 1; \
	}

$(FS_IMG):
	@mkdir -p $(BUILD)
	python3 -c 'open("$(FS_IMG)", "wb").write(b"\x00" * (4 * 1024 * 1024))'

$(SMP_STAMP):
	@mkdir -p $(BUILD)
	@rm -f $(BUILD)/.smp_*
	@touch $@

$(BUILD)/%_asm.o: %.S $(SMP_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/%.o: %.c $(SMP_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) linker/virt.ld
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJS)

$(KERNEL_ASM_DUMP): $(KERNEL_ELF)
	$(OBJDUMP) -S $< > $@

$(KERNEL_TEST_ELF): $(KERNEL_OBJS) $(TEST_ALL_OBJ) linker/virt.ld
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJS) $(TEST_ALL_OBJ)

qemu: check-tools $(KERNEL_ELF) $(FS_IMG)
	$(QEMU) $(QEMU_OPTS) -kernel $(KERNEL_ELF)

qemu-gdb: check-tools $(KERNEL_ELF) $(FS_IMG)
	@echo "Waiting for GDB on tcp::26000 (target remote :26000)..."
	$(QEMU) $(QEMU_OPTS) -kernel $(KERNEL_ELF) -S -gdb tcp::26000

test: check-tools $(KERNEL_TEST_ELF) $(FS_IMG)
	./tests/qemu_runner.sh $(KERNEL_TEST_ELF) $(SMP) $(FS_IMG)

syntax-check:
	$(HOST_CC) --target=riscv64-unknown-elf $(ARCH_FLAGS) -fsyntax-only \
		-Wall -Wextra -Werror -ffreestanding -fno-common -fno-builtin -nostdlib \
		-Iinclude -DSMP_HARTS=$(SMP) $(KERNEL_C_SRCS) tests/test_all.c tests/test_boot.c
	python3 tests/verify_asm.py

HOST_TEST_SRCS := \
	kernel/sync/spinlock.c \
	kernel/sync/mcs_lock.c \
	kernel/sync/rcu.c \
	kernel/mm/pmm.c \
	kernel/mm/kalloc.c \
	kernel/mm/vm.c \
	kernel/parallel/parallel.c \
	user/initcode.c \
	tests/host/kernel_host_glue.c \
	tests/host/host_smp_test.c

test-host:
	@mkdir -p $(BUILD)
	$(HOST_CC) -Wall -Wextra -Werror -O2 -g -pthread \
		-DHOST_SMP_TEST -DHOST_HARTS=$(SMP) -DSMP_HARTS=$(SMP) -Iinclude \
		$(HOST_TEST_SRCS) -o $(HOST_TEST_BIN)
	./$(HOST_TEST_BIN)

frontend: check-tools $(KERNEL_ELF) $(FS_IMG)
	python3 frontend/server.py --port $(or $(PORT),8080) --smp $(SMP)

clean:
	rm -rf $(BUILD)
