#include "step.h"

#include "../abi.h"
#include "machine.h"
#include "util.h"

#define PSTATE_SS (1ull << 21)
#define MDSCR_SS 1ull
#define ESR_UNDEFINED 0x02000000ull /* EC 0, 32-bit instruction */

static uint64_t seed, fixed_step;
static unsigned op;
static unsigned armed, mode;
static uint64_t steps, handler_steps, crash_step, crash_pc;

/* splitmix64. Each decision draws from its own stream, so none disturbs another. */
static uint64_t draw(uint64_t stream)
{
    uint64_t z = seed + stream * 0x9e3779b97f4a7c15u;
    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9u;
    z = (z ^ z >> 27) * 0x94d049bb133111ebu;
    return z ^ z >> 31;
}

void step_init(uint64_t s, uint64_t fixed)
{
    seed = s;
    fixed_step = fixed;
}

unsigned step_pick_op(unsigned count) { return op = draw(1) % count; }
void step_arm(unsigned m) { armed = m; }

static void stepping(bool on)
{
    uint64_t mdscr = get_sys(HV_SYS_REG_MDSCR_EL1), cpsr = get_reg(HV_REG_CPSR);
    set_sys(HV_SYS_REG_MDSCR_EL1, on ? mdscr | MDSCR_SS : mdscr & ~MDSCR_SS);
    set_reg(HV_REG_CPSR, on ? cpsr | PSTATE_SS : cpsr & ~PSTATE_SS);
    HV(hv_vcpu_set_trap_debug_exceptions(self->id, on));
    if (!on)
        mode = 0;
}

void inject_exception(uint64_t esr)
{
    uint64_t cpsr = get_reg(HV_REG_CPSR) & ~PSTATE_SS, pc = get_reg(HV_REG_PC);
    bool el0 = (cpsr & 0xf) == 0, sp_el0 = (cpsr & 0xf) == 4;

    set_sys(HV_SYS_REG_ESR_EL1, esr);
    set_sys(HV_SYS_REG_ELR_EL1, pc);
    set_sys(HV_SYS_REG_SPSR_EL1, cpsr);
    set_reg(HV_REG_PC, get_sys(HV_SYS_REG_VBAR_EL1) + (el0 ? 0x400 : sp_el0 ? 0 : 0x200));
    /* Keep flags and PAN-like bits; go to EL1h with DAIF masked. */
    set_reg(HV_REG_CPSR, (cpsr & ~0x3ffull) | 0x3c5);
}

void step_begin(void)
{
    mode = armed;
    armed = 0;
    if (!mode)
        return;
    steps = 0;
    if (mode == STEP_INJECT)
        /* A fraction of the length, which varies slightly from boot to boot. */
        crash_step = fixed_step ? fixed_step
                                : 1 + (uint64_t)((__uint128_t)draw(2) * handler_steps >> 64);
    stepping(true);
}

static void crash(void)
{
    stepping(false);
    crash_step = steps;
    crash_pc = get_reg(HV_REG_PC);
    inject_exception(ESR_UNDEFINED);
}

void step_handle(void)
{
    if (!mode)
        die("unexpected single-step exit");
    steps++;
    if (mode == STEP_INJECT && steps == crash_step)
        crash();
    else
        set_reg(HV_REG_CPSR, get_reg(HV_REG_CPSR) | PSTATE_SS);
}

bool step_finish(void)
{
    if (mode == STEP_INJECT) { /* shorter this time: crash on the last instruction */
        crash();
        return true;
    }
    if (mode == STEP_COUNT) {
        handler_steps = steps;
        stepping(false);
    }
    return false;
}

void step_cancel(void)
{
    if (mode)
        stepping(false);
}

void step_write_json(FILE *f)
{
    fprintf(f,
            "\"seed\": %llu, \"op\": %u, \"crash_step\": %llu, \"handler_steps\": %llu, "
            "\"crash_pc\": \"0x%llx\"",
            seed, op, crash_step, handler_steps, crash_pc);
}
