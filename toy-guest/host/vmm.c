/*
 * Toy VMM with transactional guest services.
 *
 * Service entry (HVC_ENTER) snapshots registers and write-protects guest RAM at
 * stage 2. The first write to each page faults to us and its old contents go in the
 * undo log. The transaction ends in one of two ways:
 *   commit    a hardware breakpoint on the return address fires: drop the log
 *   rollback  the guest dies: restore pages and registers, then resume in the
 *             guest's trampoline with x0 = -EIO
 */
#include <Hypervisor/Hypervisor.h>
#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../abi.h"

#define RAM_PAGES (RAM_SIZE / PAGE_SIZE)
#define HV_RX (HV_MEMORY_READ | HV_MEMORY_EXEC)
#define HV_RWX (HV_RX | HV_MEMORY_WRITE)
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#define PSTATE_EL1H_MASKED 0x3c5 /* EL1h, DAIF set */
#define WATCHDOG_SECONDS 20

/* ESR_ELx.EC, and the data abort write bit. */
#define EC_HVC 0x16
#define EC_DATA_ABORT_LOWER 0x24
#define EC_BREAKPOINT_LOWER 0x30
#define ISS_WNR (1u << 6)

#define DBGBCR_EL1_EXEC (1u | 1u << 1 | 0xfu << 5) /* enable, EL1 only, A64 insn */
#define MDSCR_MDE (1u << 15)

#define HV(call)                                                             \
    do {                                                                     \
        hv_return_t r_ = (call);                                             \
        if (r_ != HV_SUCCESS)                                                \
            die("%s: hv error 0x%x", #call, (unsigned)r_);                   \
    } while (0)

enum { SP_EL1_SLOT = 0 };

/* Everything the guest can change that is not in RAM. MDSCR and DBGB*0 are left
 * out: they belong to the commit breakpoint. SVE/SME are unused by this guest. */
static const hv_sys_reg_t saved_sys_regs[] = {
    [SP_EL1_SLOT] = HV_SYS_REG_SP_EL1,
    HV_SYS_REG_SP_EL0,        HV_SYS_REG_ELR_EL1,
    HV_SYS_REG_SPSR_EL1,      HV_SYS_REG_ESR_EL1,       HV_SYS_REG_FAR_EL1,
    HV_SYS_REG_AFSR0_EL1,     HV_SYS_REG_AFSR1_EL1,     HV_SYS_REG_PAR_EL1,
    HV_SYS_REG_VBAR_EL1,      HV_SYS_REG_SCTLR_EL1,     HV_SYS_REG_CPACR_EL1,
    HV_SYS_REG_TTBR0_EL1,     HV_SYS_REG_TTBR1_EL1,     HV_SYS_REG_TCR_EL1,
    HV_SYS_REG_MAIR_EL1,      HV_SYS_REG_AMAIR_EL1,     HV_SYS_REG_CONTEXTIDR_EL1,
    HV_SYS_REG_TPIDR_EL0,     HV_SYS_REG_TPIDRRO_EL0,   HV_SYS_REG_TPIDR_EL1,
    HV_SYS_REG_CSSELR_EL1,    HV_SYS_REG_CNTKCTL_EL1,   HV_SYS_REG_CNTV_CTL_EL0,
    HV_SYS_REG_CNTV_CVAL_EL0, HV_SYS_REG_APIAKEYLO_EL1, HV_SYS_REG_APIAKEYHI_EL1,
    HV_SYS_REG_APIBKEYLO_EL1, HV_SYS_REG_APIBKEYHI_EL1, HV_SYS_REG_APDAKEYLO_EL1,
    HV_SYS_REG_APDAKEYHI_EL1, HV_SYS_REG_APDBKEYLO_EL1, HV_SYS_REG_APDBKEYHI_EL1,
    HV_SYS_REG_APGAKEYLO_EL1, HV_SYS_REG_APGAKEYHI_EL1,
};

/* hv_reg_t is contiguous: X0..X30, PC, FPCR, FPSR, CPSR. */
#define NUM_REGS (HV_REG_CPSR + 1)

struct registers {
    uint64_t gpr[NUM_REGS];
    uint64_t sys[ARRAY_LEN(saved_sys_regs)];
    hv_simd_fp_uchar16_t simd[32];
};

struct hash {
    uint8_t bytes[CC_SHA256_DIGEST_LENGTH];
};

static hv_vcpu_t vcpu;
static hv_vcpu_exit_t *vexit;
static uint8_t *ram;
static uint64_t trampoline;
static uint64_t commits, rollbacks;

/* The open transaction. */
static struct {
    bool active;
    unsigned service;
    struct registers entry;
    struct hash entry_hash;
    size_t logged;                 /* pages in the undo log */
    uint32_t page[RAM_PAGES];      /* log slot -> RAM page index */
    bool in_log[RAM_PAGES];
    uint8_t *old;                  /* log slot -> old contents */
} txn;

static const char *const service_names[SVC_COUNT] = {
    [SVC_COUNTER] = "counter",
    [SVC_LIST] = "list",
    [SVC_LOCK] = "lock",
    [SVC_REMAP] = "remap",
};

static _Noreturn void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fflush(stdout);
    fputs("vmm: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static uint64_t get_reg(hv_reg_t reg)
{
    uint64_t v;
    HV(hv_vcpu_get_reg(vcpu, reg, &v));
    return v;
}

static uint64_t get_sys(hv_sys_reg_t reg)
{
    uint64_t v;
    HV(hv_vcpu_get_sys_reg(vcpu, reg, &v));
    return v;
}

static uint8_t *alloc_pages(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    return p;
}

/* ---- Snapshot ---- */

static void save_registers(struct registers *r)
{
    for (unsigned i = 0; i < NUM_REGS; i++)
        r->gpr[i] = get_reg(i);
    for (unsigned i = 0; i < ARRAY_LEN(saved_sys_regs); i++)
        r->sys[i] = get_sys(saved_sys_regs[i]);
    for (unsigned i = 0; i < 32; i++)
        HV(hv_vcpu_get_simd_fp_reg(vcpu, i, &r->simd[i]));
}

static void restore_registers(const struct registers *r)
{
    for (unsigned i = 0; i < NUM_REGS; i++)
        HV(hv_vcpu_set_reg(vcpu, i, r->gpr[i]));
    for (unsigned i = 0; i < ARRAY_LEN(saved_sys_regs); i++)
        HV(hv_vcpu_set_sys_reg(vcpu, saved_sys_regs[i], r->sys[i]));
    for (unsigned i = 0; i < 32; i++)
        HV(hv_vcpu_set_simd_fp_reg(vcpu, i, r->simd[i]));
}

/* ---- Checker ---- */

static struct hash hash_ram(void)
{
    struct hash h;
    CC_SHA256(ram, RAM_SIZE, h.bytes);
    return h;
}

/* ---- Transaction ---- */

static void set_commit_breakpoint(uint64_t addr, bool on)
{
    HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_DBGBVR0_EL1, addr));
    HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_DBGBCR0_EL1, on ? DBGBCR_EL1_EXEC : 0));
    HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MDSCR_EL1, on ? MDSCR_MDE : 0));
    /* Debug exceptions exit to us while armed; that includes the guest's own brk. */
    HV(hv_vcpu_set_trap_debug_exceptions(vcpu, on));
}

static void begin(unsigned service)
{
    if (service >= SVC_COUNT)
        die("unknown service %u", service);
    if (txn.active)
        die("%s entered while %s is still open", service_names[service],
            service_names[txn.service]);

    txn.active = true;
    txn.service = service;
    save_registers(&txn.entry);
    txn.entry_hash = hash_ram();
    HV(hv_vm_protect(RAM_BASE, RAM_SIZE, HV_RX));
    set_commit_breakpoint(txn.entry.gpr[HV_REG_LR], true);
}

static void log_page(uint64_t ipa)
{
    size_t page = (ipa - RAM_BASE) / PAGE_SIZE;
    if (txn.in_log[page])
        die("write fault on already writable page 0x%llx", ipa);

    memcpy(txn.old + txn.logged * PAGE_SIZE, ram + page * PAGE_SIZE, PAGE_SIZE);
    txn.page[txn.logged++] = page;
    txn.in_log[page] = true;
    HV(hv_vm_protect(RAM_BASE + page * PAGE_SIZE, PAGE_SIZE, HV_RWX));
}

/* Common to commit and rollback: drop the log and lift the protection. */
static void end(void)
{
    set_commit_breakpoint(0, false);
    HV(hv_vm_protect(RAM_BASE, RAM_SIZE, HV_RWX));
    for (size_t i = 0; i < txn.logged; i++)
        txn.in_log[txn.page[i]] = false;
    txn.logged = 0;
    txn.active = false;
}

static void commit(void)
{
    printf("%-8s commit    %zu pages\n", service_names[txn.service], txn.logged);
    commits++;
    end();
}

static void rollback(const char *why)
{
    if (!txn.active)
        die("guest died outside a service: %s", why);
    if (!trampoline)
        die("guest died before registering a trampoline: %s", why);

    size_t pages = txn.logged;
    for (size_t i = 0; i < pages; i++)
        memcpy(ram + (size_t)txn.page[i] * PAGE_SIZE, txn.old + i * PAGE_SIZE, PAGE_SIZE);
    end();
    restore_registers(&txn.entry); /* x30 is the caller's return address again */
    HV(hv_vcpu_set_reg(vcpu, HV_REG_X0, (uint64_t)-TOY_EIO));
    HV(hv_vcpu_set_reg(vcpu, HV_REG_PC, trampoline));
    rollbacks++;

    struct hash now = hash_ram();
    bool same = !memcmp(&now, &txn.entry_hash, sizeof now);
    printf("%-8s rollback  %zu pages  hash %s  %s\n", service_names[txn.service], pages,
           same ? "ok" : "MISMATCH", why);
    if (!same)
        die("guest RAM differs from service entry after rollback");
}

/* ---- Exit dispatch ---- */

static const char *guest_string(uint64_t addr)
{
    if (addr < RAM_BASE || addr >= RAM_BASE + RAM_SIZE)
        return "(bad string)";
    const char *s = (const char *)ram + (addr - RAM_BASE);
    return memchr(s, 0, RAM_BASE + RAM_SIZE - addr) ? s : "(bad string)";
}

static void guest_died(void)
{
    char why[128];
    snprintf(why, sizeof why, "vector +0x%llx esr=0x%llx far=0x%llx elr=0x%llx",
             (get_reg(HV_REG_PC) - get_sys(HV_SYS_REG_VBAR_EL1)) & ~0x7full,
             get_sys(HV_SYS_REG_ESR_EL1), get_sys(HV_SYS_REG_FAR_EL1),
             get_sys(HV_SYS_REG_ELR_EL1));
    rollback(why);
}

static _Noreturn void guest_done(void)
{
    uint64_t failures = get_reg(HV_REG_X0);
    bool counts_ok = commits == get_reg(HV_REG_X1) && rollbacks == get_reg(HV_REG_X2);

    printf("%llu commits, %llu rollbacks, %llu guest check failures\n", commits,
           rollbacks, failures);
    if (!counts_ok)
        die("guest expected %llu commits, %llu rollbacks", get_reg(HV_REG_X1),
            get_reg(HV_REG_X2));
    HV(hv_vcpu_destroy(vcpu));
    HV(hv_vm_destroy());
    exit(failures ? 1 : 0);
}

static void handle_hvc(uint16_t imm)
{
    if (imm >= HVC_ENTER) {
        begin(imm - HVC_ENTER);
        return;
    }
    switch (imm) {
    case HVC_BOOTED:
        trampoline = get_reg(HV_REG_X0);
        break;
    case HVC_DIED:
        guest_died();
        break;
    case HVC_FAIL: {
        uint64_t service = get_reg(HV_REG_X1);
        printf("FAIL     %s, crash kind %llu: %s\n",
               service < SVC_COUNT ? service_names[service] : "?", get_reg(HV_REG_X2),
               guest_string(get_reg(HV_REG_X0)));
        break;
    }
    case HVC_DONE:
        guest_done();
    default:
        die("unknown hvc #0x%x", imm);
    }
}

static void handle_exception(void)
{
    uint64_t esr = vexit->exception.syndrome;
    uint64_t ipa = vexit->exception.physical_address;
    unsigned ec = (esr >> 26) & 0x3f;
    uint32_t iss = esr & 0x1ffffff;

    if (ec == EC_HVC) {
        handle_hvc(iss & 0xffff);
        return;
    }
    /* First write to a page: a permission fault, or a translation fault if the guest
     * never touched the page before. */
    if (ec == EC_DATA_ABORT_LOWER && txn.active && (iss & ISS_WNR) &&
        ipa >= RAM_BASE && ipa < RAM_BASE + RAM_SIZE) {
        log_page(ipa);
        return;
    }
    /* SP must match too: the same address at another depth is not our return. */
    if (ec == EC_BREAKPOINT_LOWER && txn.active &&
        get_reg(HV_REG_PC) == txn.entry.gpr[HV_REG_LR] &&
        get_sys(HV_SYS_REG_SP_EL1) == txn.entry.sys[SP_EL1_SLOT]) {
        commit();
        return;
    }

    /* Anything else is a guest fault that its own vectors never saw. */
    char why[128];
    snprintf(why, sizeof why, "exit to VMM esr=0x%llx ipa=0x%llx pc=0x%llx", esr, ipa,
             get_reg(HV_REG_PC));
    rollback(why);
}

/* ---- Setup ---- */

static void load_image(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror(path);
        exit(1);
    }
    size_t size = 0;
    ssize_t n;
    while ((n = read(fd, ram + size, RAM_SIZE - size)) > 0)
        size += n;
    if (n < 0) {
        perror(path);
        exit(1);
    }
    if (size == 0 || size == RAM_SIZE)
        die("%s: empty, or does not fit in guest RAM", path);
    close(fd);
    /* The guest starts with its MMU off and so reads RAM uncached. */
    sys_dcache_flush(ram, RAM_SIZE);
    sys_icache_invalidate(ram, size);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s guest.bin\n", argv[0]);
        return 2;
    }
    if (getpagesize() != PAGE_SIZE)
        die("host page size is not 16K");
    alarm(WATCHDOG_SECONDS); /* a hung guest kills the process */
    setvbuf(stdout, NULL, _IOLBF, 0); /* so that its log survives redirection */

    ram = alloc_pages(RAM_SIZE);
    txn.old = alloc_pages(RAM_SIZE);
    load_image(argv[1]);

    HV(hv_vm_create(NULL));
    HV(hv_vm_map(ram, RAM_BASE, RAM_SIZE, HV_RWX));
    HV(hv_vcpu_create(&vcpu, &vexit, NULL));
    HV(hv_vcpu_set_reg(vcpu, HV_REG_PC, RAM_BASE));
    HV(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, PSTATE_EL1H_MASKED));

    for (;;) {
        HV(hv_vcpu_run(vcpu));
        if (vexit->reason != HV_EXIT_REASON_EXCEPTION)
            die("unexpected exit reason %u", vexit->reason);
        handle_exception();
    }
}
