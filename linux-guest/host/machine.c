#include "machine.h"

#include <unistd.h>

#include "util.h"

#define PSTATE_EL1H_MASKED 0x3c5
#define MPIDR_RES1 0x80000000ull
#define TURN_US 50

struct cpu cpus[MAX_CPUS];
unsigned num_cpus = 1;
_Thread_local struct cpu *self;
uint8_t *ram;
size_t ram_size;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static unsigned created;
static struct cpu *pauser;
static void (*pending_work)(void);
static bool taking_turns;
static struct cpu *turn; /* whose; NULL while changing over */
static void (*exit_handler)(void);
static void (*turn_switched)(unsigned next_cpu);

static void wait_for_change(void) { pthread_cond_wait(&changed, &lock); }

static bool may_run(void)
{
    return (!pauser || pauser == self) && (!taking_turns || turn == self);
}

static void *cpu_thread(void *arg)
{
    self = arg;
    pthread_mutex_lock(&lock);
    HV(hv_vcpu_create(&self->id, &self->exit, NULL));
    HV(hv_vcpu_set_sys_reg(self->id, HV_SYS_REG_MPIDR_EL1, MPIDR_RES1 | self->index));
    HV(hv_vcpu_set_vtimer_offset(self->id, 0)); /* all vCPUs see the same clock */
    created++;
    pthread_cond_broadcast(&changed);

    /* The GIC wants every vCPU to exist before the first one runs. */
    while (created < num_cpus || !self->online)
        wait_for_change();
    set_reg(HV_REG_PC, self->entry);
    set_reg(HV_REG_CPSR, PSTATE_EL1H_MASKED);
    set_reg(HV_REG_X0, self->context);

    for (;;) {
        while (!may_run()) {
            if (pending_work && !self->worked) {
                pending_work();
                self->worked = true;
                pthread_cond_broadcast(&changed);
            } else {
                wait_for_change();
            }
        }
        self->running = true;
        pthread_mutex_unlock(&lock);
        hv_return_t r = hv_vcpu_run(self->id);
        pthread_mutex_lock(&lock);
        self->running = false;
        pthread_cond_broadcast(&changed);
        HV(r);
        if (self->exit->reason == HV_EXIT_REASON_EXCEPTION)
            exit_handler();
        else if (self->exit->reason != HV_EXIT_REASON_CANCELED)
            die("unexpected exit reason %u", self->exit->reason);
    }
}

/* A kick sent just before hv_vcpu_run() is not lost: that run returns at once. */
static void stop(struct cpu *cpu)
{
    if (cpu->running)
        HV(hv_vcpus_exit(&cpu->id, 1));
    while (cpu->running)
        wait_for_change();
}

void machine_pause(void)
{
    if (pauser)
        die("cpu%u and cpu%u both want to pause the machine", pauser->index, self->index);
    pauser = self;
    for (unsigned i = 0; i < num_cpus; i++)
        if (&cpus[i] != self)
            stop(&cpus[i]);
}

void machine_on_each_cpu(void (*work)(void))
{
    for (unsigned i = 0; i < num_cpus; i++)
        cpus[i].worked = !cpus[i].online || &cpus[i] == self;
    pending_work = work;
    pthread_cond_broadcast(&changed);
    work();
    for (unsigned i = 0; i < num_cpus; i++)
        while (!cpus[i].worked)
            wait_for_change();
    pending_work = NULL;
}

void machine_resume(void)
{
    pauser = NULL;
    pthread_cond_broadcast(&changed);
}

void machine_take_turns(bool on)
{
    taking_turns = on && turn_switched;
    turn = self;
    pthread_cond_broadcast(&changed);
}

static void *turn_thread(void *arg)
{
    (void)arg;
    for (;;) {
        usleep(TURN_US);
        pthread_mutex_lock(&lock);
        if (taking_turns && turn) {
            struct cpu *old = turn, *next = &cpus[(old->index + 1) % num_cpus];
            if (next->online && next != old) {
                turn = NULL;
                stop(old);
                /* Handling old's last exit may have ended the transaction. */
                if (taking_turns && !turn) {
                    turn_switched(next->index);
                    turn = next;
                }
                pthread_cond_broadcast(&changed);
            }
        }
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

void machine_enable_turns(void (*on_switch)(unsigned next_cpu))
{
    pthread_t thread;
    turn_switched = on_switch;
    if (pthread_create(&thread, NULL, turn_thread, NULL))
        die("cannot create a thread");
}

bool machine_cpu_on(unsigned index, uint64_t entry, uint64_t context)
{
    if (index >= num_cpus || cpus[index].online)
        return false;
    cpus[index].entry = entry;
    cpus[index].context = context;
    cpus[index].online = true;
    pthread_cond_broadcast(&changed);
    return true;
}

void machine_run(uint64_t entry, uint64_t context, unsigned timeout_seconds,
                 void (*handle_exit)(void))
{
    exit_handler = handle_exit;
    machine_cpu_on(0, entry, context);
    for (unsigned i = 0; i < num_cpus; i++) {
        cpus[i].index = i;
        if (pthread_create(&cpus[i].thread, NULL, cpu_thread, &cpus[i]))
            die("cannot create a thread");
    }
    sleep(timeout_seconds);
    pthread_mutex_lock(&lock);
}

void *guest_ptr(uint64_t ipa, size_t len)
{
    if (ipa < RAM_BASE || ipa - RAM_BASE > ram_size || len > ram_size - (ipa - RAM_BASE))
        return NULL;
    return ram + (ipa - RAM_BASE);
}

uint64_t get_reg(hv_reg_t reg)
{
    uint64_t v;
    HV(hv_vcpu_get_reg(self->id, reg, &v));
    return v;
}

void set_reg(hv_reg_t reg, uint64_t value) { HV(hv_vcpu_set_reg(self->id, reg, value)); }

uint64_t get_sys(hv_sys_reg_t reg)
{
    uint64_t v;
    HV(hv_vcpu_get_sys_reg(self->id, reg, &v));
    return v;
}

void set_sys(hv_sys_reg_t reg, uint64_t value)
{
    HV(hv_vcpu_set_sys_reg(self->id, reg, value));
}
