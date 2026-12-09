/*
 * kernel/dev/virtio_blk.c
 *
 * VirtIO-MMIO Block Device Driver for QEMU 'virt' (base 0x10001000, IRQ 1).
 * Supports both Legacy (MMIO v1) and Modern (MMIO v2 / VirtIO 1.0+) transports,
 * graceful probe when no '-drive' is attached, and hybrid interrupt-driven
 * sleep/wakeup with polling fallback for early-boot or interrupt-masked I/O.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "pmm.h"
#include "sched.h"
#include "virtio.h"

/* =========================================================================
 * VirtIO-MMIO Control Register Offsets (relative to VIRTIO0_BASE)
 * ========================================================================= */
#define VIRTIO_MMIO_MAGIC_VALUE         0x000UL
#define VIRTIO_MMIO_VERSION             0x004UL
#define VIRTIO_MMIO_DEVICE_ID           0x008UL
#define VIRTIO_MMIO_VENDOR_ID           0x00cUL
#define VIRTIO_MMIO_DEVICE_FEATURES     0x010UL
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014UL
#define VIRTIO_MMIO_DRIVER_FEATURES     0x020UL
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024UL
#define VIRTIO_MMIO_GUEST_PAGE_SIZE     0x028UL /* Legacy v1 only */
#define VIRTIO_MMIO_QUEUE_SEL           0x030UL
#define VIRTIO_MMIO_QUEUE_NUM_MAX       0x034UL
#define VIRTIO_MMIO_QUEUE_NUM           0x038UL
#define VIRTIO_MMIO_QUEUE_ALIGN         0x03cUL /* Legacy v1 only */
#define VIRTIO_MMIO_QUEUE_PFN           0x040UL /* Legacy v1 only */
#define VIRTIO_MMIO_QUEUE_READY         0x044UL /* Modern v2 only */
#define VIRTIO_MMIO_QUEUE_NOTIFY        0x050UL
#define VIRTIO_MMIO_INTERRUPT_STATUS    0x060UL
#define VIRTIO_MMIO_INTERRUPT_ACK       0x064UL
#define VIRTIO_MMIO_STATUS              0x070UL
#define VIRTIO_MMIO_QUEUE_DESC_LOW      0x080UL /* Modern v2 only */
#define VIRTIO_MMIO_QUEUE_DESC_HIGH     0x084UL /* Modern v2 only */
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW    0x090UL /* Modern v2 only */
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH   0x094UL /* Modern v2 only */
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW    0x0a0UL /* Modern v2 only */
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH   0x0a4UL /* Modern v2 only */

#define VIRTIO_REG(off)                 (*(volatile uint32_t *)(uintptr_t)(VIRTIO0_BASE + (off)))

#define VIRTIO_MMIO_MAGIC               0x74726976U /* "virt" */
#define VIRTIO_DEV_ID_BLK               2U

/* Device Status Register Bits */
#define VIRTIO_CONFIG_S_ACKNOWLEDGE     1U
#define VIRTIO_CONFIG_S_DRIVER          2U
#define VIRTIO_CONFIG_S_DRIVER_OK       4U
#define VIRTIO_CONFIG_S_FEATURES_OK     8U

/* Feature Bits (Word 0: bits 0..31) */
#define VIRTIO_BLK_F_RO                 5U
#define VIRTIO_BLK_F_SCSI               7U
#define VIRTIO_BLK_F_CONFIG_WCE         11U
#define VIRTIO_BLK_F_MQ                 12U
#define VIRTIO_F_ANY_LAYOUT             27U
#define VIRTIO_RING_F_INDIRECT_DESC     28U
#define VIRTIO_RING_F_EVENT_IDX         29U

/* Feature Bits (Word 1: bits 32..63) */
#define VIRTIO_F_VERSION_1_HI           0U  /* Bit 32 */

/* Split Virtqueue Geometry & Descriptor Flags */
#define VIRTIO_NUM                      8U
#define VRING_DESC_F_NEXT               1U
#define VRING_DESC_F_WRITE              2U

/* Block Request Header Types */
#define VIRTIO_BLK_T_IN                 0U  /* Read from block device */
#define VIRTIO_BLK_T_OUT                1U  /* Write to block device  */

#define VIRTIO_FAST_SPIN_ITERS          50000U
#define VIRTIO_POLL_TIMEOUT_ITERS       100000000UL

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VIRTIO_NUM];
    uint16_t unused;
};

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
};

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[VIRTIO_NUM];
};

struct virtio_blk_req {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

struct virtio_req_slot {
    volatile uint8_t status;
    bool             inflight;
};

static struct {
    struct spinlock        lock;
    void                  *pages;
    struct virtq_desc     *desc;
    struct virtq_avail    *avail;
    struct virtq_used     *used;
    bool                   free[VIRTIO_NUM];
    uint16_t               used_idx;
    struct virtio_req_slot info[VIRTIO_NUM];
    struct virtio_blk_req  ops[VIRTIO_NUM];
} disk;

static volatile bool     virtio_present     = false;
static volatile uint64_t virtio_stat_reads  = 0ULL;
static volatile uint64_t virtio_stat_writes = 0ULL;
static volatile uint64_t virtio_stat_irqs   = 0ULL;
static volatile uint64_t virtio_last_sector = 0ULL;

bool virtio_blk_is_present(void)
{
    return __atomic_load_n(&virtio_present, __ATOMIC_ACQUIRE);
}

/*
 * Reap any completed entries in the Used ring (must hold disk.lock).
 */
static void virtio_blk_reap_locked(void)
{
    __sync_synchronize();
    while (disk.used_idx != disk.used->idx) {
        __sync_synchronize();
        uint32_t id = disk.used->ring[disk.used_idx % VIRTIO_NUM].id;
        if (id < VIRTIO_NUM && __atomic_load_n(&disk.info[id].inflight, __ATOMIC_RELAXED)) {
            __atomic_store_n(&disk.info[id].inflight, false, __ATOMIC_RELEASE);
            sched_wakeup(&disk.info[id]);
        }
        disk.used_idx++;
    }
}

static int alloc_desc_locked(void)
{
    for (uint32_t i = 0; i < VIRTIO_NUM; i++) {
        if (disk.free[i]) {
            disk.free[i] = false;
            return (int)i;
        }
    }
    return -1;
}

static void free_desc_locked(int i)
{
    if (i < 0 || (uint32_t)i >= VIRTIO_NUM) {
        kpanic("virtio_blk: invalid descriptor index on free");
    }
    if (disk.free[i]) {
        kpanic("virtio_blk: double free of virtqueue descriptor");
    }
    disk.desc[i].addr  = 0;
    disk.desc[i].len   = 0;
    disk.desc[i].flags = 0;
    disk.desc[i].next  = 0;
    disk.free[i]       = true;
    sched_wakeup(&disk.free[0]);
}

static int alloc3_desc_locked(int idx[3])
{
    for (int i = 0; i < 3; i++) {
        idx[i] = alloc_desc_locked();
        if (idx[i] < 0) {
            for (int j = 0; j < i; j++) {
                free_desc_locked(idx[j]);
            }
            return -1;
        }
    }
    return 0;
}

void virtio_blk_init(void)
{
    spin_init(&disk.lock, "virtio_blk");
    __atomic_store_n(&virtio_present, false, __ATOMIC_RELEASE);

    uint32_t magic   = VIRTIO_REG(VIRTIO_MMIO_MAGIC_VALUE);
    uint32_t version = VIRTIO_REG(VIRTIO_MMIO_VERSION);
    uint32_t dev_id  = VIRTIO_REG(VIRTIO_MMIO_DEVICE_ID);

    if (magic != VIRTIO_MMIO_MAGIC || (version != 1U && version != 2U)) {
        kprintf("[virtio] invalid mmio header (magic=0x%x, ver=%u, skipping)\n",
                magic, version);
        return;
    }

    if (dev_id == 0U) {
        kprintf("[virtio] no block device attached (skipping)\n");
        return;
    }

    if (dev_id != VIRTIO_DEV_ID_BLK) {
        kprintf("[virtio] non-block device id=%u at slot 0 (skipping)\n", dev_id);
        return;
    }

    /* 1. Reset device */
    uint32_t status = 0U;
    VIRTIO_REG(VIRTIO_MMIO_STATUS) = 0U;

    /* 2. Set ACKNOWLEDGE and DRIVER status bits */
    status |= VIRTIO_CONFIG_S_ACKNOWLEDGE;
    VIRTIO_REG(VIRTIO_MMIO_STATUS) = status;

    status |= VIRTIO_CONFIG_S_DRIVER;
    VIRTIO_REG(VIRTIO_MMIO_STATUS) = status;

    /* 3. Negotiate Feature Bits (Word 0, plus Word 1 VIRTIO_F_VERSION_1 on v2) */
    VIRTIO_REG(VIRTIO_MMIO_DEVICE_FEATURES_SEL) = 0U;
    uint32_t features0 = VIRTIO_REG(VIRTIO_MMIO_DEVICE_FEATURES);
    features0 &= ~(1U << VIRTIO_BLK_F_RO);
    features0 &= ~(1U << VIRTIO_BLK_F_SCSI);
    features0 &= ~(1U << VIRTIO_BLK_F_CONFIG_WCE);
    features0 &= ~(1U << VIRTIO_BLK_F_MQ);
    features0 &= ~(1U << VIRTIO_F_ANY_LAYOUT);
    features0 &= ~(1U << VIRTIO_RING_F_INDIRECT_DESC);
    features0 &= ~(1U << VIRTIO_RING_F_EVENT_IDX);

    VIRTIO_REG(VIRTIO_MMIO_DRIVER_FEATURES_SEL) = 0U;
    VIRTIO_REG(VIRTIO_MMIO_DRIVER_FEATURES)     = features0;

    if (version == 2U) {
        VIRTIO_REG(VIRTIO_MMIO_DEVICE_FEATURES_SEL) = 1U;
        uint32_t features1 = VIRTIO_REG(VIRTIO_MMIO_DEVICE_FEATURES);
        features1 &= (1U << VIRTIO_F_VERSION_1_HI);

        VIRTIO_REG(VIRTIO_MMIO_DRIVER_FEATURES_SEL) = 1U;
        VIRTIO_REG(VIRTIO_MMIO_DRIVER_FEATURES)     = features1;

        status |= VIRTIO_CONFIG_S_FEATURES_OK;
        VIRTIO_REG(VIRTIO_MMIO_STATUS) = status;

        status = VIRTIO_REG(VIRTIO_MMIO_STATUS);
        if ((status & VIRTIO_CONFIG_S_FEATURES_OK) == 0U) {
            kpanic("virtio_blk: modern device rejected FEATURES_OK");
        }
    }

    /* 4. Allocate 2 contiguous 4 KiB pages for Queue 0 (desc + avail | used) */
    void *pages = pmm_alloc_pages(1U);
    if (pages == NULL) {
        kpanic("virtio_blk: failed to allocate virtqueue pages");
    }

    disk.pages    = pages;
    disk.desc     = (struct virtq_desc *)pages;
    disk.avail    = (struct virtq_avail *)((uint8_t *)pages + VIRTIO_NUM * sizeof(struct virtq_desc));
    disk.used     = (struct virtq_used *)((uint8_t *)pages + PAGE_SIZE);
    disk.used_idx = 0;

    for (uint32_t i = 0; i < VIRTIO_NUM; i++) {
        disk.free[i]           = true;
        disk.info[i].status    = 0xffU;
        disk.info[i].inflight  = false;
    }

    /* 5. Configure Request Queue 0 */
    VIRTIO_REG(VIRTIO_MMIO_QUEUE_SEL) = 0U;

    uint32_t qmax = VIRTIO_REG(VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (qmax == 0U || qmax < VIRTIO_NUM) {
        kpanic("virtio_blk: hardware queue max too small");
    }

    if (version == 1U) {
        VIRTIO_REG(VIRTIO_MMIO_GUEST_PAGE_SIZE) = PAGE_SIZE;
        if (VIRTIO_REG(VIRTIO_MMIO_QUEUE_PFN) != 0U) {
            kpanic("virtio_blk: legacy queue 0 already in use");
        }
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_NUM)   = VIRTIO_NUM;
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_ALIGN) = PAGE_SIZE;
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_PFN)   = (uint32_t)(((uint64_t)(uintptr_t)pages) >> 12);
    } else {
        if (VIRTIO_REG(VIRTIO_MMIO_QUEUE_READY) != 0U) {
            kpanic("virtio_blk: modern queue 0 already active");
        }
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_NUM) = VIRTIO_NUM;

        uint64_t desc_pa  = (uint64_t)(uintptr_t)disk.desc;
        uint64_t avail_pa = (uint64_t)(uintptr_t)disk.avail;
        uint64_t used_pa  = (uint64_t)(uintptr_t)disk.used;

        VIRTIO_REG(VIRTIO_MMIO_QUEUE_DESC_LOW)    = (uint32_t)(desc_pa & 0xffffffffUL);
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_DESC_HIGH)   = (uint32_t)(desc_pa >> 32);
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_DRIVER_LOW)  = (uint32_t)(avail_pa & 0xffffffffUL);
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_DRIVER_HIGH) = (uint32_t)(avail_pa >> 32);
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_DEVICE_LOW)  = (uint32_t)(used_pa & 0xffffffffUL);
        VIRTIO_REG(VIRTIO_MMIO_QUEUE_DEVICE_HIGH) = (uint32_t)(used_pa >> 32);

        VIRTIO_REG(VIRTIO_MMIO_QUEUE_READY) = 1U;
    }

    /* 6. Activate device */
    status |= VIRTIO_CONFIG_S_DRIVER_OK;
    VIRTIO_REG(VIRTIO_MMIO_STATUS) = status;

    __atomic_store_n(&virtio_present, true, __ATOMIC_RELEASE);
    kprintf("[virtio] block device initialized (mmio v%u, queue_num=%u)\n",
            version, VIRTIO_NUM);
}

int virtio_blk_rw(uint64_t sector, void *buf, uint32_t sector_count, bool write)
{
    if (!virtio_blk_is_present() || buf == NULL || sector_count == 0U) {
        return -1;
    }

    uint64_t byte_len = (uint64_t)sector_count * VIRTIO_BLK_SECTOR_SIZE;
    if (byte_len > 0xffffffffUL) {
        return -1;
    }

    /* Capture caller context BEFORE spin_lock() disables interrupts */
    bool can_sleep = (mytask() != NULL) && intr_get() && (mycpu()->noff == 0);

    spin_lock(&disk.lock);

    int idx[3];
    while (alloc3_desc_locked(idx) < 0) {
        if (can_sleep) {
            sched_sleep(&disk.free[0], &disk.lock);
        } else {
            uint32_t istat = VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_STATUS);
            if (istat != 0U) {
                VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_ACK) = istat & 0x3U;
            }
            virtio_blk_reap_locked();
            spin_unlock(&disk.lock);
            cpu_relax();
            spin_lock(&disk.lock);
        }
    }

    int head = idx[0];
    disk.ops[head].type     = write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    disk.ops[head].reserved = 0U;
    disk.ops[head].sector   = sector;

    disk.info[head].status = 0xffU;
    __atomic_store_n(&disk.info[head].inflight, true, __ATOMIC_RELEASE);

    /* Descriptor 0: 16-byte request header */
    disk.desc[idx[0]].addr  = (uint64_t)(uintptr_t)&disk.ops[head];
    disk.desc[idx[0]].len   = (uint32_t)sizeof(struct virtio_blk_req);
    disk.desc[idx[0]].flags = VRING_DESC_F_NEXT;
    disk.desc[idx[0]].next  = (uint16_t)idx[1];

    /* Descriptor 1: caller data payload (device writes on READ, reads on WRITE) */
    disk.desc[idx[1]].addr  = (uint64_t)(uintptr_t)buf;
    disk.desc[idx[1]].len   = (uint32_t)byte_len;
    disk.desc[idx[1]].flags = (uint16_t)((write ? 0U : VRING_DESC_F_WRITE) | VRING_DESC_F_NEXT);
    disk.desc[idx[1]].next  = (uint16_t)idx[2];

    /* Descriptor 2: 1-byte device completion status (0 == OK) */
    disk.desc[idx[2]].addr  = (uint64_t)(uintptr_t)&disk.info[head].status;
    disk.desc[idx[2]].len   = 1U;
    disk.desc[idx[2]].flags = VRING_DESC_F_WRITE;
    disk.desc[idx[2]].next  = 0U;

    /* Publish head descriptor to Avail ring and notify Queue 0 */
    disk.avail->ring[disk.avail->idx % VIRTIO_NUM] = (uint16_t)head;
    __sync_synchronize();
    disk.avail->idx += 1U;
    __sync_synchronize();

    VIRTIO_REG(VIRTIO_MMIO_QUEUE_NOTIFY) = 0U;

    /*
     * Brief unlocked window allows PLIC IRQ_S_EXT -> virtio_blk_intr() to fire
     * promptly on fast QEMU completions before falling back to sleep or polling.
     */
    spin_unlock(&disk.lock);
    for (uint32_t s = 0; s < VIRTIO_FAST_SPIN_ITERS; s++) {
        if (!__atomic_load_n(&disk.info[head].inflight, __ATOMIC_ACQUIRE)) {
            break;
        }
        cpu_relax();
    }
    spin_lock(&disk.lock);

    /* Reap directly if DMA finished before or without external IRQ delivery */
    if (__atomic_load_n(&disk.info[head].inflight, __ATOMIC_ACQUIRE)) {
        uint32_t istat = VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_STATUS);
        if (istat != 0U) {
            VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_ACK) = istat & 0x3U;
        }
        virtio_blk_reap_locked();
    }

    uint64_t poll_iters = 0;
    bool timed_out      = false;
    while (__atomic_load_n(&disk.info[head].inflight, __ATOMIC_ACQUIRE)) {
        if (can_sleep) {
            sched_sleep(&disk.info[head], &disk.lock);
            virtio_blk_reap_locked();
        } else {
            spin_unlock(&disk.lock);
            cpu_relax();
            if (++poll_iters > VIRTIO_POLL_TIMEOUT_ITERS) {
                spin_lock(&disk.lock);
                timed_out = true;
                break;
            }
            spin_lock(&disk.lock);
            uint32_t istat = VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_STATUS);
            if (istat != 0U) {
                VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_ACK) = istat & 0x3U;
            }
            virtio_blk_reap_locked();
        }
    }

    uint8_t status_byte = disk.info[head].status;
    __atomic_store_n(&disk.info[head].inflight, false, __ATOMIC_RELEASE);

    free_desc_locked(idx[0]);
    free_desc_locked(idx[1]);
    free_desc_locked(idx[2]);

    spin_unlock(&disk.lock);

    if (timed_out || status_byte != 0U) {
        return -1;
    }

    __atomic_store_n(&virtio_last_sector, sector, __ATOMIC_RELAXED);
    if (write) {
        __atomic_fetch_add(&virtio_stat_writes, (uint64_t)sector_count, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&virtio_stat_reads, (uint64_t)sector_count, __ATOMIC_RELAXED);
    }
    return 0;
}

void virtio_blk_intr(void)
{
    if (!virtio_blk_is_present()) {
        return;
    }

    __atomic_fetch_add(&virtio_stat_irqs, 1ULL, __ATOMIC_RELAXED);
    spin_lock(&disk.lock);

    uint32_t intr_stat = VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_STATUS);
    if (intr_stat != 0U) {
        VIRTIO_REG(VIRTIO_MMIO_INTERRUPT_ACK) = intr_stat & 0x3U;
    }

    virtio_blk_reap_locked();

    spin_unlock(&disk.lock);
}

void virtio_blk_get_stats(struct virtio_blk_stats *out)
{
    if (out == NULL) {
        return;
    }
    out->present     = virtio_blk_is_present();
    out->reads       = __atomic_load_n(&virtio_stat_reads, __ATOMIC_RELAXED);
    out->writes      = __atomic_load_n(&virtio_stat_writes, __ATOMIC_RELAXED);
    out->irqs        = __atomic_load_n(&virtio_stat_irqs, __ATOMIC_RELAXED);
    out->last_sector = __atomic_load_n(&virtio_last_sector, __ATOMIC_RELAXED);

    uint32_t mask = 0U;
    if (out->present) {
        for (uint32_t i = 0; i < VIRTIO_NUM; i++) {
            if (__atomic_load_n(&disk.info[i].inflight, __ATOMIC_RELAXED)) {
                mask |= (1U << i);
            }
        }
    }
    out->inflight_mask = mask;
}
