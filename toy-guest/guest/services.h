#ifndef TOY_SERVICES_H
#define TOY_SERVICES_H

#include <stdbool.h>
#include <stdint.h>

#include "../abi.h"

#define PAGE_ALIGNED __attribute__((aligned(PAGE_SIZE)))
#define LIST_NODES 4
#define LOCK_TOTAL 1000

/* One node per page, so a relink dirties several pages. */
struct node {
    struct node *next, *prev;
    uint64_t value;
} PAGE_ALIGNED;

struct frame {
    uint64_t tag, touched;
} PAGE_ALIGNED;

extern struct counter { uint64_t value, shadow; } counter;
extern struct node list_head, list_nodes[LIST_NODES];
extern struct account { uint32_t locked; uint64_t from, to; } account;
extern struct frame frames[2];
extern uint64_t current_frame;

/* Set to a CRASH_* kind to make that service die partway through. */
extern uint64_t crash_switch[SVC_COUNT];

void services_init(void);
uint64_t window_pte(void);
uint64_t frame_pte(uint64_t frame);

/* Entry stubs in boot.S; each returns 0, or -TOY_EIO if it was rolled back. */
long svc_counter(void);
long svc_list(void);
long svc_lock(void);
long svc_remap(void);

#endif
