/* Output-only SBSA UART (a PL011 subset). */
#ifndef UART_H
#define UART_H

#include <stdint.h>

#define UART_BASE 0x09000000
#define UART_SIZE 0x1000

/* The driver keeps matching state in guest RAM, so this is part of the snapshot. */
struct uart {
    uint32_t imsc, ris;
};
extern struct uart uart;

void uart_init(uint32_t intid);
uint32_t uart_read(uint32_t offset);
void uart_write(uint32_t offset, uint32_t value);
void uart_restore(const struct uart *saved);

#endif
