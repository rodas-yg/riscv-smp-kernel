/*
 * kernel/monitor.c
 *
 * PANOPTICON-RV64 // Bare-Metal Silicon Overseer Telemetry & Command Daemon.
 *
 * Runs as an interactive preemptive kernel thread ("ovsr_daemon") inside the
 * RISC-V SMP work-stealing scheduler. Streams atomic single-line JSON frames
 * (@ARCH, @TELEM, @TASKS, @EVENT) over NS16550A UART0 and dispatches live
 * multi-hart hardware stress directives triggered from serial or web bridge.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "mcs_lock.h"
#include "pmm.h"
#include "kalloc.h"
#include "vm.h"
#include "ipi.h"
#include "rcu.h"
#include "trap.h"
#include "sched.h"
#include "proc.h"
#include "virtio.h"
#include "parallel.h"
#include "monitor.h"

extern struct spinlock   tick_lock;
extern volatile uint64_t global_ticks;
extern const uint8_t     user_initcode[];
extern const size_t      user_initcode_size;
extern pagetable_t       kernel_pagetable;
extern volatile uint32_t hart_irq_flags[NCPU];

/* Linker layout boundaries (linker/virt.ld) & trap vectors (kernel/trap/trap.S) */
extern char _entry[];
extern char _trampoline[];
extern char etext[];
extern char erodata[];
extern char edata[];
extern char __bss_start[];
extern char __bss_end[];
extern char __stacks_start[];
extern char __stacks_end[];
extern char __kernel_end[];
extern void mtrapvec(void);
extern void kernelvec(void);

#define MON_BUF_CAP         6144U
#define MON_CMD_CAP         96U
#define MON_TELEM_TICKS     18UL    /* ~180 ms (5.5 Hz) live telemetry stream */

struct mon_buf {
    char   data[MON_BUF_CAP];
    size_t len;
};

static struct spinlock mon_emit_lock;
static struct mon_buf  g_emit_buf;
static volatile bool   g_stream_enabled = false;
static uint64_t        g_disk_probe_seq = 1ULL;

/* =========================================================================
 * Atomic Single-Call UART JSON Buffer Builder (prevents SMP line interleaving)
 * ========================================================================= */

static void mb_reset(struct mon_buf *b)
{
    b->len      = 0UL;
    b->data[0]  = '\0';
}

static void mb_putc(struct mon_buf *b, char c)
{
    if (b->len + 1UL < MON_BUF_CAP) {
        b->data[b->len++] = c;
        b->data[b->len]   = '\0';
    }
}

static void mb_puts(struct mon_buf *b, const char *s)
{
    if (s == NULL) {
        return;
    }
    while (*s != '\0' && b->len + 1UL < MON_BUF_CAP) {
        b->data[b->len++] = *s++;
    }
    b->data[b->len] = '\0';
}

static void mb_puts_escaped(struct mon_buf *b, const char *s)
{
    if (s == NULL) {
        return;
    }
    while (*s != '\0' && b->len + 2UL < MON_BUF_CAP) {
        char c = *s++;
        if (c == '"' || c == '\\') {
            mb_putc(b, '_');
        } else if ((uint8_t)c < 0x20U || (uint8_t)c > 0x7EU) {
            mb_putc(b, '?');
        } else {
            mb_putc(b, c);
        }
    }
}

static void mb_putu(struct mon_buf *b, uint64_t val)
{
    char tmp[24];
    int  i = 0;
    do {
        tmp[i++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    } while (val != 0ULL);

    while (--i >= 0) {
        mb_putc(b, tmp[i]);
    }
}

static void mb_putd(struct mon_buf *b, int64_t val)
{
    if (val < 0) {
        mb_putc(b, '-');
        mb_putu(b, (uint64_t)(-val));
    } else {
        mb_putu(b, (uint64_t)val);
    }
}

static void mb_puthex(struct mon_buf *b, uint64_t val, int pad_digits)
{
    static const char hex[] = "0123456789abcdef";
    char tmp[20];
    int  i = 0;
    do {
        tmp[i++] = hex[val & 0xFULL];
        val >>= 4U;
    } while (val != 0ULL);

    while (i < pad_digits && i < 16) {
        tmp[i++] = '0';
    }
    while (--i >= 0) {
        mb_putc(b, tmp[i]);
    }
}

static void mon_sleep_ticks(uint64_t delta)
{
    if (delta == 0ULL) {
        delta = 1ULL;
    }
    uint64_t start = trap_get_ticks();
    spin_lock(&tick_lock);
    while (trap_get_ticks() - start < delta) {
        sched_sleep((void *)&global_ticks, &tick_lock);
    }
    spin_unlock(&tick_lock);
}

static void mon_reap_orphan_users(void)
{
    struct task *table = sched_get_task_table();
    bool has_zombie_orphan = false;

    for (int i = 0; i < MAX_TASKS; i++) {
        if (table[i].is_user &&
            table[i].parent == NULL &&
            table[i].state == TASK_ZOMBIE) {
            has_zombie_orphan = true;
            break;
        }
    }

    if (has_zombie_orphan) {
        int st = 0;
        (void)proc_wait_kernel(-1, &st);
    }
}

/* =========================================================================
 * @TELEM & @TASKS Snapshot Serializers
 * ========================================================================= */

static const char *task_state_str(enum task_state st)
{
    switch (st) {
    case TASK_EMBRYO:   return "EMBRYO";
    case TASK_RUNNABLE: return "RUNNABLE";
    case TASK_RUNNING:  return "RUNNING";
    case TASK_SLEEPING: return "SLEEPING";
    case TASK_ZOMBIE:   return "ZOMBIE";
    default:            return "UNUSED";
    }
}

static void mon_emit_telemetry(void)
{
    struct pmm_stats             pstats;
    struct kalloc_detailed_stats kstats;
    struct rcu_snapshot          rsnap;
    struct virtio_blk_stats      vstats;
    struct sched_hart_snapshot   hsnaps[NCPU];

    pmm_get_stats(&pstats);
    kalloc_get_detailed_stats(&kstats);
    rcu_get_snapshot(&rsnap);
    virtio_blk_get_stats(&vstats);
    sched_get_hart_snapshots(hsnaps, NCPU);

    struct task *table = sched_get_task_table();
    uint32_t cnt_run = 0U, cnt_rdy = 0U, cnt_slp = 0U, cnt_zmb = 0U, cnt_usr = 0U;
    for (int i = 0; i < MAX_TASKS; i++) {
        enum task_state st = __atomic_load_n(&table[i].state, __ATOMIC_RELAXED);
        if (st == TASK_UNUSED) {
            continue;
        }
        if (st == TASK_RUNNING)  cnt_run++;
        if (st == TASK_RUNNABLE) cnt_rdy++;
        if (st == TASK_SLEEPING) cnt_slp++;
        if (st == TASK_ZOMBIE)   cnt_zmb++;
        if (table[i].is_user)    cnt_usr++;
    }

    uint64_t total_sw = 0ULL;
    uint64_t total_st = 0ULL;
    uint32_t online_n = sched_online_harts();
    int hart_limit    = (int)((online_n > (uint32_t)SMP_HARTS) ? online_n : (uint32_t)SMP_HARTS);
    if (hart_limit > NCPU) {
        hart_limit = NCPU;
    }

    uintptr_t h_kstack[NCPU];
    uint32_t  h_slice[NCPU];
    uintptr_t h_pt[NCPU];
    uint32_t  h_irq[NCPU];

    for (int h = 0; h < hart_limit; h++) {
        total_sw += hsnaps[h].ctx_switches;
        total_st += hsnaps[h].steals_done;

        const struct task *cur_t = NULL;
        if (hsnaps[h].current_tid > 0) {
            for (int i = 0; i < MAX_TASKS; i++) {
                enum task_state st = __atomic_load_n(&table[i].state, __ATOMIC_RELAXED);
                if (st != TASK_UNUSED && table[i].tid == hsnaps[h].current_tid) {
                    cur_t = &table[i];
                    break;
                }
            }
        }

        if (cur_t != NULL && cur_t->kstack_base != 0UL) {
            h_kstack[h] = cur_t->kstack_base;
        } else {
            h_kstack[h] = (uintptr_t)__stacks_start + (uintptr_t)h * (uintptr_t)TASK_KSTACK_SIZE;
        }

        h_slice[h] = (cur_t != NULL)
                     ? __atomic_load_n(&cur_t->slice_ticks, __ATOMIC_RELAXED)
                     : 0U;

        if (cur_t != NULL && cur_t->is_user && cur_t->pagetable != NULL) {
            h_pt[h] = (uintptr_t)cur_t->pagetable;
        } else {
            h_pt[h] = (uintptr_t)kernel_pagetable;
        }

        h_irq[h] = __atomic_load_n(&hart_irq_flags[h], __ATOMIC_RELAXED);
    }

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);

    mb_puts(b, "@TELEM {");
    mb_puts(b, "\"ticks\":");          mb_putu(b, trap_get_ticks());
    mb_puts(b, ",\"cycles\":");        mb_putu(b, r_cycle());
    mb_puts(b, ",\"mtime\":");         mb_putu(b, r_time());
    mb_puts(b, ",\"online_harts\":");  mb_putu(b, online_n);
    mb_puts(b, ",\"online_mask\":");   mb_putu(b, sched_online_hart_mask());
    mb_puts(b, ",\"satp\":\"0x");      mb_puthex(b, r_satp(), 16);    mb_putc(b, '"');
    mb_puts(b, ",\"sstatus\":\"0x");   mb_puthex(b, r_sstatus(), 16); mb_putc(b, '"');
    mb_puts(b, ",\"sie\":\"0x");       mb_puthex(b, r_sie(), 4);      mb_putc(b, '"');
    mb_puts(b, ",\"stvec\":\"0x");     mb_puthex(b, r_stvec(), 16);   mb_putc(b, '"');
    mb_puts(b, ",\"cow_faults\":");    mb_putu(b, vm_get_cow_fault_count());
    mb_puts(b, ",\"tlb_shootdowns\":");mb_putu(b, ipi_get_shootdown_count());
    mb_puts(b, ",\"resched_ipis\":");  mb_putu(b, ipi_get_resched_count());
    mb_puts(b, ",\"ctx_switches\":");  mb_putu(b, total_sw);
    mb_puts(b, ",\"steals\":");        mb_putu(b, total_st);

    /* PMM Binary Buddy */
    mb_puts(b, ",\"pmm\":{\"total\":"); mb_putu(b, pstats.total_pages);
    mb_puts(b, ",\"free\":");           mb_putu(b, pstats.free_pages);
    mb_puts(b, ",\"orders\":[");
    for (uint32_t o = 0; o <= PMM_MAX_ORDER; o++) {
        if (o > 0U) mb_putc(b, ',');
        mb_putu(b, pstats.order_free_blocks[o]);
    }
    mb_puts(b, "]}");

    /* Per-CPU Magazine & Size-Class Slab */
    mb_puts(b, ",\"kalloc\":{\"hits\":"); mb_putu(b, kstats.cpu_fast_hits);
    mb_puts(b, ",\"refills\":");          mb_putu(b, kstats.slab_refills);
    mb_puts(b, ",\"active\":");           mb_putu(b, kstats.active_objects);
    mb_puts(b, ",\"slab_free\":[");
    for (uint32_t c = 0; c < KALLOC_NUM_CLASSES; c++) {
        if (c > 0U) mb_putc(b, ',');
        mb_putu(b, kstats.slab_free[c]);
    }
    mb_puts(b, "],\"mags\":[");
    for (int h = 0; h < hart_limit; h++) {
        if (h > 0) mb_putc(b, ',');
        mb_putc(b, '[');
        for (uint32_t c = 0; c < KALLOC_NUM_CLASSES; c++) {
            if (c > 0U) mb_putc(b, ',');
            mb_putu(b, kstats.mag_counts[h][c]);
        }
        mb_putc(b, ']');
    }
    mb_puts(b, "]}");

    /* Epoch RCU */
    mb_puts(b, ",\"rcu\":{\"gp\":");       mb_putu(b, rsnap.completed_gp);
    mb_puts(b, ",\"req_gp\":");            mb_putu(b, rsnap.requested_gp);
    mb_puts(b, ",\"active\":");            mb_putu(b, rsnap.gp_active ? 1U : 0U);
    mb_puts(b, ",\"target_mask\":");       mb_putu(b, rsnap.gp_target_mask);
    mb_puts(b, ",\"qs_mask\":");           mb_putu(b, rsnap.gp_qs_mask);
    mb_puts(b, ",\"pending_mask\":");      mb_putu(b, rsnap.pending_mask);
    mb_putc(b, '}');

    /* VirtIO-MMIO Block Device */
    mb_puts(b, ",\"virtio\":{\"present\":"); mb_putu(b, vstats.present ? 1U : 0U);
    mb_puts(b, ",\"reads\":");               mb_putu(b, vstats.reads);
    mb_puts(b, ",\"writes\":");              mb_putu(b, vstats.writes);
    mb_puts(b, ",\"irqs\":");                mb_putu(b, vstats.irqs);
    mb_puts(b, ",\"last_sector\":");         mb_putu(b, vstats.last_sector);
    mb_puts(b, ",\"inflight\":");            mb_putu(b, vstats.inflight_mask);
    mb_putc(b, '}');

    /* Task summary */
    mb_puts(b, ",\"task_counts\":{\"running\":"); mb_putu(b, cnt_run);
    mb_puts(b, ",\"runnable\":");                 mb_putu(b, cnt_rdy);
    mb_puts(b, ",\"sleeping\":");                 mb_putu(b, cnt_slp);
    mb_puts(b, ",\"zombie\":");                   mb_putu(b, cnt_zmb);
    mb_puts(b, ",\"user\":");                     mb_putu(b, cnt_usr);
    mb_putc(b, '}');

    /* Per-hart details + circular runqueue deque preview */
    mb_puts(b, ",\"harts\":[");
    for (int h = 0; h < hart_limit; h++) {
        if (h > 0) mb_putc(b, ',');
        mb_puts(b, "{\"id\":");       mb_putd(b, h);
        mb_puts(b, ",\"online\":");   mb_putu(b, hsnaps[h].online ? 1U : 0U);
        mb_puts(b, ",\"noff\":");     mb_putd(b, hsnaps[h].noff);
        mb_puts(b, ",\"ticks\":");    mb_putu(b, hsnaps[h].local_ticks);
        mb_puts(b, ",\"sw\":");       mb_putu(b, hsnaps[h].ctx_switches);
        mb_puts(b, ",\"steals\":");   mb_putu(b, hsnaps[h].steals_done);
        mb_puts(b, ",\"rq\":");       mb_putu(b, hsnaps[h].rq_count);
        mb_puts(b, ",\"tid\":");      mb_putd(b, hsnaps[h].current_tid);
        mb_puts(b, ",\"user\":");     mb_putu(b, hsnaps[h].current_is_user ? 1U : 0U);
        mb_puts(b, ",\"task\":\"");
        if (hsnaps[h].current_tid > 0 && hsnaps[h].current_name[0] != '\0') {
            mb_puts_escaped(b, hsnaps[h].current_name);
        } else {
            mb_puts(b, "WFI_IDLE");
        }
        mb_putc(b, '"');
        mb_puts(b, ",\"rcu_depth\":"); mb_putd(b, rsnap.read_depth[h]);
        mb_puts(b, ",\"rcu_qs\":");    mb_putu(b, rsnap.qs_seen_gp[h]);
        mb_puts(b, ",\"khits\":");     mb_putu(b, kstats.per_hart_hits[h]);
        mb_puts(b, ",\"rq_tids\":[");
        uint32_t pv = (hsnaps[h].rq_count < SCHED_SNAP_RQ_PREVIEW)
                      ? hsnaps[h].rq_count : SCHED_SNAP_RQ_PREVIEW;
        for (uint32_t q = 0; q < pv; q++) {
            if (q > 0U) mb_putc(b, ',');
            mb_putd(b, hsnaps[h].rq_tids[q]);
        }
        mb_putc(b, ']');
        mb_puts(b, ",\"kstack\":\"0x"); mb_puthex(b, h_kstack[h], 8); mb_putc(b, '"');
        mb_puts(b, ",\"slice\":");      mb_putu(b, h_slice[h]);
        mb_puts(b, ",\"pt\":\"0x");     mb_puthex(b, h_pt[h], 8);     mb_putc(b, '"');
        mb_puts(b, ",\"irq_flags\":");  mb_putu(b, h_irq[h]);
        mb_putc(b, '}');
    }
    mb_puts(b, "]}\n");

    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);
}

static void mon_emit_arch(void)
{
    uint32_t online_n = sched_online_harts();

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);

    mb_puts(b, "@ARCH {");
    mb_puts(b, "\"isa\":\"RV64GC (IMAFDC_Zicsr_Zifencei)\"");
    mb_puts(b, ",\"mmu\":\"Sv39 (3-Level, 39-bit VA, 56-bit PA)\"");
    mb_puts(b, ",\"machine\":\"QEMU riscv64 virt (MTTCG, -bios none)\"");
    mb_puts(b, ",\"smp_harts\":");       mb_putu(b, online_n);
    mb_puts(b, ",\"ncpu_max\":");        mb_putu(b, NCPU);
    mb_puts(b, ",\"quantum_ticks\":");   mb_putu(b, SCHED_QUANTUM_TICKS);
    mb_puts(b, ",\"page_size\":");       mb_putu(b, PAGE_SIZE);
    mb_puts(b, ",\"kstack_size\":");     mb_putu(b, TASK_KSTACK_SIZE);
    mb_puts(b, ",\"mcs_align\":64");
    mb_puts(b, ",\"buddy_max_order\":"); mb_putu(b, PMM_MAX_ORDER);
    mb_puts(b, ",\"slab_classes\":[16,32,64,128,256,512,1024,2048]");
    mb_puts(b, ",\"syscalls_count\":12");

    mb_puts(b, ",\"csrs\":{");
    mb_puts(b, "\"satp\":\"0x");       mb_puthex(b, r_satp(), 16);                       mb_putc(b, '"');
    mb_puts(b, ",\"sstatus\":\"0x");   mb_puthex(b, r_sstatus(), 16);                    mb_putc(b, '"');
    mb_puts(b, ",\"sie\":\"0x");       mb_puthex(b, r_sie(), 4);                         mb_putc(b, '"');
    mb_puts(b, ",\"stvec\":\"0x");     mb_puthex(b, r_stvec(), 16);                      mb_putc(b, '"');
    mb_puts(b, ",\"mtrapvec\":\"0x");  mb_puthex(b, (uint64_t)(uintptr_t)mtrapvec, 16);  mb_putc(b, '"');
    mb_puts(b, ",\"kernelvec\":\"0x"); mb_puthex(b, (uint64_t)(uintptr_t)kernelvec, 16); mb_putc(b, '"');
    mb_putc(b, '}');

    mb_puts(b, ",\"memmap\":{");
    mb_puts(b, "\"finisher\":\"0x");       mb_puthex(b, QEMU_TEST_FINISHER, 8);                  mb_putc(b, '"');
    mb_puts(b, ",\"clint\":\"0x");         mb_puthex(b, CLINT_BASE, 8);                          mb_putc(b, '"');
    mb_puts(b, ",\"plic\":\"0x");          mb_puthex(b, PLIC_BASE, 8);                           mb_putc(b, '"');
    mb_puts(b, ",\"uart0\":\"0x");         mb_puthex(b, UART0_BASE, 8);                          mb_putc(b, '"');
    mb_puts(b, ",\"virtio0\":\"0x");       mb_puthex(b, VIRTIO0_BASE, 8);                        mb_putc(b, '"');
    mb_puts(b, ",\"kernbase\":\"0x");      mb_puthex(b, (uint64_t)(uintptr_t)_entry, 8);         mb_putc(b, '"');
    mb_puts(b, ",\"trampoline_pa\":\"0x"); mb_puthex(b, (uint64_t)(uintptr_t)_trampoline, 8);    mb_putc(b, '"');
    mb_puts(b, ",\"etext\":\"0x");         mb_puthex(b, (uint64_t)(uintptr_t)etext, 8);          mb_putc(b, '"');
    mb_puts(b, ",\"erodata\":\"0x");       mb_puthex(b, (uint64_t)(uintptr_t)erodata, 8);        mb_putc(b, '"');
    mb_puts(b, ",\"edata\":\"0x");         mb_puthex(b, (uint64_t)(uintptr_t)edata, 8);          mb_putc(b, '"');
    mb_puts(b, ",\"bss_start\":\"0x");     mb_puthex(b, (uint64_t)(uintptr_t)__bss_start, 8);    mb_putc(b, '"');
    mb_puts(b, ",\"bss_end\":\"0x");       mb_puthex(b, (uint64_t)(uintptr_t)__bss_end, 8);      mb_putc(b, '"');
    mb_puts(b, ",\"stacks_start\":\"0x");  mb_puthex(b, (uint64_t)(uintptr_t)__stacks_start, 8); mb_putc(b, '"');
    mb_puts(b, ",\"stacks_end\":\"0x");    mb_puthex(b, (uint64_t)(uintptr_t)__stacks_end, 8);   mb_putc(b, '"');
    mb_puts(b, ",\"kernel_end\":\"0x");    mb_puthex(b, (uint64_t)(uintptr_t)__kernel_end, 8);   mb_putc(b, '"');
    mb_puts(b, ",\"phystop\":\"0x");       mb_puthex(b, PHYSTOP, 8);                             mb_putc(b, '"');
    mb_puts(b, ",\"trapframe_va\":\"0x");  mb_puthex(b, TRAPFRAME, 8);                           mb_putc(b, '"');
    mb_puts(b, ",\"trampoline_va\":\"0x"); mb_puthex(b, TRAMPOLINE, 8);                          mb_putc(b, '"');
    mb_puts(b, ",\"maxva\":\"0x");         mb_puthex(b, MAXVA, 8);                               mb_putc(b, '"');
    mb_putc(b, '}');

    mb_puts(b, ",\"irqs\":{\"virtio0\":"); mb_putu(b, VIRTIO0_IRQ);
    mb_puts(b, ",\"uart0\":");             mb_putu(b, UART0_IRQ);
    mb_puts(b, ",\"timer_cycles\":");      mb_putu(b, TIMER_INTERVAL_CYCLES);
    mb_puts(b, "}}\n");

    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);
}

static void mon_emit_tasks(void)
{
    struct task *table = sched_get_task_table();

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@TASKS [");

    bool first = true;
    for (int i = 0; i < MAX_TASKS; i++) {
        enum task_state st = __atomic_load_n(&table[i].state, __ATOMIC_RELAXED);
        if (st == TASK_UNUSED) {
            continue;
        }
        if (!first) {
            mb_putc(b, ',');
        }
        first = false;

        mb_puts(b, "{\"tid\":");    mb_putd(b, table[i].tid);
        mb_puts(b, ",\"name\":\""); mb_puts_escaped(b, table[i].name); mb_putc(b, '"');
        mb_puts(b, ",\"state\":\"");mb_puts(b, task_state_str(st));    mb_putc(b, '"');
        mb_puts(b, ",\"hart\":");   mb_putd(b, table[i].last_hart);
        mb_puts(b, ",\"user\":");   mb_putu(b, table[i].is_user ? 1U : 0U);
        mb_puts(b, ",\"runs\":");   mb_putu(b, table[i].run_count);
        mb_puts(b, ",\"stolen\":"); mb_putu(b, table[i].stolen_count);
        mb_puts(b, ",\"sz\":");     mb_putu(b, table[i].sz);
        mb_putc(b, '}');
    }
    mb_puts(b, "]\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);
}

/* =========================================================================
 * Directive 1: Work-Stealing Swarm ("steal")
 * Enqueues 16 multi-slice compute kthreads onto Hart 0's runqueue so peer
 * harts dynamically steal from Hart 0's deque tail across live telemetry.
 * ========================================================================= */

#define SWARM_MAX_WORKERS   16
static volatile uint32_t g_swarm_done = 0U;
static volatile uint64_t g_swarm_sink = 0ULL;

static void swarm_worker_fn(void *arg)
{
    uint64_t id  = (uint64_t)(uintptr_t)arg;
    uint64_t acc = 0x9E3779B97F4A7C15ULL ^ (id * 0x100000001B3ULL);

    for (uint32_t wave = 0; wave < 24U; wave++) {
        for (uint32_t spin = 0; spin < 45000U; spin++) {
            acc ^= (acc << 13) ^ (acc >> 7) ^ (spin + wave);
            cpu_relax();
        }
        sched_yield();
    }

    __atomic_fetch_xor(&g_swarm_sink, acc, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_swarm_done, 1U, __ATOMIC_ACQ_REL);
    kthread_exit(0);
}

static void cmd_run_steal(void)
{
    struct sched_stats before, after;
    sched_get_stats(&before);

    __atomic_store_n(&g_swarm_done, 0U, __ATOMIC_RELEASE);
    uint64_t c0 = r_cycle();

    int tids[SWARM_MAX_WORKERS];
    uint32_t spawned = 0U;
    for (int i = 0; i < SWARM_MAX_WORKERS; i++) {
        tids[i] = kthread_create_on(0, swarm_worker_fn, (void *)(uintptr_t)i, "steal_drone");
        if (tids[i] >= 0) {
            spawned++;
        }
    }

    kprintf("[overseer] DIRECTIVE::STEAL_SWARM -> injected %u drones onto HART-0 deque\n", spawned);
    mon_emit_telemetry();
    mon_emit_tasks();

    while (__atomic_load_n(&g_swarm_done, __ATOMIC_ACQUIRE) < spawned) {
        mon_sleep_ticks(4UL);
        if (__atomic_load_n(&g_stream_enabled, __ATOMIC_RELAXED)) {
            mon_emit_telemetry();
        }
    }

    for (int i = 0; i < SWARM_MAX_WORKERS; i++) {
        if (tids[i] >= 0) {
            int st = 0;
            (void)kthread_join(tids[i], &st);
        }
    }

    uint64_t cyc = r_cycle() - c0;
    sched_get_stats(&after);

    uint64_t steals_delta = after.total_steals - before.total_steals;
    uint64_t sw_delta     = after.total_ctx_switches - before.total_ctx_switches;
    uint32_t online_n     = sched_online_harts();

    kprintf("[overseer] STEAL_SWARM complete: steals=+%lu ctx_sw=+%lu cycles=%lu\n",
            steals_delta, sw_delta, cyc);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"steal\",\"workers\":"); mb_putu(b, spawned);
    mb_puts(b, ",\"steals_delta\":");                      mb_putu(b, steals_delta);
    mb_puts(b, ",\"sw_delta\":");                          mb_putu(b, sw_delta);
    mb_puts(b, ",\"cycles\":");                            mb_putu(b, cyc);
    mb_puts(b, ",\"per_hart_steals\":[");
    for (uint32_t h = 0; h < online_n && h < NCPU; h++) {
        if (h > 0U) mb_putc(b, ',');
        mb_putu(b, after.per_hart_steals[h] - before.per_hart_steals[h]);
    }
    mb_puts(b, "]}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    mon_emit_telemetry();
}

/* =========================================================================
 * Directive 2: Contention Crucible — Ticket vs. MCS Queue Lock ("lockwar")
 * ========================================================================= */

#define LOCKWAR_ITERS 5000U
static struct spinlock   lw_ticket;
static struct mcs_lock   lw_mcs;
static volatile uint32_t lw_ready  = 0U;
static volatile uint32_t lw_go     = 0U;
static volatile uint64_t lw_t_cnt  = 0ULL;
static volatile uint64_t lw_m_cnt  = 0ULL;

static void lockwar_ticket_fn(void *arg)
{
    (void)arg;
    __atomic_fetch_add(&lw_ready, 1U, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&lw_go, __ATOMIC_ACQUIRE) == 0U) {
        cpu_relax();
    }
    for (uint32_t i = 0; i < LOCKWAR_ITERS; i++) {
        spin_lock(&lw_ticket);
        lw_t_cnt = lw_t_cnt + 1ULL;
        cpu_relax();
        spin_unlock(&lw_ticket);
    }
    kthread_exit(0);
}

static void lockwar_mcs_fn(void *arg)
{
    (void)arg;
    __atomic_fetch_add(&lw_ready, 1U, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&lw_go, __ATOMIC_ACQUIRE) == 0U) {
        cpu_relax();
    }
    for (uint32_t i = 0; i < LOCKWAR_ITERS; i++) {
        struct mcs_node local_node;
        mcs_lock(&lw_mcs, &local_node);
        lw_m_cnt = lw_m_cnt + 1ULL;
        cpu_relax();
        mcs_unlock(&lw_mcs, &local_node);
    }
    kthread_exit(0);
}

static void cmd_run_lockwar(void)
{
    uint32_t online = sched_online_harts();
    if (online > NCPU) {
        online = NCPU;
    }

    spin_init(&lw_ticket, "crucible_ticket");
    mcs_init(&lw_mcs, "crucible_mcs");

    int tids[NCPU];

    /* Phase A: FIFO Ticket Spinlock */
    lw_t_cnt = 0ULL;
    __atomic_store_n(&lw_ready, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&lw_go, 0U, __ATOMIC_RELEASE);

    uint32_t spawned_t = 0U;
    for (uint32_t h = 0; h < online; h++) {
        tids[h] = kthread_create_on((int)h, lockwar_ticket_fn, NULL, "ticket_war");
        if (tids[h] >= 0) spawned_t++;
    }
    while (__atomic_load_n(&lw_ready, __ATOMIC_ACQUIRE) < spawned_t) {
        sched_yield();
    }
    uint64_t t0 = r_cycle();
    __atomic_store_n(&lw_go, 1U, __ATOMIC_RELEASE);
    for (uint32_t h = 0; h < online; h++) {
        if (tids[h] >= 0) (void)kthread_join(tids[h], NULL);
    }
    uint64_t ticket_cyc = r_cycle() - t0;

    /* Phase B: Cache-Local 64B MCS Queue Lock */
    lw_m_cnt = 0ULL;
    __atomic_store_n(&lw_ready, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&lw_go, 0U, __ATOMIC_RELEASE);

    uint32_t spawned_m = 0U;
    for (uint32_t h = 0; h < online; h++) {
        tids[h] = kthread_create_on((int)h, lockwar_mcs_fn, NULL, "mcs_war");
        if (tids[h] >= 0) spawned_m++;
    }
    while (__atomic_load_n(&lw_ready, __ATOMIC_ACQUIRE) < spawned_m) {
        sched_yield();
    }
    uint64_t m0 = r_cycle();
    __atomic_store_n(&lw_go, 1U, __ATOMIC_RELEASE);
    for (uint32_t h = 0; h < online; h++) {
        if (tids[h] >= 0) (void)kthread_join(tids[h], NULL);
    }
    uint64_t mcs_cyc = r_cycle() - m0;

    uint64_t total_ops = (uint64_t)spawned_m * (uint64_t)LOCKWAR_ITERS;
    kprintf("[overseer] LOCK_CRUCIBLE complete: ops=%lu ticket_cyc=%lu mcs_cyc=%lu\n",
            total_ops, ticket_cyc, mcs_cyc);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"lockwar\",\"harts\":"); mb_putu(b, online);
    mb_puts(b, ",\"ops\":");                               mb_putu(b, total_ops);
    mb_puts(b, ",\"ticket_cyc\":");                        mb_putu(b, ticket_cyc);
    mb_puts(b, ",\"mcs_cyc\":");                           mb_putu(b, mcs_cyc);
    mb_puts(b, "}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    mon_emit_telemetry();
}

/* =========================================================================
 * Directive 3: Epoch RCU Grace-Period Purge ("rcu")
 * ========================================================================= */

#define MON_RCU_READERS  12
#define MON_RCU_ITERS    300U
#define MON_RCU_EPOCHS   14U
#define MON_RCU_LIVE     0x5243554F56535231ULL
#define MON_RCU_DEAD     0xDEADDEADDEADDEADULL

struct mon_rcu_obj {
    volatile uint64_t magic;
    uint64_t          epoch;
    uint64_t          seal;
    struct rcu_head   rcu;
};

static struct mon_rcu_obj *volatile g_mon_rcu_ptr   = NULL;
static volatile uint64_t            g_mon_rcu_reads = 0ULL;
static volatile uint64_t            g_mon_rcu_sync  = 0ULL;
static volatile uint64_t            g_mon_rcu_async = 0ULL;
static volatile uint32_t            g_mon_rcu_done  = 0U;

static void mon_rcu_cb(void *arg)
{
    struct mon_rcu_obj *old = (struct mon_rcu_obj *)arg;
    if (old != NULL && old->magic == MON_RCU_LIVE) {
        old->magic = MON_RCU_DEAD;
        kfree(old);
        __atomic_fetch_add(&g_mon_rcu_async, 1ULL, __ATOMIC_ACQ_REL);
    }
}

static void mon_rcu_reader_fn(void *arg)
{
    (void)arg;
    for (uint32_t i = 0; i < MON_RCU_ITERS; i++) {
        rcu_read_lock();
        struct mon_rcu_obj *o = rcu_dereference(g_mon_rcu_ptr);
        if (o != NULL) {
            if (o->magic != MON_RCU_LIVE || o->seal != (o->epoch ^ 0xA5A55A5AA5A55A5AULL)) {
                kpanic("overseer rcu: grace-period safety invariant violated");
            }
            for (uint32_t s = 0; s < 1200U; s++) {
                cpu_relax();
            }
        }
        rcu_read_unlock();

        if ((i & 7U) == 7U) {
            rcu_note_quiescent_state();
            rcu_process_callbacks();
            sched_yield();
        }
    }
    __atomic_fetch_add(&g_mon_rcu_reads, MON_RCU_ITERS, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&g_mon_rcu_done, 1U, __ATOMIC_ACQ_REL);
    kthread_exit(0);
}

static void mon_rcu_writer_fn(void *arg)
{
    (void)arg;
    for (uint64_t ep = 2ULL; ep < 2ULL + MON_RCU_EPOCHS; ep++) {
        struct mon_rcu_obj *next = (struct mon_rcu_obj *)kzalloc(sizeof(*next));
        if (next == NULL) {
            break;
        }
        next->magic = MON_RCU_LIVE;
        next->epoch = ep;
        next->seal  = ep ^ 0xA5A55A5AA5A55A5AULL;

        struct mon_rcu_obj *old = g_mon_rcu_ptr;
        rcu_assign_pointer(g_mon_rcu_ptr, next);

        if ((ep & 1ULL) == 0ULL) {
            synchronize_rcu();
            if (old != NULL) {
                old->magic = MON_RCU_DEAD;
                kfree(old);
                __atomic_fetch_add(&g_mon_rcu_sync, 1ULL, __ATOMIC_ACQ_REL);
            }
        } else if (old != NULL) {
            call_rcu(&old->rcu, mon_rcu_cb, old);
        }

        rcu_process_callbacks();
        mon_sleep_ticks(1UL);
    }

    synchronize_rcu();
    rcu_process_callbacks();
    __atomic_fetch_add(&g_mon_rcu_done, 1U, __ATOMIC_ACQ_REL);
    kthread_exit(0);
}

static void cmd_run_rcu(void)
{
    uint64_t gp0 = rcu_get_gp_seq();
    uint64_t c0  = r_cycle();

    __atomic_store_n(&g_mon_rcu_reads, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mon_rcu_sync, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mon_rcu_async, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mon_rcu_done, 0U, __ATOMIC_RELEASE);

    struct mon_rcu_obj *init_obj = (struct mon_rcu_obj *)kzalloc(sizeof(*init_obj));
    if (init_obj == NULL) {
        kprintf("[overseer] RCU alloc failed\n");
        return;
    }
    init_obj->magic = MON_RCU_LIVE;
    init_obj->epoch = 1ULL;
    init_obj->seal  = 1ULL ^ 0xA5A55A5AA5A55A5AULL;
    rcu_assign_pointer(g_mon_rcu_ptr, init_obj);

    int r_tids[MON_RCU_READERS];
    uint32_t expected = 0U;
    for (int i = 0; i < MON_RCU_READERS; i++) {
        r_tids[i] = kthread_create(mon_rcu_reader_fn, NULL, "rcu_scanner");
        if (r_tids[i] >= 0) expected++;
    }
    int w_tid = kthread_create(mon_rcu_writer_fn, NULL, "rcu_mutator");
    if (w_tid >= 0) expected++;

    while (__atomic_load_n(&g_mon_rcu_done, __ATOMIC_ACQUIRE) < expected) {
        mon_sleep_ticks(3UL);
        if (__atomic_load_n(&g_stream_enabled, __ATOMIC_RELAXED)) {
            mon_emit_telemetry();
        }
    }

    if (w_tid >= 0) (void)kthread_join(w_tid, NULL);
    for (int i = 0; i < MON_RCU_READERS; i++) {
        if (r_tids[i] >= 0) (void)kthread_join(r_tids[i], NULL);
    }

    struct mon_rcu_obj *tail_obj = g_mon_rcu_ptr;
    rcu_assign_pointer(g_mon_rcu_ptr, NULL);
    synchronize_rcu();
    rcu_process_callbacks();
    if (tail_obj != NULL) {
        tail_obj->magic = MON_RCU_DEAD;
        kfree(tail_obj);
    }

    uint64_t gp1 = rcu_get_gp_seq();
    uint64_t cyc = r_cycle() - c0;

    kprintf("[overseer] RCU_PURGE complete: gp %lu->%lu reads=%lu sync=%lu async=%lu\n",
            gp0, gp1, g_mon_rcu_reads, g_mon_rcu_sync, g_mon_rcu_async);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"rcu\",\"readers\":"); mb_putu(b, MON_RCU_READERS);
    mb_puts(b, ",\"epochs\":");                          mb_putu(b, MON_RCU_EPOCHS);
    mb_puts(b, ",\"gp_start\":");                        mb_putu(b, gp0);
    mb_puts(b, ",\"gp_end\":");                          mb_putu(b, gp1);
    mb_puts(b, ",\"reads\":");                           mb_putu(b, g_mon_rcu_reads);
    mb_puts(b, ",\"sync_reclaimed\":");                  mb_putu(b, g_mon_rcu_sync);
    mb_puts(b, ",\"async_reclaimed\":");                 mb_putu(b, g_mon_rcu_async);
    mb_puts(b, ",\"cycles\":");                          mb_putu(b, cyc);
    mb_puts(b, "}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    mon_emit_telemetry();
}

/* =========================================================================
 * Directive 4: Cross-Hart CLINT MSIP TLB Shootdown Blitz ("tlb")
 * ========================================================================= */

static void tlb_blitz_worker(void *arg)
{
    uint64_t id   = (uint64_t)(uintptr_t)arg;
    uint32_t mask = sched_online_hart_mask();
    for (uint32_t i = 0; i < 12U; i++) {
        uintptr_t va = KERNBASE + ((id * 32ULL + i) * PAGE_SIZE);
        if ((i & 3U) == 0U) {
            ipi_tlb_shootdown_all(va, true);
        } else {
            ipi_tlb_shootdown_mask(mask, va, false);
        }
        sched_yield();
    }
    kthread_exit(0);
}

static void cmd_run_tlb(void)
{
    uint32_t online = sched_online_harts();
    if (online > NCPU) online = NCPU;

    uint64_t sd0 = ipi_get_shootdown_count();
    uint64_t c0  = r_cycle();

    int tids[NCPU];
    for (uint32_t h = 0; h < online; h++) {
        tids[h] = kthread_create_on((int)h, tlb_blitz_worker, (void *)(uintptr_t)h, "tlb_shooter");
    }
    for (uint32_t h = 0; h < online; h++) {
        if (tids[h] >= 0) (void)kthread_join(tids[h], NULL);
    }

    uint64_t sd1   = ipi_get_shootdown_count();
    uint64_t delta = sd1 - sd0;
    uint64_t cyc   = r_cycle() - c0;

    kprintf("[overseer] TLB_SHOOTDOWN_BLITZ complete: +%lu remote sfence.vma shootdowns (%lu cyc)\n",
            delta, cyc);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"tlb\",\"harts\":");       mb_putu(b, online);
    mb_puts(b, ",\"shootdowns_delta\":");                    mb_putu(b, delta);
    mb_puts(b, ",\"total_shootdowns\":");                    mb_putu(b, sd1);
    mb_puts(b, ",\"cycles\":");                              mb_putu(b, cyc);
    mb_puts(b, ",\"sample_va\":\"0x");                       mb_puthex(b, KERNBASE + 0x24000ULL, 8);
    mb_puts(b, "\"}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    mon_emit_telemetry();
}

/* =========================================================================
 * Directive 5: User-Mode Clone & Copy-on-Write Page Fault ("cow")
 * ========================================================================= */

static void cmd_run_cow(void)
{
    if (user_initcode_size == 0UL) {
        kprintf("[overseer] CoW user payload empty\n");
        return;
    }

    mon_reap_orphan_users();

    uint64_t cow0 = vm_get_cow_fault_count();
    uint64_t c0   = r_cycle();

    int pids[3] = { -1, -1, -1 };
    uint32_t launched = 0U;
    for (int i = 0; i < 3; i++) {
        struct task *u = proc_create_user(user_initcode, user_initcode_size, "u_cow_clone");
        if (u != NULL) {
            pids[i] = u->tid;
            launched++;
        }
    }

    for (int i = 0; i < 3; i++) {
        if (pids[i] > 0) {
            int st = 0;
            (void)proc_wait_kernel(pids[i], &st);
        }
    }

    uint64_t cow1  = vm_get_cow_fault_count();
    uint64_t delta = cow1 - cow0;
    uint64_t cyc   = r_cycle() - c0;

    kprintf("[overseer] U_MODE_COW_CLONE complete: clones=%u cow_faults=+%lu (total=%lu)\n",
            launched, delta, cow1);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"cow\",\"clones\":"); mb_putu(b, launched);
    mb_puts(b, ",\"cow_delta\":");                      mb_putu(b, delta);
    mb_puts(b, ",\"total_cow\":");                      mb_putu(b, cow1);
    mb_puts(b, ",\"cycles\":");                         mb_putu(b, cyc);
    mb_puts(b, "}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    mon_emit_telemetry();
}

/* =========================================================================
 * Directive 6: Fork-Join Parallel Matrix Multiply Engine ("matmul")
 * ========================================================================= */

static void cmd_run_matmul(void)
{
    const uint32_t dim = 144U;
    struct par_matmul_result res;
    memset(&res, 0, sizeof(res));

    kprintf("[overseer] DIRECTIVE::PAR_MATMUL -> executing %ux%u 1-hart vs %u-hart fork-join...\n",
            dim, dim, sched_online_harts());
    par_benchmark_matmul(dim, &res);

    kprintf("[overseer] PAR_MATMUL %ux%u verified=%d seq_cyc=%lu par_cyc=%lu seq_ticks=%lu par_ticks=%lu\n",
            dim, dim, res.verified ? 1 : 0,
            res.seq_cycles, res.par_cycles,
            res.seq_time_ticks, res.par_time_ticks);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"matmul\",\"dim\":"); mb_putu(b, dim);
    mb_puts(b, ",\"seq_cyc\":");                        mb_putu(b, res.seq_cycles);
    mb_puts(b, ",\"par_cyc\":");                        mb_putu(b, res.par_cycles);
    mb_puts(b, ",\"seq_ticks\":");                      mb_putu(b, res.seq_time_ticks);
    mb_puts(b, ",\"par_ticks\":");                      mb_putu(b, res.par_time_ticks);
    mb_puts(b, ",\"verified\":");                       mb_putu(b, res.verified ? 1U : 0U);
    mb_puts(b, ",\"checksum\":\"0x");                   mb_puthex(b, res.checksum, 16);
    mb_puts(b, "\"}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    mon_emit_telemetry();
}

/* =========================================================================
 * Directive 7: Binary Buddy Split/Coalesce & Slab Magazine Surge ("buddy")
 * ========================================================================= */

static void cmd_run_buddy(void)
{
    uint64_t base_free = pmm_free_page_count();
    struct kalloc_stats kb0, kb1;
    kalloc_get_stats(&kb0);
    uint64_t c0 = r_cycle();

    void    *buddy_blks[7];
    uint32_t alloc_pages = 0U;
    for (uint32_t o = 0; o <= 6U; o++) {
        buddy_blks[o] = pmm_alloc_pages(o);
        if (buddy_blks[o] != NULL) {
            alloc_pages += (1U << o);
        }
    }

    static const size_t sizes[8] = { 16, 32, 64, 128, 256, 512, 1024, 2048 };
    void *objs[64];
    for (uint32_t i = 0; i < 64U; i++) {
        objs[i] = kmalloc(sizes[i & 7U]);
    }

    /* Emit mid-allocation telemetry so Buddy Pyramid & Magazine grids show split state */
    mon_emit_telemetry();
    mon_sleep_ticks(4UL);

    for (uint32_t i = 0; i < 64U; i++) {
        if (objs[i] != NULL) {
            kfree(objs[i]);
        }
    }
    for (uint32_t o = 0; o <= 6U; o++) {
        if (buddy_blks[o] != NULL) {
            pmm_free_pages(buddy_blks[o], o);
        }
    }

    uint64_t cyc = r_cycle() - c0;
    kalloc_get_stats(&kb1);
    uint64_t after_free = pmm_free_page_count();
    uint64_t leaked     = (base_free > after_free) ? (base_free - after_free) : 0ULL;

    kprintf("[overseer] BUDDY_SLAB_SURGE complete: carved=%u pages, coalesced_leak=%lu, fast_hits=+%lu\n",
            alloc_pages, leaked, kb1.cpu_fast_hits - kb0.cpu_fast_hits);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"buddy\",\"alloc_pages\":"); mb_putu(b, alloc_pages);
    mb_puts(b, ",\"leaked\":");                                mb_putu(b, leaked);
    mb_puts(b, ",\"hits_delta\":");                            mb_putu(b, kb1.cpu_fast_hits - kb0.cpu_fast_hits);
    mb_puts(b, ",\"refills_delta\":");                         mb_putu(b, kb1.slab_refills - kb0.slab_refills);
    mb_puts(b, ",\"cycles\":");                                mb_putu(b, cyc);
    mb_puts(b, "}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    mon_emit_telemetry();
}

/* =========================================================================
 * Directive 8: VirtIO-MMIO Chained 3-Descriptor Sector DMA Probe ("disk")
 * ========================================================================= */

static void cmd_run_disk(void)
{
    if (!virtio_blk_is_present()) {
        kprintf("[overseer] VirtIO-MMIO block device not attached\n");
        return;
    }

    uint8_t *wbuf = (uint8_t *)kzalloc(VIRTIO_BLK_SECTOR_SIZE);
    uint8_t *rbuf = (uint8_t *)kzalloc(VIRTIO_BLK_SECTOR_SIZE);
    if (wbuf == NULL || rbuf == NULL) {
        if (wbuf != NULL) kfree(wbuf);
        if (rbuf != NULL) kfree(rbuf);
        return;
    }

    uint64_t seq    = g_disk_probe_seq++;
    uint64_t sector = 4ULL + (seq % 28ULL);

    static const char prefix[] = "PANOPTICON-RV64//DMA-SEAL#";
    size_t plen = sizeof(prefix) - 1UL;
    memcpy(wbuf, prefix, plen);
    wbuf[plen]     = (uint8_t)('0' + ((seq / 10ULL) % 10ULL));
    wbuf[plen + 1] = (uint8_t)('0' + (seq % 10ULL));
    for (size_t i = plen + 2UL; i < VIRTIO_BLK_SECTOR_SIZE; i++) {
        wbuf[i] = (uint8_t)(((i * 73UL) ^ (seq * 19ULL) ^ 0xA7ULL) & 0xFFULL);
    }

    uint64_t c0 = r_cycle();
    int wrc = virtio_blk_rw(sector, wbuf, 1U, true);
    int rrc = virtio_blk_rw(sector, rbuf, 1U, false);
    uint64_t cyc = r_cycle() - c0;

    bool ok = (wrc == 0 && rrc == 0 && memcmp(wbuf, rbuf, VIRTIO_BLK_SECTOR_SIZE) == 0);
    struct virtio_blk_stats vs;
    virtio_blk_get_stats(&vs);

    kprintf("[overseer] VIRTIO_DMA_PROBE sector=%lu verified=%d irqs=%lu (%lu cyc)\n",
            sector, ok ? 1 : 0, vs.irqs, cyc);

    spin_lock(&mon_emit_lock);
    struct mon_buf *b = &g_emit_buf;
    mb_reset(b);
    mb_puts(b, "@EVENT {\"type\":\"disk\",\"sector\":"); mb_putu(b, sector);
    mb_puts(b, ",\"verified\":");                        mb_putu(b, ok ? 1U : 0U);
    mb_puts(b, ",\"reads\":");                           mb_putu(b, vs.reads);
    mb_puts(b, ",\"writes\":");                          mb_putu(b, vs.writes);
    mb_puts(b, ",\"irqs\":");                            mb_putu(b, vs.irqs);
    mb_puts(b, ",\"cycles\":");                          mb_putu(b, cyc);
    mb_puts(b, ",\"hex\":\"");
    for (size_t i = 0; i < 24UL; i++) {
        mb_puthex(b, rbuf[i], 2);
    }
    mb_puts(b, "\"}\n");
    uart_puts(b->data);
    spin_unlock(&mon_emit_lock);

    kfree(rbuf);
    kfree(wbuf);
    mon_emit_telemetry();
}

/* =========================================================================
 * Interactive UART0 Command Parser & Main Overseer Loop
 * ========================================================================= */

static bool str_eq(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        i++;
    }
    return a[i] == '\0' && b[i] == '\0';
}

static void mon_handle_command(const char *cmd)
{
    while (*cmd == ' ' || *cmd == '\t') {
        cmd++;
    }
    if (*cmd == '\0') {
        return;
    }

    if (str_eq(cmd, "help")) {
        kprintf("\n--- PANOPTICON-RV64 // OVERSEER KERNEL DIRECTIVES ---\n");
        kprintf("  arch           : Emit @ARCH bare-metal hardware & linker map JSON\n");
        kprintf("  telem / status : Emit full @TELEM JSON hardware snapshot\n");
        kprintf("  tasks          : Emit @TASKS table of kernel & user threads\n");
        kprintf("  stream on|off  : Toggle live 5.5 Hz @TELEM serial telemetry\n");
        kprintf("  steal          : Inject 16 drones on Hart 0 -> work-stealing raid\n");
        kprintf("  lockwar        : Ticket Spinlock vs 64B MCS Queue Lock crucible\n");
        kprintf("  rcu            : Epoch RCU concurrent reader/writer purge\n");
        kprintf("  tlb            : CLINT MSIP cross-hart TLB shootdown blitz\n");
        kprintf("  cow            : U-Mode clone & Copy-on-Write page fault storm\n");
        kprintf("  matmul         : Fork-join parallel matrix multiply engine\n");
        kprintf("  buddy          : Binary Buddy split/coalesce & slab magazine surge\n");
        kprintf("  disk           : VirtIO-MMIO chained 3-descriptor DMA sector probe\n\n");
    } else if (str_eq(cmd, "arch")) {
        mon_emit_arch();
    } else if (str_eq(cmd, "telem") || str_eq(cmd, "status")) {
        mon_emit_telemetry();
    } else if (str_eq(cmd, "tasks")) {
        mon_emit_tasks();
    } else if (str_eq(cmd, "stream on")) {
        __atomic_store_n(&g_stream_enabled, true, __ATOMIC_RELEASE);
        kprintf("[overseer] live @TELEM stream ENABLED\n");
        mon_emit_arch();
        mon_emit_telemetry();
        mon_emit_tasks();
    } else if (str_eq(cmd, "stream off")) {
        __atomic_store_n(&g_stream_enabled, false, __ATOMIC_RELEASE);
        kprintf("[overseer] live @TELEM stream PAUSED\n");
    } else if (str_eq(cmd, "steal")) {
        cmd_run_steal();
    } else if (str_eq(cmd, "lockwar")) {
        cmd_run_lockwar();
    } else if (str_eq(cmd, "rcu")) {
        cmd_run_rcu();
    } else if (str_eq(cmd, "tlb")) {
        cmd_run_tlb();
    } else if (str_eq(cmd, "cow")) {
        cmd_run_cow();
    } else if (str_eq(cmd, "matmul")) {
        cmd_run_matmul();
    } else if (str_eq(cmd, "buddy")) {
        cmd_run_buddy();
    } else if (str_eq(cmd, "disk")) {
        cmd_run_disk();
    } else {
        kprintf("[overseer] unknown directive '%s' (type 'help')\n", cmd);
    }
}

static void overseer_daemon_thread(void *arg)
{
    (void)arg;
    char     line[MON_CMD_CAP];
    size_t   pos        = 0UL;
    uint64_t last_telem = trap_get_ticks();
    uint64_t last_tasks = trap_get_ticks();

    /* Allow initial boot banner & user init process to run first */
    mon_sleep_ticks(6UL);
    mon_reap_orphan_users();

    kprintf("[overseer] PANOPTICON-RV64 Silicon Overseer online on hart %d (type 'help' or attach frontend)\n",
            cpuid());
    mon_emit_arch();
    mon_emit_telemetry();

    for (;;) {
        bool got_input = false;
        int  ch;
        while ((ch = uart_getc_nonblock()) >= 0) {
            got_input = true;
            if (ch == '\r' || ch == '\n') {
                if (pos > 0UL) {
                    line[pos] = '\0';
                    mon_handle_command(line);
                    pos = 0UL;
                }
            } else if (ch == 0x7F || ch == '\b') {
                if (pos > 0UL) {
                    pos--;
                }
            } else if (ch >= 0x20 && ch <= 0x7E) {
                if (pos + 1UL < MON_CMD_CAP) {
                    line[pos++] = (char)ch;
                }
            }
        }

        mon_reap_orphan_users();

        uint64_t now = trap_get_ticks();
        if (__atomic_load_n(&g_stream_enabled, __ATOMIC_ACQUIRE)) {
            if (now - last_telem >= MON_TELEM_TICKS) {
                last_telem = now;
                mon_emit_telemetry();
            }
            if (now - last_tasks >= (MON_TELEM_TICKS * 4UL)) {
                last_tasks = now;
                mon_emit_tasks();
            }
        }

        if (!got_input) {
            mon_sleep_ticks(1UL);
        }
    }
}

void monitor_start(void)
{
    spin_init(&mon_emit_lock, "mon_emit");
    __atomic_store_n(&g_stream_enabled, false, __ATOMIC_RELEASE);
    int tid = kthread_create(overseer_daemon_thread, NULL, "ovsr_daemon");
    if (tid < 0) {
        kprintf("[overseer] warning: failed to spawn ovsr_daemon\n");
    }
}
