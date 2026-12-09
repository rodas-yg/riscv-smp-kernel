/*
 * linker/virt.ld
 *
 * Linker script for QEMU RISC-V 64-bit 'virt' machine (-bios none).
 * Physical DRAM starts at 0x80000000. Exports page-aligned boundaries for
 * Sv39 page table permission enforcement (.text RX, trampoline RX, .rodata R,
 * .data/.bss/.stacks RW, __kernel_end..PHYSTOP free buddy allocator pool).
 */

OUTPUT_ARCH("riscv")
ENTRY(_entry)

SECTIONS
{
    . = 0x80000000;

    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        . = ALIGN(4096);
        _trampoline = .;
        KEEP(*(trampsec))
        . = ALIGN(4096);
        ASSERT(. - _trampoline == 4096, "error: trampoline exceeds a single 4 KiB page");
    }

    . = ALIGN(4096);
    PROVIDE(etext = .);

    .rodata : {
        *(.srodata .srodata.*)
        *(.rodata .rodata.*)
    }

    . = ALIGN(4096);
    PROVIDE(erodata = .);

    .data : {
        PROVIDE(__global_pointer$ = . + 0x800);
        *(.sdata .sdata.*)
        *(.data .data.*)
    }

    . = ALIGN(16);
    PROVIDE(edata = .);

    .bss : {
        PROVIDE(__bss_start = .);
        *(.sbss .sbss.*)
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        PROVIDE(__bss_end = .);
    }

    . = ALIGN(4096);
    .stacks (NOLOAD) : {
        PROVIDE(__stacks_start = .);
        *(.stacks)
        . = ALIGN(4096);
        PROVIDE(__stacks_end = .);
    }

    . = ALIGN(4096);
    PROVIDE(__kernel_end = .);
    PROVIDE(end = .);
}
