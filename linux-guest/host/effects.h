/* What a transaction did that a rollback cannot undo. */
#ifndef EFFECTS_H
#define EFFECTS_H

#include <stdint.h>
#include <stdio.h>

void effects_begin(void);
/* Ignored outside a transaction. kind is a short constant such as "disk_write". */
void effect(const char *kind, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void effect_console_byte(void); /* counted, not listed */

void effects_set_irq_counters(const uint64_t ipa[2]);
/* Appends "name": value members for the current transaction. Call before undoing it:
 * the interrupt counts are in guest memory. */
void effects_write_json(FILE *f);

#endif
