/* Hypercalls shared by the VMM and the guest module: macros only. PSCI uses
 * hvc #0, so these use other immediates. */
#ifndef LINUX_GUEST_ABI_H
#define LINUX_GUEST_ABI_H

#define HVC_REGISTER 0x100 /* x0 = recovery trampoline,
                              x1, x2 = physical address of each CPU's IRQ count, or 0 */
#define HVC_ENTER 0x101    /* open a transaction */
#define HVC_COMMIT 0x102   /* the handler returned: keep its effects */
#define HVC_DIED 0x103     /* roll back; returns if this CPU has no transaction open */
#define HVC_FLUSHED 0x108  /* the trampoline has flushed the TLB: other CPUs may run */

/* Trials. */
#define HVC_ARM 0x104       /* x0 = STEP_*: what to do in the next transaction */
#define HVC_PICK 0x105      /* returns the seed's choice of buggy operation */
#define HVC_PEER_SEQ 0x106  /* returns the last sequence number the network peer saw */
#define HVC_REPORT 0x107    /* x0 = failed BAD_* checks, x1 = lost updates */

#define STEP_COUNT 1  /* single-step the handler to learn its length */
#define STEP_INJECT 2 /* crash it at a seeded random instruction */

#define BAD_CALLER (1 << 0)  /* the crashed call did not return -EIO */
#define BAD_STATE (1 << 1)   /* a driver invariant is broken, or memory leaked */
#define BAD_RETRY (1 << 2)   /* the operation no longer works */
#define BAD_KERNEL (1 << 3)  /* the kernel oopsed or complained */
#define BAD_MEMORY (1 << 4)  /* the background load lost updates */
#define BAD_DISK (1 << 5)    /* disk and driver disagree */
#define BAD_NET (1 << 6)     /* network peer and driver disagree */
#define BAD_STALLED (1 << 7) /* the background load stopped making progress */

/* Ethernet frames sent by the guest: 14-byte header, one of these types, then a
 * little-endian 64-bit sequence number. The peer echoes LOAD frames. */
#define ETH_TYPE_JOURNAL 0x88b5
#define ETH_TYPE_LOAD 0x88b6
#define FRAME_LEN 60

#endif
