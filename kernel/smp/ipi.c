/*
 * kernel/smp/ipi.c
 *
 * Cross-hart Inter-Processor Interrupt (IPI) delivery via CLINT MSIP and
 * deadlock-free synchronous SMP TLB shootdown engine.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "ipi.h"
#include "sched.h"

#define IPI_SHOOTDOWN_TIMEOUT_SPINS 20000000ULL

struct ipi_hart_mbox {
    uint32_t pending_cmds;
} __attribute__((aligned(64)));

static struct ipi_hart_mbox ipi_mboxes[NCPU];

/* Global serialized TLB shootdown request state */
static uint32_t  shootdown_busy;
static uintptr_t shootdown_va;
static bool      shootdown_flush_all;
static uint32_t  shootdown_ack_mask;
static uint64_t  total_shootdowns;
static uint64_t  total_resched_ipis;

void ipi_init(void)
{
    for (int h = 0; h < NCPU; h++) {
        __atomic_store_n(&ipi_mboxes[h].pending_cmds, 0U, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&shootdown_busy, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&shootdown_va, 0UL, __ATOMIC_RELAXED);
    __atomic_store_n(&shootdown_flush_all, false, __ATOMIC_RELAXED);
    __atomic_store_n(&shootdown_ack_mask, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&total_shootdowns, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&total_resched_ipis, 0ULL, __ATOMIC_RELEASE);
}

void ipi_send(int target_hart, uint32_t cmd_mask)
{
    if (target_hart < 0 || target_hart >= NCPU || cmd_mask == 0U) {
        return;
    }

    if ((cmd_mask & IPI_CMD_RESCHEDULE) != 0U) {
        __atomic_fetch_add(&total_resched_ipis, 1ULL, __ATOMIC_RELAXED);
    }

    __atomic_fetch_or(&ipi_mboxes[target_hart].pending_cmds,
                      cmd_mask,
                      __ATOMIC_SEQ_CST);

    volatile uint32_t *msip = (volatile uint32_t *)CLINT_MSIP(target_hart);
    *msip = 1U;
}

void ipi_broadcast_reschedule(void)
{
    push_off();
    int      me     = cpuid();
    uint32_t online = sched_online_hart_mask();

    for (int h = 0; h < NCPU; h++) {
        if (h != me && (online & (1U << (uint32_t)h)) != 0U) {
            ipi_send(h, IPI_CMD_RESCHEDULE);
        }
    }
    pop_off();
}

void ipi_handle_interrupt(void)
{
    int hart = cpuid();
    if (hart < 0 || hart >= NCPU) {
        return;
    }

    uint32_t cmds = __atomic_exchange_n(&ipi_mboxes[hart].pending_cmds,
                                        0U,
                                        __ATOMIC_ACQ_REL);
    if (cmds == 0U) {
        return;
    }

    if ((cmds & IPI_CMD_TLB_SHOOTDOWN) != 0U) {
        bool      flush_all = __atomic_load_n(&shootdown_flush_all, __ATOMIC_ACQUIRE);
        uintptr_t va        = __atomic_load_n(&shootdown_va, __ATOMIC_ACQUIRE);

        if (flush_all) {
            sfence_vma();
        } else {
            sfence_vma_addr(va);
        }

        __atomic_fetch_or(&shootdown_ack_mask,
                          1U << (uint32_t)hart,
                          __ATOMIC_RELEASE);
    }

    if ((cmds & IPI_CMD_RESCHEDULE) != 0U) {
        /*
         * Reschedule command wakes idle harts from wfi() and prompts trap
         * return paths to check preemption / runnable queue availability.
         */
    }
}

void ipi_tlb_shootdown_mask(uint32_t hart_mask, uintptr_t va, bool flush_all)
{
    push_off();
    int      me     = cpuid();
    uint32_t my_bit = 1U << (uint32_t)me;

    /* Always execute local TLB invalidation on the issuing hart */
    if (flush_all) {
        sfence_vma();
    } else {
        sfence_vma_addr(va);
    }

    uint32_t online      = sched_online_hart_mask();
    uint32_t remote_mask = hart_mask & online & ~my_bit;
    if (remote_mask == 0U) {
        pop_off();
        return;
    }

    /*
     * Serialize cross-hart shootdown issuers with an atomic test-and-set slot,
     * actively polling ipi_handle_interrupt() while spinning so concurrent
     * shootdowns between two or more harts can never deadlock.
     */
    while (__atomic_exchange_n(&shootdown_busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        ipi_handle_interrupt();
        cpu_relax();
    }

    __atomic_store_n(&shootdown_va, va, __ATOMIC_RELAXED);
    __atomic_store_n(&shootdown_flush_all, flush_all, __ATOMIC_RELAXED);
    __atomic_store_n(&shootdown_ack_mask, 0U, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    for (int h = 0; h < NCPU; h++) {
        if ((remote_mask & (1U << (uint32_t)h)) != 0U) {
            ipi_send(h, IPI_CMD_TLB_SHOOTDOWN);
        }
    }

    uint64_t spins = 0ULL;
    while ((__atomic_load_n(&shootdown_ack_mask, __ATOMIC_ACQUIRE) & remote_mask) != remote_mask) {
        ipi_handle_interrupt();
        cpu_relax();
        if (++spins >= IPI_SHOOTDOWN_TIMEOUT_SPINS) {
            break;
        }
    }

    __atomic_fetch_add(&total_shootdowns, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&shootdown_busy, 0U, __ATOMIC_RELEASE);
    pop_off();
}

void ipi_tlb_shootdown_all(uintptr_t va, bool flush_all)
{
    ipi_tlb_shootdown_mask((1U << NCPU) - 1U, va, flush_all);
}

uint64_t ipi_get_shootdown_count(void)
{
    return __atomic_load_n(&total_shootdowns, __ATOMIC_ACQUIRE);
}

uint64_t ipi_get_resched_count(void)
{
    return __atomic_load_n(&total_resched_ipis, __ATOMIC_ACQUIRE);
}
