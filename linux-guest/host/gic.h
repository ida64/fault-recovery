/* Snapshot of interrupt state held by the GIC rather than by guest RAM. */
#ifndef GIC_H
#define GIC_H

#include <stdint.h>

struct gic_cpu_state {
    uint64_t priority_mask, active_priorities[2];
    uint64_t enabled, active, pending; /* SGIs and PPIs */
};

struct gic_shared_state {
    uint64_t enabled, active; /* SPIs 32-63, which is all we use */
};

/* On the vCPU's own thread. */
void gic_save_cpu(struct gic_cpu_state *s);
void gic_restore_cpu(const struct gic_cpu_state *s);

void gic_save_shared(struct gic_shared_state *s);
void gic_restore_shared(const struct gic_shared_state *s);

#endif
