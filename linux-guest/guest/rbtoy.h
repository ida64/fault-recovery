/* /dev/rbtoy, shared by the module and the runners. */
#ifndef RBTOY_H
#define RBTOY_H

#include <linux/ioctl.h>

/* Buggy operations. arg = 0 runs the operation correctly, arg = 1 runs into the bug. */
#define RB_NULL_DEREF _IO('R', 0)  /* dies between two counter updates */
#define RB_MUTEX_HELD _IO('R', 1)  /* dies holding the mutex */
#define RB_HALF_LIST _IO('R', 2)   /* dies halfway through a list insert */
#define RB_UNPUBLISHED _IO('R', 3) /* dies owning an allocation nobody can find */
#define RB_CORRUPT _IO('R', 4)     /* overruns an object, dies on the smashed neighbour */
#define RB_NUM_CASES 5

/* Probes, run outside any transaction. 0 = healthy, else -errno. */
#define RB_PROBE_COUNTERS _IO('R', 16)
#define RB_PROBE_LOCK _IO('R', 17)
#define RB_PROBE_LIST _IO('R', 18)
#define RB_PROBE_NEIGHBOUR _IO('R', 19)
#define RB_PROBE_DISK _IO('R', 20) /* does the disk journal match the driver? */
#define RB_PROBE_NET _IO('R', 21)  /* did the peer see exactly what the driver sent? */

/* Pass-through to the VMM; see abi.h. */
#define RB_ARM _IO('R', 32)    /* arg = STEP_* */
#define RB_PICK _IO('R', 33)   /* returns 0..RB_NUM_CASES-1 */
#define RB_REPORT _IO('R', 34) /* arg = BAD_* | lost updates << 32 */

#define RB_LEAK_BYTES (4u << 20)

/* The journal is the disk's first page; the background load uses what follows. */
#define JOURNAL_BYTES 4096

#endif
