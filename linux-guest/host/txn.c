/*
 * txn_begin() saves the calling vCPU's registers and write-protects guest RAM at stage 2.
 * The first write to each page then faults to the VMM, which logs the old contents and
 * lets the write through. Commit drops the log. Rollback copies it back, restores
 * registers, and resumes the guest in its trampoline with x0 = -EIO.
 *
 * Other vCPUs are stopped only while a snapshot or rollback is in progress. In between
 * they run, and their writes are logged with everyone else's. A rollback takes those
 * writes back, so it must also rewind the vCPUs that made them and the interrupts they
 * took: the snapshot covers every vCPU and the GIC. With rewind_all off it covers only
 * the vCPU in the transaction, which is how to see why that is not enough.
 *
 * Who wrote a page: stage-2 permissions apply to all vCPUs at once, so normally only the
 * first writer is seen. With track_writers, vCPUs take turns during a transaction and
 * each may write only to pages already charged to it, so every writer is seen, at the
 * price of no longer running in parallel.
 */
#include "txn.h"

#include <CommonCrypto/CommonDigest.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "effects.h"
#include "gic.h"
#include "machine.h"
#include "step.h"
#include "uart.h"
#include "util.h"
#include "virtio.h"

#define GUEST_EIO 5
#define PSTATE_DAIF 0x3c0ull
#define HV_RX (HV_MEMORY_READ | HV_MEMORY_EXEC)
#define HV_RWX (HV_RX | HV_MEMORY_WRITE)

/* vCPU state outside RAM. Not covered: hardware breakpoints; SVE/SME, which the guest
 * kernel is built without. */
static const hv_sys_reg_t saved_sys_regs[] = {
    HV_SYS_REG_SP_EL0,        HV_SYS_REG_SP_EL1,        HV_SYS_REG_ELR_EL1,
    HV_SYS_REG_SPSR_EL1,      HV_SYS_REG_ESR_EL1,       HV_SYS_REG_FAR_EL1,
    HV_SYS_REG_AFSR0_EL1,     HV_SYS_REG_AFSR1_EL1,     HV_SYS_REG_PAR_EL1,
    HV_SYS_REG_VBAR_EL1,      HV_SYS_REG_SCTLR_EL1,     HV_SYS_REG_CPACR_EL1,
    HV_SYS_REG_TTBR0_EL1,     HV_SYS_REG_TTBR1_EL1,     HV_SYS_REG_TCR_EL1,
    HV_SYS_REG_MAIR_EL1,      HV_SYS_REG_AMAIR_EL1,     HV_SYS_REG_CONTEXTIDR_EL1,
    HV_SYS_REG_TPIDR_EL0,     HV_SYS_REG_TPIDRRO_EL0,   HV_SYS_REG_TPIDR_EL1,
    HV_SYS_REG_CSSELR_EL1,    HV_SYS_REG_MDSCR_EL1,     HV_SYS_REG_CNTKCTL_EL1,
    HV_SYS_REG_CNTV_CTL_EL0,  HV_SYS_REG_CNTV_CVAL_EL0, HV_SYS_REG_APIAKEYLO_EL1,
    HV_SYS_REG_APIAKEYHI_EL1, HV_SYS_REG_APIBKEYLO_EL1, HV_SYS_REG_APIBKEYHI_EL1,
    HV_SYS_REG_APDAKEYLO_EL1, HV_SYS_REG_APDAKEYHI_EL1, HV_SYS_REG_APDBKEYLO_EL1,
    HV_SYS_REG_APDBKEYHI_EL1, HV_SYS_REG_APGAKEYLO_EL1, HV_SYS_REG_APGAKEYHI_EL1,
};

/* hv_reg_t is contiguous: X0..X30, PC, FPCR, FPSR, CPSR. */
#define NUM_REGS (HV_REG_CPSR + 1)

#define WRITER_DEVICE (1u << MAX_CPUS) /* bits below: vCPU n */

struct hash {
    uint8_t bytes[CC_SHA256_DIGEST_LENGTH];
};

struct page {
    bool logged, writable;
    uint8_t writers; /* bit mask */
};

static size_t page_size;
static bool track, rewind_all;
static uint64_t trampoline;
static uint64_t commits, rollbacks, commit_ns, commit_pages;
static char *first_rollback; /* JSON members */

struct vcpu_state {
    uint64_t gpr[NUM_REGS];
    uint64_t sys[ARRAY_LEN(saved_sys_regs)];
    hv_simd_fp_uchar16_t simd[32];
    struct gic_cpu_state gic;
};

static struct {
    struct cpu *owner; /* NULL: none open */
    struct vcpu_state vcpus[MAX_CPUS];
    struct gic_shared_state gic;
    struct uart uart;
    struct virtio_state virtio[VIRTIO_COUNT];
    struct hash hash;
    struct page *pages; /* by RAM page index */
    size_t logged;      /* pages in the undo log */
    uint32_t *slots;    /* log slot -> RAM page index */
    uint8_t *old;       /* log slot -> old contents */
    uint64_t start_ns, pause_ns, snapshot_ns;
} txn;

static uint64_t page_ipa(size_t page) { return RAM_BASE + page * page_size; }

static void protect(size_t page, bool writable)
{
    HV(hv_vm_protect(page_ipa(page), page_size, writable ? HV_RWX : HV_RX));
    txn.pages[page].writable = writable;
}

/* A page the next vCPU has not written yet must fault when it does. */
static void turn_switched(unsigned next_cpu)
{
    for (size_t i = 0; i < txn.logged; i++) {
        struct page *p = &txn.pages[txn.slots[i]];
        if (p->writable && !(p->writers & 1u << next_cpu))
            protect(txn.slots[i], false);
    }
}

void txn_init(bool track_writers, bool rewind)
{
    page_size = getpagesize();
    size_t pages = ram_size / page_size;
    txn.pages = alloc_pages(pages * sizeof *txn.pages);
    txn.slots = alloc_pages(pages * sizeof *txn.slots);
    txn.old = alloc_pages(ram_size);
    track = track_writers;
    rewind_all = rewind;
    if (track)
        machine_enable_turns(turn_switched);
}

void txn_set_trampoline(uint64_t pc) { trampoline = pc; }
bool txn_active(void) { return txn.owner; }
bool txn_owned(void) { return txn.owner && txn.owner == self; }

static struct hash hash_ram(void)
{
    struct hash h;
    CC_SHA256(ram, (CC_LONG)ram_size, h.bytes);
    return h;
}

static void save_vcpu(void)
{
    struct vcpu_state *s = &txn.vcpus[self->index];
    for (unsigned i = 0; i < NUM_REGS; i++)
        s->gpr[i] = get_reg(i);
    for (unsigned i = 0; i < ARRAY_LEN(saved_sys_regs); i++)
        s->sys[i] = get_sys(saved_sys_regs[i]);
    for (unsigned i = 0; i < ARRAY_LEN(s->simd); i++)
        HV(hv_vcpu_get_simd_fp_reg(self->id, i, &s->simd[i]));
    if (rewind_all)
        gic_save_cpu(&s->gic);
}

static void restore_vcpu(void)
{
    const struct vcpu_state *s = &txn.vcpus[self->index];
    for (unsigned i = 0; i < NUM_REGS; i++)
        set_reg(i, s->gpr[i]);
    for (unsigned i = 0; i < ARRAY_LEN(saved_sys_regs); i++)
        set_sys(saved_sys_regs[i], s->sys[i]);
    for (unsigned i = 0; i < ARRAY_LEN(s->simd); i++)
        HV(hv_vcpu_set_simd_fp_reg(self->id, i, s->simd[i]));
    if (rewind_all)
        gic_restore_cpu(&s->gic);
}

void txn_begin(void)
{
    if (txn.owner)
        die("cpu%u opened a transaction inside cpu%u's", self->index, txn.owner->index);
    if (!trampoline)
        die("transaction opened before a trampoline was registered");

    uint64_t t0 = now_ns();
    machine_pause();
    uint64_t t1 = now_ns();
    if (rewind_all) {
        machine_on_each_cpu(save_vcpu);
        gic_save_shared(&txn.gic);
    } else {
        save_vcpu();
    }
    txn.uart = uart;
    virtio_save(txn.virtio);
    HV(hv_vm_protect(RAM_BASE, ram_size, HV_RX));
    txn.pause_ns = t1 - t0;
    txn.snapshot_ns = now_ns() - t0;

    txn.hash = hash_ram(); /* not part of the cost being measured */
    txn.owner = self;
    txn.start_ns = now_ns();
    effects_begin();
    step_begin();
    machine_take_turns(true);
    machine_resume();
}

static void log_page(size_t page)
{
    memcpy(txn.old + txn.logged * page_size, ram + page * page_size, page_size);
    txn.slots[txn.logged++] = page;
    txn.pages[page].logged = true;
}

bool txn_handle_abort(uint64_t ipa)
{
    if (!guest_ptr(ipa, 1))
        return false;
    size_t page = (ipa - RAM_BASE) / page_size;
    /* Nothing to do if another vCPU got here first, or the transaction ended while this
     * fault was on its way: the guest just retries. */
    if (txn.owner && !txn.pages[page].writable) {
        if (!txn.pages[page].logged)
            log_page(page);
        txn.pages[page].writers |= 1u << self->index;
        protect(page, true);
    }
    return true;
}

/* The page stays read-only for vCPUs, so that their own first write is still seen. */
void txn_log_device_write(uint64_t ipa, size_t len)
{
    if (!txn.owner || !len)
        return;
    for (size_t p = (ipa - RAM_BASE) / page_size; p <= (ipa + len - 1 - RAM_BASE) / page_size;
         p++) {
        if (!txn.pages[p].logged)
            log_page(p);
        txn.pages[p].writers |= WRITER_DEVICE;
    }
}

/* Common to commit and rollback: drop the log and lift the protection. */
static void end(void)
{
    HV(hv_vm_protect(RAM_BASE, ram_size, HV_RWX));
    for (size_t i = 0; i < txn.logged; i++)
        txn.pages[txn.slots[i]] = (struct page){0};
    txn.logged = 0;
    txn.owner = NULL;
    machine_take_turns(false);
}

void txn_commit(void)
{
    if (!txn_owned())
        die("commit without a transaction");
    size_t pages = txn.logged;
    uint64_t t0 = now_ns();
    end();
    virtio_release();
    commit_ns += now_ns() - t0;
    commit_pages += pages;
    commits++;
    printf("[vmm] commit: %zu pages\n", pages);
}

static void write_pages_json(FILE *f)
{
    size_t shared = 0;
    for (size_t i = 0; i < txn.logged; i++)
        shared += (txn.pages[txn.slots[i]].writers & 3) == 3;
    fprintf(f, "\"dirty_pages\": %zu, ", txn.logged);
    if (track)
        fprintf(f, "\"shared_pages\": %zu, ", shared);
    else
        fprintf(f, "\"shared_pages\": null, "); /* only first writers are known */
    fprintf(f, "\"pages\": [");
    for (size_t i = 0; i < txn.logged; i++) {
        uint8_t w = txn.pages[txn.slots[i]].writers;
        fprintf(f, "%s{\"ipa\": \"0x%llx\", \"writers\": \"%s%s%s\"}", i ? ", " : "",
                page_ipa(txn.slots[i]), w & 1 ? "0" : "", w & 2 ? "1" : "",
                w & WRITER_DEVICE ? "D" : "");
    }
    fprintf(f, "]");
}

void txn_rollback(const char *why)
{
    uint64_t t0 = now_ns();
    machine_pause();
    uint64_t pause_ns = now_ns() - t0;

    /* Reporting comes first, while the evidence is still there. Not timed. */
    size_t size, pages = txn.logged;
    char *report = NULL;
    FILE *f = open_memstream(&report, &size);
    fprintf(f, "\"window_us\": %.1f, ", (t0 - txn.start_ns) / 1e3);
    write_pages_json(f);
    fprintf(f, ", ");
    effects_write_json(f);

    uint64_t t1 = now_ns();
    step_cancel();
    for (size_t i = 0; i < pages; i++)
        memcpy(ram + txn.slots[i] * page_size, txn.old + i * page_size, page_size);
    end();
    if (rewind_all) {
        machine_on_each_cpu(restore_vcpu);
        gic_restore_shared(&txn.gic);
    } else {
        restore_vcpu();
    }
    uart_restore(&txn.uart);
    virtio_restore(txn.virtio);
    /* The trampoline runs with interrupts masked and then puts DAIF back from x1. */
    set_reg(HV_REG_X0, (uint64_t)-GUEST_EIO);
    uint64_t cpsr = txn.vcpus[self->index].gpr[HV_REG_CPSR];
    set_reg(HV_REG_X1, cpsr & PSTATE_DAIF);
    set_reg(HV_REG_CPSR, cpsr | PSTATE_DAIF);
    set_reg(HV_REG_PC, trampoline);
    uint64_t rollback_ns = pause_ns + now_ns() - t1;
    rollbacks++;

    struct hash now = hash_ram();
    bool same = !memcmp(&now, &txn.hash, sizeof now);
    printf("[vmm] rollback: %zu pages, hash %s (%s)\n", pages, same ? "ok" : "MISMATCH",
           why);

    fprintf(f, ", \"snapshot_us\": %.1f, \"rollback_us\": %.1f, ", txn.snapshot_ns / 1e3,
            rollback_ns / 1e3);
    fprintf(f, "\"snapshot_pause_us\": %.1f, \"rollback_pause_us\": %.1f",
            txn.pause_ns / 1e3, pause_ns / 1e3);
    fclose(f);
    if (first_rollback)
        free(report);
    else
        first_rollback = report;

    if (!same)
        die("guest RAM differs from handler entry after rollback");
}

void txn_flushed(void) { machine_resume(); }

uint64_t txn_rollbacks(void) { return rollbacks; }

void txn_print_totals(void)
{
    printf("[vmm] %llu commits, %llu rollbacks\n", commits, rollbacks);
}

void txn_write_json(FILE *f)
{
    double n = commits ? commits : 1;
    fprintf(f, "\"commits\": %llu, \"commit_us\": %.1f, \"commit_pages\": %.1f", commits,
            commit_ns / n / 1e3, commit_pages / n);
    if (first_rollback)
        fprintf(f, ", %s", first_rollback);
}
