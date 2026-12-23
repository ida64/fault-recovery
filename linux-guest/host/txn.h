/* Transactions over guest state: snapshot, undo log, commit, rollback, checker.
 * One at a time, owned by the vCPU that opened it. Call with the machine lock held. */
#ifndef TXN_H
#define TXN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* After guest RAM is set up. rewind_all: a rollback rewinds every vCPU and the GIC, not
 * just the vCPU that opened the transaction. */
void txn_init(bool track_writers, bool rewind_all);
void txn_set_trampoline(uint64_t pc);
void txn_begin(void);
bool txn_active(void);
bool txn_owned(void); /* open, and by the calling vCPU */

/* Handles an abort on guest RAM. False if ipa is not RAM. */
bool txn_handle_abort(uint64_t ipa);
/* Call before the VMM itself writes to guest RAM. */
void txn_log_device_write(uint64_t ipa, size_t len);

void txn_commit(void);
/* Leaves the other vCPUs stopped until the trampoline calls txn_flushed(). */
void txn_rollback(const char *why);
void txn_flushed(void);

uint64_t txn_rollbacks(void); /* so far */
void txn_print_totals(void);
void txn_write_json(FILE *f); /* the first rollback, and average commit cost */

#endif
