#ifndef RISCV_SMP_PLIC_H
#define RISCV_SMP_PLIC_H

#include "types.h"

void plic_init(void);
void plic_init_hart(void);
int  plic_claim(void);
void plic_complete(int irq);

#endif /* RISCV_SMP_PLIC_H */
