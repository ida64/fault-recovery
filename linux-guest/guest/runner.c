/*
 * /init: fires every buggy ioctl, then looks at what it left behind.
 *
 * rollback=1 (default): each must fail with EIO, leave no trace, and work on retry.
 * rollback=0: each must kill its caller and leave its own particular damage. That is
 * the control: it shows the probes can see what rollback is supposed to undo.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "common.h"

static const char *outcome(int r)
{
	return r == KILLED ? "killed" : r ? strerrorname_np(r) : "ok";
}

static bool run_case(int c, bool rollback)
{
	struct state before = look();
	int fired = fire(cases[c].cmd, 1);
	struct state after = look();
	int retry = fire(cases[c].cmd, 0);
	bool traces = kernel_complained(&before, &after);
	bool ok;

	after.probe[LEAK] = leaked(&before, &after);

	if (rollback) {
		ok = fired == EIO && retry == 0 && !traces;
		for (int p = 0; p < NUM_PROBES; p++)
			ok &= after.probe[p] == 0;
	} else {
		ok = fired == KILLED && traces;
		for (int p = 0; p < NUM_PROBES; p++)
			ok &= !!after.probe[p] == (p == c || before.probe[p]);
	}

	printf("| %-11s | %-6s | %-8s %-6s %-5s %-6s %-9s | %-6s | %3d new | %-6s | %s\n",
	       cases[c].name, outcome(fired), after.probe[COUNTERS] ? "BROKEN" : "ok",
	       after.probe[LOCK] ? "STUCK" : "ok", after.probe[LIST] ? "BAD" : "ok",
	       after.probe[LEAK] ? "LEAKED" : "ok", after.probe[NEIGHBOUR] ? "SMASHED" : "ok",
	       after.taint == before.taint ? "same" : "new",
	       after.complaints - before.complaints, outcome(retry),
	       ok ? "as expected" : "UNEXPECTED");
	return ok;
}

/* Lockdep switches itself off after its first report. */
static bool lockdep_alive(void)
{
	char line[256];
	int on = 1;
	FILE *f = fopen("/proc/lockdep_stats", "r");

	if (!f)
		return true; /* not the debug kernel */
	while (fgets(line, sizeof(line), f))
		sscanf(line, " debug_locks: %d", &on);
	fclose(f);
	printf("lockdep: %s\n", on ? "still on" : "OFF");
	return on;
}

int main(void)
{
	bool rollback = option("rollback", 1);
	bool ok = true;

	setup(rollback ? "rollback=1" : "rollback=0");

	/* Correct calls first: they must work, and with rollback on they must commit. */
	for (int c = 0; c < RB_NUM_CASES; c++)
		need(fire(cases[c].cmd, 0) == 0, cases[c].name);
	struct state start = look();
	for (int p = 0; p < NUM_PROBES; p++)
		need(!start.probe[p], "probe before any crash");
	need(!start.complaints, "clean kernel log before any crash");

	printf("rollback %s\n", rollback ? "on" : "off");
	printf("| case        | caller | counters lock   list  memory neighbour | taint  | log     | retry  |\n");
	for (int c = 0; c < RB_NUM_CASES; c++)
		ok &= run_case(c, rollback);
	if (rollback)
		ok &= lockdep_alive();
	printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
	finish(ok);
}
