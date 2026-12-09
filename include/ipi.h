#ifndef RISCV_SMP_IPI_H
#define RISCV_SMP_IPI_H

#include "types.h"

/* Inter-Processor Interrupt (IPI) command reasons */
#define IPI_CMD_TLB_SHOOTDOWN   (1U << 0)
#define IPI_CMD_RESCHEDULE      (1U << 1)

void     ipi_init(void);
void     ipi_send(int target_hart, uint32_t cmd_mask);
void     ipi_broadcast_reschedule(void);

/*
 * Synchronous cross-hart TLB shootdown: triggers sfence.vma on target harts
 * and waits for completion while polling incoming IPIs to prevent deadlock.
 */
void     ipi_tlb_shootdown_mask(uint32_t hart_mask, uintptr_t va, bool flush_all);
void     ipi_tlb_shootdown_all(uintptr_t va, bool flush_all);

void     ipi_handle_interrupt(void);
uint64_t ipi_get_shootdown_count(void);
uint64_t ipi_get_resched_count(void);

#endif /* RISCV_SMP_IPI_H */
