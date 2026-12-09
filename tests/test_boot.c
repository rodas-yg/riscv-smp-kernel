/*
 * tests/test_boot.c
 *
 * Milestone 1 Multi-Hart SMP Boot, Ticket Spinlock Contention, and
 * CLINT/Supervisor Timer Interrupt Self-Test Suite.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "trap.h"
#include "sched.h"

#define SPIN_ITERS_PER_HART 2500U
#define BARRIER_SPIN_LIMIT  50000000UL

static struct spinlock test_lock;
static volatile uint32_t barrier_stage1 = 0;
static volatile uint32_t barrier_stage2 = 0;
static volatile uint32_t barrier_stage3 = 0;
static volatile uint64_t shared_counter = 0;

static void smp_barrier_wait(volatile uint32_t *counter, uint32_t expected)
{
    __atomic_fetch_add(counter, 1U, __ATOMIC_ACQ_REL);
    uint64_t spins = 0;
    while (__atomic_load_n(counter, __ATOMIC_ACQUIRE) < expected) {
        cpu_relax();
        if (++spins > BARRIER_SPIN_LIMIT) {
            kpanic("test_boot: SMP barrier timeout waiting for peer harts");
        }
    }
}

/*
 * Overrides weak kernel_run_tests() in boot/start.c when linked into
 * build/kernel_test.elf. Executed concurrently by all booted harts.
 */
void kernel_run_tests(void)
{
    int hart = cpuid();
    const uint32_t expected_harts = (uint32_t)SMP_HARTS;

    if (hart >= (int)expected_harts) {
        for (;;) {
            wfi();
        }
    }

    if (hart == 0) {
        spin_init(&test_lock, "test_boot_lock");
    }

    /* ---------------------------------------------------------------------
     * Test 1: Multi-hart SMP bring-up and barrier rendezvous
     * --------------------------------------------------------------------- */
    smp_barrier_wait(&barrier_stage1, expected_harts);

    if (hart == 0) {
        uint32_t online = sched_online_harts();
        if (online < expected_harts) {
            kpanic("test_boot: online hart count mismatch");
        }
        kprintf("[PASS] SMP bring-up: %u/%u harts online and synchronized\n",
                online, expected_harts);
    }

    /* ---------------------------------------------------------------------
     * Test 2: Ticket spinlock mutual exclusion under multi-core contention
     * --------------------------------------------------------------------- */
    for (uint32_t i = 0; i < SPIN_ITERS_PER_HART; i++) {
        spin_lock(&test_lock);
        /* Deliberate non-atomic RMW inside critical section to catch races */
        uint64_t cur = shared_counter;
        cpu_relax();
        shared_counter = cur + 1;
        spin_unlock(&test_lock);
    }

    smp_barrier_wait(&barrier_stage2, expected_harts);

    if (hart == 0) {
        uint64_t expected_sum = (uint64_t)expected_harts * SPIN_ITERS_PER_HART;
        if (shared_counter != expected_sum) {
            kprintf("[FAIL] spinlock race: got %lu, expected %lu\n",
                    shared_counter, expected_sum);
            kpanic("test_boot: ticket spinlock mutual exclusion failed");
        }
        kprintf("[PASS] Ticket spinlock stress: %lu atomic critical sections across %u harts\n",
                shared_counter, expected_harts);
    }

    /* ---------------------------------------------------------------------
     * Test 3: S-mode stvec & CLINT timer interrupt delivery on every hart
     * --------------------------------------------------------------------- */
    if (r_stvec() == 0) {
        kpanic("test_boot: stvec not configured on hart");
    }

    intr_on();
    uint64_t wait_loops = 0;
    while (mycpu()->local_ticks < 2) {
        cpu_relax();
        if (++wait_loops > BARRIER_SPIN_LIMIT) {
            kpanic("test_boot: timer interrupt did not fire on hart");
        }
    }
    intr_off();

    smp_barrier_wait(&barrier_stage3, expected_harts);

    if (hart == 0) {
        if (trap_get_ticks() == 0) {
            kpanic("test_boot: global timer ticks did not advance");
        }
        kprintf("[PASS] CLINT->S-mode timer traps verified on all %u harts (global_ticks=%lu)\n",
                expected_harts, trap_get_ticks());
        kprintf("=== ALL BOOT TESTS PASSED ===\n");
        qemu_exit(0);
    }

    for (;;) {
        wfi();
    }
}
