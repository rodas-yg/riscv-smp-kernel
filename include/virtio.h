#ifndef RISCV_SMP_VIRTIO_H
#define RISCV_SMP_VIRTIO_H

#include "types.h"

#define VIRTIO_BLK_SECTOR_SIZE  512
#define VIRTIO_BLK_BLOCK_SIZE   1024

void virtio_blk_init(void);
bool virtio_blk_is_present(void);
int  virtio_blk_rw(uint64_t sector, void *buf, uint32_t sector_count, bool write);
void virtio_blk_intr(void);

#endif /* RISCV_SMP_VIRTIO_H */
