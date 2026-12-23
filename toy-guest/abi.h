/* Shared by the VMM, guest C, guest assembly and the linker script: macros only. */
#ifndef TOY_ABI_H
#define TOY_ABI_H

#define PAGE_SHIFT 14 /* 16K: host stage-2 page == guest stage-1 granule */
#define PAGE_SIZE 0x4000

/* Guest RAM, identity-mapped by the guest. */
#define RAM_BASE 0x40000000
#define RAM_SIZE 0x400000

/* Two extra guest VAs in the same L3 table, past the end of RAM. */
#define WINDOW_VA 0x40800000 /* remapped between two frames by svc_remap */
#define HOLE_VA 0x40804000   /* valid at stage 1, but nothing backs its IPA */
#define HOLE_IPA 0x50000000

/* HVC immediates. */
#define HVC_BOOTED 1 /* x0 = recovery trampoline */
#define HVC_DIED 2   /* issued by the fatal vectors */
#define HVC_FAIL 3   /* x0 = message, x1 = service, x2 = crash kind */
#define HVC_DONE 4   /* x0 = failures, x1 = commits, x2 = rollbacks */
#define HVC_ENTER 0x100 /* + service id */

#define SVC_COUNTER 0
#define SVC_LIST 1
#define SVC_LOCK 2
#define SVC_REMAP 3
#define SVC_COUNT 4

/* Values for a service's crash switch. */
#define CRASH_NONE 0
#define CRASH_NULL 1   /* store to NULL:       guest data abort */
#define CRASH_UNDEF 2  /* undefined insn:      guest sync exception */
#define CRASH_JUMP 3   /* branch to NULL:      guest instruction abort */
#define CRASH_BRK 4    /* brk:                 seen by the VMM, not the guest */
#define CRASH_STAGE2 5 /* load from HOLE_VA:   seen by the VMM, not the guest */
#define CRASH_COUNT 6

#define TOY_EIO 5

#endif
