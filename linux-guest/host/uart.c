#include "uart.h"

#include <stdio.h>

#include "effects.h"
#include "util.h"

enum { DR = 0x00, FR = 0x18, IMSC = 0x38, RIS = 0x3c, MIS = 0x40, ICR = 0x44 };
#define FR_IDLE 0x90 /* TX FIFO empty, RX FIFO empty */
#define INT_TX 0x20

struct uart uart;
static uint32_t irq;

static void update_irq(void) { HV(hv_gic_set_spi(irq, uart.ris & uart.imsc)); }

void uart_init(uint32_t intid) { irq = intid; }

uint32_t uart_read(uint32_t offset)
{
    switch (offset) {
    case FR: return FR_IDLE;
    case IMSC: return uart.imsc;
    case RIS: return uart.ris;
    case MIS: return uart.ris & uart.imsc;
    default: return 0;
    }
}

void uart_write(uint32_t offset, uint32_t value)
{
    switch (offset) {
    case DR:
        putchar(value & 0xff);
        effect_console_byte();
        uart.ris |= INT_TX; /* sent at once, so the FIFO just drained */
        break;
    case IMSC: uart.imsc = value; break;
    case ICR: uart.ris &= ~value; break;
    default: return;
    }
    update_irq();
}

void uart_restore(const struct uart *saved)
{
    uart = *saved;
    update_irq();
}
