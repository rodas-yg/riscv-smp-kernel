/*
 * kernel/dev/plic.c
 *
 * RISC-V Platform-Level Interrupt Controller (PLIC) driver for QEMU 'virt'.
 * Configures global IRQ priorities and per-hart Supervisor-mode enable masks,
 * priority thresholds, and claim/complete registers.
 */

#include "types.h"
#include "riscv.h"
#include "sched.h"
#include "plic.h"

/* QEMU 'virt' PLIC register layout (base 0x0c000000) */
#define PLIC_PRIORITY(irq)      (PLIC_BASE + (uint64_t)(irq) * 4UL)
#define PLIC_SENABLE(hart)      (PLIC_BASE + 0x2080UL + (uint64_t)(hart) * 0x100UL)
#define PLIC_SPRIORITY(hart)    (PLIC_BASE + 0x201000UL + (uint64_t)(hart) * 0x2000UL)
#define PLIC_SCLAIM(hart)       (PLIC_BASE + 0x201004UL + (uint64_t)(hart) * 0x2000UL)

#define PLIC_REG(addr)          (*(volatile uint32_t *)(uintptr_t)(addr))

void plic_init(void)
{
    /* Set non-zero interrupt priorities (0 disables the IRQ source) */
    PLIC_REG(PLIC_PRIORITY(UART0_IRQ))   = 1U;
    PLIC_REG(PLIC_PRIORITY(VIRTIO0_IRQ)) = 1U;
}

void plic_init_hart(void)
{
    int hart = cpuid();

    /* Enable UART0 and VirtIO0 external interrupts for this hart's S-mode context */
    PLIC_REG(PLIC_SENABLE(hart)) = (1U << UART0_IRQ) | (1U << VIRTIO0_IRQ);

    /* Accept all S-mode external interrupts with priority > 0 */
    PLIC_REG(PLIC_SPRIORITY(hart)) = 0U;
}

int plic_claim(void)
{
    int hart = cpuid();
    return (int)PLIC_REG(PLIC_SCLAIM(hart));
}

void plic_complete(int irq)
{
    int hart = cpuid();
    PLIC_REG(PLIC_SCLAIM(hart)) = (uint32_t)irq;
}
