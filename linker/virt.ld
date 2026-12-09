/*
 * linker/virt.ld
 *
 * Linker script for QEMU RISC-V 64-bit 'virt' machine (-bios none).
 * Physical DRAM starts at 0x80000000; all harts begin executing at 0x80000000
 * in Machine Mode (M-mode) with mhartid = 0..N-1.
 */

OUTPUT_ARCH("riscv")
ENTRY(_entry)

SECTIONS
{
    . = 0x80000000;

    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
    }

    . = ALIGN(4096);
    PROVIDE(etext = .);

    .rodata : {
        *(.srodata .srodata.*)
        *(.rodata .rodata.*)
    }

    . = ALIGN(4096);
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

    /*
     * Per-hart boot stacks live outside [__bss_start, __bss_end) so hart 0
     * can safely zero .bss without clobbering any active hart stack frames.
     */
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
