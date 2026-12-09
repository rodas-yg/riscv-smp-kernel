#ifndef RISCV_SMP_MONITOR_H
#define RISCV_SMP_MONITOR_H

/*
 * Interactive Bare-Metal Silicon Overseer Telemetry & Command Daemon.
 * Streams real-time @TELEM / @EVENT JSON diagnostics over UART0 and executes
 * interactive multi-hart stress directives from serial or frontend bridge.
 */
void monitor_start(void);

#endif /* RISCV_SMP_MONITOR_H */
