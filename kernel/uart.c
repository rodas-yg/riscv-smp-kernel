/*
 * kernel/uart.c
 *
 * NS16550A UART console driver (0x10000000 on QEMU 'virt'), RX ring buffer
 * with PLIC IRQ support, SMP-safe formatted kprintf(), and QEMU test finisher.
 */

#include "types.h"
#include "riscv.h"
#include "spinlock.h"
#include "sched.h"

#define UART_RHR            0
#define UART_THR            0
#define UART_IER            1
#define UART_FCR            2
#define UART_ISR            2
#define UART_LCR            3
#define UART_LSR            5

#define UART_IER_RX_ENABLE  (1 << 0)
#define UART_LCR_8BIT       0x03
#define UART_LCR_BAUD_LATCH 0x80
#define UART_FCR_FIFO_EN    0x01
#define UART_FCR_FIFO_CLEAR 0x06
#define UART_LSR_RX_READY   (1 << 0)
#define UART_LSR_TX_IDLE    (1 << 5)

#define UART_REG(reg)       ((volatile uint8_t *)(UART0_BASE + (reg)))
#define UART_RX_BUF_SIZE    128

static struct spinlock uart_tx_lock;
static struct spinlock uart_rx_lock;
static char uart_rx_buf[UART_RX_BUF_SIZE];
static uint32_t uart_rx_r = 0;
static uint32_t uart_rx_w = 0;

static volatile bool uart_initialized = false;
static volatile bool kernel_panicked  = false;

void uart_init(void)
{
    *UART_REG(UART_IER) = 0x00;

    *UART_REG(UART_LCR) = UART_LCR_BAUD_LATCH;
    *UART_REG(0)         = 0x03;
    *UART_REG(1)         = 0x00;

    *UART_REG(UART_LCR) = UART_LCR_8BIT;
    *UART_REG(UART_FCR) = UART_FCR_FIFO_EN | UART_FCR_FIFO_CLEAR;
    *UART_REG(UART_IER) = UART_IER_RX_ENABLE;

    spin_init(&uart_tx_lock, "uart_tx");
    spin_init(&uart_rx_lock, "uart_rx");
    __atomic_store_n(&uart_initialized, true, __ATOMIC_RELEASE);
}

void uart_putc_raw(char c)
{
    if (c == '\n') {
        while ((*UART_REG(UART_LSR) & UART_LSR_TX_IDLE) == 0) {
            cpu_relax();
        }
        *UART_REG(UART_THR) = '\r';
    }
    while ((*UART_REG(UART_LSR) & UART_LSR_TX_IDLE) == 0) {
        cpu_relax();
    }
    *UART_REG(UART_THR) = (uint8_t)c;
}

void uart_putc(char c)
{
    bool lock = __atomic_load_n(&uart_initialized, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&kernel_panicked, __ATOMIC_RELAXED);
    if (lock) {
        spin_lock(&uart_tx_lock);
    }
    uart_putc_raw(c);
    if (lock) {
        spin_unlock(&uart_tx_lock);
    }
}

void uart_puts(const char *s)
{
    bool lock = __atomic_load_n(&uart_initialized, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&kernel_panicked, __ATOMIC_RELAXED);
    if (lock) {
        spin_lock(&uart_tx_lock);
    }
    while (*s) {
        uart_putc_raw(*s++);
    }
    if (lock) {
        spin_unlock(&uart_tx_lock);
    }
}

int uart_getc_nonblock(void)
{
    int ch = -1;
    spin_lock(&uart_rx_lock);
    if (uart_rx_r != uart_rx_w) {
        ch = (uint8_t)uart_rx_buf[uart_rx_r % UART_RX_BUF_SIZE];
        uart_rx_r++;
    } else if ((*UART_REG(UART_LSR) & UART_LSR_RX_READY) != 0) {
        ch = *UART_REG(UART_RHR);
    }
    spin_unlock(&uart_rx_lock);
    return ch;
}

void uart_intr(void)
{
    spin_lock(&uart_rx_lock);
    while ((*UART_REG(UART_LSR) & UART_LSR_RX_READY) != 0) {
        int c = *UART_REG(UART_RHR);
        if (uart_rx_w - uart_rx_r < UART_RX_BUF_SIZE) {
            uart_rx_buf[uart_rx_w % UART_RX_BUF_SIZE] = (char)c;
            uart_rx_w++;
        }
    }
    spin_unlock(&uart_rx_lock);
    sched_wakeup(&uart_rx_r);
}

static void print_uint(uint64_t val, uint32_t base, bool is_signed, int width_zero)
{
    static const char digits[] = "0123456789abcdef";
    char buf[24];
    int i = 0;
    bool neg = false;

    if (is_signed && (int64_t)val < 0) {
        neg = true;
        val = (uint64_t)(-(int64_t)val);
    }

    do {
        buf[i++] = digits[val % base];
        val /= base;
    } while (val != 0);

    while (i < width_zero) {
        buf[i++] = '0';
    }

    if (neg) {
        buf[i++] = '-';
    }

    while (--i >= 0) {
        uart_putc_raw(buf[i]);
    }
}

void kprintf(const char *fmt, ...)
{
    __builtin_va_list ap;
    bool lock = __atomic_load_n(&uart_initialized, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&kernel_panicked, __ATOMIC_RELAXED);

    if (lock) {
        spin_lock(&uart_tx_lock);
    }

    __builtin_va_start(ap, fmt);
    for (size_t i = 0; fmt[i] != '\0'; i++) {
        if (fmt[i] != '%') {
            uart_putc_raw(fmt[i]);
            continue;
        }
        i++;
        if (fmt[i] == '\0') {
            break;
        }

        bool long_arg = false;
        if (fmt[i] == 'l') {
            long_arg = true;
            i++;
        }

        switch (fmt[i]) {
        case 'd':
            if (long_arg) {
                print_uint((uint64_t)__builtin_va_arg(ap, int64_t), 10, true, 0);
            } else {
                print_uint((uint64_t)(int64_t)__builtin_va_arg(ap, int), 10, true, 0);
            }
            break;
        case 'u':
            if (long_arg) {
                print_uint(__builtin_va_arg(ap, uint64_t), 10, false, 0);
            } else {
                print_uint(__builtin_va_arg(ap, uint32_t), 10, false, 0);
            }
            break;
        case 'x':
            if (long_arg) {
                print_uint(__builtin_va_arg(ap, uint64_t), 16, false, 0);
            } else {
                print_uint(__builtin_va_arg(ap, uint32_t), 16, false, 0);
            }
            break;
        case 'p':
            uart_putc_raw('0');
            uart_putc_raw('x');
            print_uint((uint64_t)__builtin_va_arg(ap, void *), 16, false, 16);
            break;
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (s == NULL) {
                s = "(null)";
            }
            while (*s) {
                uart_putc_raw(*s++);
            }
            break;
        }
        case 'c':
            uart_putc_raw((char)__builtin_va_arg(ap, int));
            break;
        case '%':
            uart_putc_raw('%');
            break;
        default:
            uart_putc_raw('%');
            uart_putc_raw(fmt[i]);
            break;
        }
    }
    __builtin_va_end(ap);

    if (lock) {
        spin_unlock(&uart_tx_lock);
    }
}

void qemu_exit(int exit_code)
{
    intr_off();
    volatile uint32_t *finisher = (volatile uint32_t *)QEMU_TEST_FINISHER;
    if (exit_code == 0) {
        *finisher = FINISHER_PASS;
    } else {
        *finisher = (((uint32_t)(exit_code & 0xffff)) << 16) | FINISHER_FAIL;
    }
    for (;;) {
        wfi();
    }
}

void kpanic(const char *msg)
{
    intr_off();
    __atomic_store_n(&kernel_panicked, true, __ATOMIC_RELAXED);
    kprintf("\n[PANIC] hart %d: %s\n", cpuid(), msg ? msg : "unknown fatal error");
    qemu_exit(1);
}
