/*
 * vCPU threads and guest RAM. One lock covers all VMM state: a vCPU thread holds it
 * except while its guest code runs, so exits are handled one at a time.
 */
#ifndef MACHINE_H
#define MACHINE_H

#include <Hypervisor/Hypervisor.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_CPUS 2
#define RAM_BASE 0x40000000ull

struct cpu {
    unsigned index;
    hv_vcpu_t id;
    hv_vcpu_exit_t *exit;
    pthread_t thread;
    bool online;  /* started by the guest */
    bool worked;  /* has done the current machine_on_each_cpu() */
    bool running; /* inside hv_vcpu_run(), or just about to be */
    uint64_t entry, context;
};

extern struct cpu cpus[MAX_CPUS];
extern unsigned num_cpus;
extern _Thread_local struct cpu *self; /* the vCPU this thread runs */
extern uint8_t *ram;
extern size_t ram_size;

/* Runs vCPU 0 at entry with x0 = context. Returns, holding the lock, after timeout. */
void machine_run(uint64_t entry, uint64_t context, unsigned timeout_seconds,
                 void (*handle_exit)(void));
bool machine_cpu_on(unsigned index, uint64_t entry, uint64_t context);

/* Stops every other vCPU until machine_resume(). */
void machine_pause(void);
/* While paused: runs work once on each online vCPU's own thread, as the framework
 * requires for register access. */
void machine_on_each_cpu(void (*work)(void));
void machine_resume(void);

/* While on, vCPUs take turns of about 50 us, starting with the caller's.
 * on_switch(next) runs between turns, with every vCPU stopped. */
void machine_take_turns(bool on);
void machine_enable_turns(void (*on_switch)(unsigned next_cpu));

/* The guest's memory at [ipa, ipa + len), or NULL if that is not all RAM. */
void *guest_ptr(uint64_t ipa, size_t len);

/* Registers of the calling thread's vCPU. */
uint64_t get_reg(hv_reg_t reg);
void set_reg(hv_reg_t reg, uint64_t value);
uint64_t get_sys(hv_sys_reg_t reg);
void set_sys(hv_sys_reg_t reg, uint64_t value);

#endif
