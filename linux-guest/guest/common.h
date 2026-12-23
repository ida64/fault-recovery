/* Shared by the two /init programs: runner (fixed cases) and trial (random crash). */
#ifndef COMMON_H
#define COMMON_H

#include <stdbool.h>

#include "rbtoy.h"

#define KILLED 1000 /* fire() result: the caller did not survive */

enum { COUNTERS, LOCK, LIST, LEAK, NEIGHBOUR, NUM_PROBES };

struct state {
	int probe[NUM_PROBES]; /* errno; for LEAK, compare free_ram instead */
	long long free_ram;
	long taint;
	int complaints;        /* BUG/WARNING/oops lines in the kernel log */
};

/* cases[i] leaves behind the damage that probe i looks for. */
extern const struct bug_case {
	const char *name;
	unsigned long cmd;
} cases[RB_NUM_CASES];

extern int dev; /* /dev/rbtoy */

/* Mounts /proc and /dev, loads the module and opens dev. */
void setup(const char *module_params);
/* Powers off (ok) or reboots; the VMM tells the two apart. */
_Noreturn void finish(bool ok);
/* Gives up unless ok. */
void need(bool ok, const char *what);
/* Calls the operation from a child, because an oops kills the caller. */
int fire(unsigned long cmd, int bug); /* errno, 0 or KILLED */
int probe(unsigned long cmd);         /* errno or 0 */
struct state look(void);
bool leaked(const struct state *before, const struct state *after);
bool kernel_complained(const struct state *before, const struct state *after);
/* A numeric "name=value" from the kernel command line. */
long option(const char *name, long fallback);

#endif
