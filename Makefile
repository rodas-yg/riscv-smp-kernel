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

CC      := $(TOOLPREFIX)gcc
LD      := $(TOOLPREFIX)ld
OBJCOPY := $(TOOLPREFIX)objcopy
OBJDUMP := $(TOOLPREFIX)objdump
QEMU    ?= qemu-system-riscv64

SMP     ?= 4
MEM     ?= 128M
BUILD   := build

ARCH_FLAGS := -march=rv64gc -mabi=lp64 -mcmodel=medany -mno-relax
CFLAGS     := -Wall -Wextra -Werror -O2 -g \
              -ffreestanding -fno-common -fno-builtin -nostdlib \
              $(ARCH_FLAGS) -Iinclude -DSMP_HARTS=$(SMP)
ASFLAGS    := $(ARCH_FLAGS) -Iinclude -DSMP_HARTS=$(SMP)
LDFLAGS    := -z max-page-size=4096 -nostdlib -T linker/virt.ld

KERNEL_ASM_SRCS := \
	boot/entry.S \
	kernel/trap/trap.S

KERNEL_C_SRCS := \
	boot/start.c \
	kernel/uart.c \
	kernel/trap/trap.c \
	kernel/sync/spinlock.c \
	kernel/sched/sched.c

KERNEL_OBJS := \
	$(patsubst %.S,$(BUILD)/%.o,$(KERNEL_ASM_SRCS)) \
	$(patsubst %.c,$(BUILD)/%.o,$(KERNEL_C_SRCS))

TEST_BOOT_OBJ := $(BUILD)/tests/test_boot.o

KERNEL_ELF      := $(BUILD)/kernel.elf
KERNEL_ASM_DUMP := $(BUILD)/kernel.asm
KERNEL_TEST_ELF := $(BUILD)/kernel_test.elf

QEMU_OPTS := -machine virt -bios none -smp $(SMP) -m $(MEM) -nographic

.PHONY: all test qemu qemu-gdb check-tools clean

all: check-tools $(KERNEL_ELF) $(KERNEL_ASM_DUMP)

check-tools:
	@command -v $(CC) >/dev/null 2>&1 || { \
		echo "ERROR: RISC-V cross-compiler '$(CC)' not found."; \
		echo "Install on macOS: brew install riscv64-elf-gcc qemu"; \
		exit 1; \
	}

$(BUILD)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) linker/virt.ld
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJS)

$(KERNEL_ASM_DUMP): $(KERNEL_ELF)
	$(OBJDUMP) -S $< > $@

$(KERNEL_TEST_ELF): $(KERNEL_OBJS) $(TEST_BOOT_OBJ) linker/virt.ld
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJS) $(TEST_BOOT_OBJ)

qemu: check-tools $(KERNEL_ELF)
	$(QEMU) $(QEMU_OPTS) -kernel $(KERNEL_ELF)

qemu-gdb: check-tools $(KERNEL_ELF)
	@echo "Waiting for GDB on tcp::26000 (target remote :26000)..."
	$(QEMU) $(QEMU_OPTS) -kernel $(KERNEL_ELF) -S -gdb tcp::26000

test: check-tools $(KERNEL_TEST_ELF)
	./tests/qemu_runner.sh $(KERNEL_TEST_ELF) $(SMP)

clean:
	rm -rf $(BUILD)
