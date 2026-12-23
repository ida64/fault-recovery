#include "gic.h"

#include "machine.h"
#include "util.h"

/* Only SGIs are pending in their own right. Timers and SPIs are level-triggered: their
 * pending state follows the timer registers and device state, restored separately. */
#define SGI_MASK 0xffffull

#define GICR(name) HV_GIC_REDISTRIBUTOR_REG_GICR_##name
#define GICD(name) HV_GIC_DISTRIBUTOR_REG_GICD_##name

static uint64_t get_icc(hv_gic_icc_reg_t reg)
{
    uint64_t v;
    HV(hv_gic_get_icc_reg(self->id, reg, &v));
    return v;
}

static uint64_t get_gicr(hv_gic_redistributor_reg_t reg)
{
    uint64_t v;
    HV(hv_gic_get_redistributor_reg(self->id, reg, &v));
    return v;
}

/* These come in pairs: writing ones to one register sets bits, to the other clears. */
static void put_gicr(hv_gic_redistributor_reg_t set, hv_gic_redistributor_reg_t clear,
                     uint64_t mask, uint64_t value)
{
    HV(hv_gic_set_redistributor_reg(self->id, clear, mask & ~value));
    HV(hv_gic_set_redistributor_reg(self->id, set, mask & value));
}

static uint64_t get_gicd(hv_gic_distributor_reg_t reg)
{
    uint64_t v;
    HV(hv_gic_get_distributor_reg(reg, &v));
    return v;
}

static void put_gicd(hv_gic_distributor_reg_t set, hv_gic_distributor_reg_t clear,
                     uint64_t value)
{
    HV(hv_gic_set_distributor_reg(clear, 0xffffffffull & ~value));
    HV(hv_gic_set_distributor_reg(set, value));
}

void gic_save_cpu(struct gic_cpu_state *s)
{
    s->priority_mask = get_icc(HV_GIC_ICC_REG_PMR_EL1);
    s->active_priorities[0] = get_icc(HV_GIC_ICC_REG_AP0R0_EL1);
    s->active_priorities[1] = get_icc(HV_GIC_ICC_REG_AP1R0_EL1);
    s->enabled = get_gicr(GICR(ISENABLER0));
    s->active = get_gicr(GICR(ISACTIVER0));
    s->pending = get_gicr(GICR(ISPENDR0));
}

void gic_restore_cpu(const struct gic_cpu_state *s)
{
    HV(hv_gic_set_icc_reg(self->id, HV_GIC_ICC_REG_PMR_EL1, s->priority_mask));
    HV(hv_gic_set_icc_reg(self->id, HV_GIC_ICC_REG_AP0R0_EL1, s->active_priorities[0]));
    HV(hv_gic_set_icc_reg(self->id, HV_GIC_ICC_REG_AP1R0_EL1, s->active_priorities[1]));
    put_gicr(GICR(ISENABLER0), GICR(ICENABLER0), 0xffffffffull, s->enabled);
    put_gicr(GICR(ISACTIVER0), GICR(ICACTIVER0), 0xffffffffull, s->active);
    put_gicr(GICR(ISPENDR0), GICR(ICPENDR0), SGI_MASK, s->pending);
}

void gic_save_shared(struct gic_shared_state *s)
{
    s->enabled = get_gicd(GICD(ISENABLER1));
    s->active = get_gicd(GICD(ISACTIVER1));
}

void gic_restore_shared(const struct gic_shared_state *s)
{
    put_gicd(GICD(ISENABLER1), GICD(ICENABLER1), s->enabled);
    put_gicd(GICD(ISACTIVER1), GICD(ICACTIVER1), s->active);
}
