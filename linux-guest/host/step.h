/*
 * Fault injector. Single-steps a transaction on its own vCPU: once to learn how many
 * instructions the handler runs, then again to crash it at a random one of them.
 */
#ifndef STEP_H
#define STEP_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

void step_init(uint64_t seed, uint64_t fixed_step); /* fixed_step: 0 = pick at random */
unsigned step_pick_op(unsigned count);
void step_arm(unsigned mode); /* STEP_*, for the next transaction */

void step_begin(void);
void step_handle(void); /* a single-step exit */
/* The handler returned. True if a crash was still due and has now been injected. */
bool step_finish(void);
void step_cancel(void); /* the transaction is being rolled back */

/* Makes the vCPU take a synchronous exception to EL1 at its current PC. */
void inject_exception(uint64_t esr);
void step_write_json(FILE *f);

#endif
