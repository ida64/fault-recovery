/*
 * Boots an arm64 Linux kernel on Hypervisor.framework: GICv3 and timers from the
 * framework, plus a UART, virtio disk and network, PSCI and the transaction hypercalls.
 *
 * Plain runs exit 0 if the guest powered off, else 1. Trials (--seed) classify what
 * happened after one injected crash, and exit 0 only if the guest recovered.
 */
#include <Hypervisor/Hypervisor.h>
#include <fcntl.h>
#include <getopt.h>
#include <libkern/OSCacheControl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../abi.h"
#include "effects.h"
#include "fdt.h"
#include "machine.h"
#include "step.h"
#include "txn.h"
#include "uart.h"
#include "util.h"
#include "virtio.h"

#define DTB_OFFSET (ram_size - 2 * MiB)
#define DTB_MAX (64 * 1024)
#define INITRD_OFFSET (ram_size - 64 * MiB)

#define GICD_BASE 0x08000000ull
#define GICR_BASE 0x10000000ull
#define UART_SPI 1
#define VIRTIO_SPI 2 /* + slot */

#define NUM_OPS 5 /* RB_NUM_CASES in guest/rbtoy.h */

/* ESR_ELx.EC values. */
enum {
    EC_HVC = 0x16,
    EC_SYSREG = 0x18,
    EC_INSN_ABORT_LOWER = 0x20,
    EC_DATA_ABORT_LOWER = 0x24,
    EC_STEP_LOWER = 0x32,
    EC_BRK = 0x3c,
};

enum {
    PSCI_VERSION = 0x84000000,
    PSCI_MIGRATE_INFO_TYPE = 0x84000006,
    PSCI_SYSTEM_OFF = 0x84000008,
    PSCI_SYSTEM_RESET = 0x84000009,
    PSCI_FEATURES = 0x8400000a,
    PSCI_CPU_ON_64 = 0xc4000003,
};
#define PSCI_NOT_SUPPORTED (-1ll)
#define PSCI_INVALID_PARAMETERS (-2ll)

static struct {
    bool irqs, smp, disk, net, track;
    bool trial, builtin_bug, no_crash, no_rewind, no_hold;
    uint64_t seed, crash_step;
    unsigned ram_mib, timeout;
    const char *record;
} opt = {.ram_mib = 512, .timeout = 120};

static struct {
    bool made;
    uint32_t bad;
    uint64_t lost;
} report;

/* ---- Results ---- */

/* Ends the process. With --record, first appends one JSON object to that file. */
static _Noreturn void finish(const char *outcome, const char *detail)
{
    /* Whatever happened, it was not caused by a crash we rolled back. */
    if (opt.trial && !opt.no_crash && !txn_rollbacks())
        outcome = "invalid";
    txn_print_totals();
    if (opt.trial)
        printf("[vmm] outcome: %s (%s)\n", outcome, detail);
    fflush(stdout);
    if (opt.record) {
        FILE *f = fopen(opt.record, "a");
        if (!f) {
            perror(opt.record);
            _exit(2);
        }
        fprintf(f, "{\"outcome\": \"%s\", \"detail\": \"%s\", \"lost_updates\": %llu, ",
                outcome, detail, report.lost);
        step_write_json(f);
        fprintf(f, ", ");
        txn_write_json(f);
        fprintf(f, "}\n");
        fclose(f);
    }
    _exit(strcmp(outcome, "recovered") ? 1 : 0);
}

void die(const char *fmt, ...)
{
    char why[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, sizeof why, fmt, ap);
    va_end(ap);
    fflush(stdout);
    fprintf(stderr, "vmm: %s\n", why);
    finish("crashed", why);
}

static _Noreturn void guest_powered_off(void)
{
    static const char *const names[] = {"caller",      "driver_state", "retry", "kernel_log",
                                        "lost_updates", "disk",         "net",   "stalled"};
    char detail[128] = "";

    if (!opt.trial)
        finish("recovered", "powered off");
    if (!report.made)
        finish("crashed", "powered off without a report");
    for (unsigned i = 0; i < ARRAY_LEN(names); i++)
        if (report.bad & 1u << i) {
            strlcat(detail, *detail ? "+" : "", sizeof detail);
            strlcat(detail, names[i], sizeof detail);
        }
    finish(!report.bad                 ? "recovered"
           : report.bad & BAD_KERNEL   ? "crashed"
           : report.bad & BAD_STALLED  ? "hung"
                                       : "silently corrupted",
           *detail ? detail : "all checks passed");
}

void *alloc_pages(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED)
        die("cannot allocate %zu bytes", size);
    return p;
}

uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/* ---- Registers. Index 31 is XZR in every encoding decoded here. ---- */

static uint64_t get_x(unsigned n) { return n == 31 ? 0 : get_reg(HV_REG_X0 + n); }

static void set_x(unsigned n, uint64_t v)
{
    if (n != 31)
        set_reg(HV_REG_X0 + n, v);
}

static void skip_insn(void) { set_reg(HV_REG_PC, get_reg(HV_REG_PC) + 4); }

/* ---- Hypercalls ---- */

static int64_t psci(void)
{
    uint64_t arg = get_x(1);

    switch ((uint32_t)get_x(0)) {
    case PSCI_VERSION:
        return 0x10001; /* 1.1 */
    case PSCI_MIGRATE_INFO_TYPE:
        return 2; /* no trusted OS to migrate */
    case PSCI_FEATURES:
        return arg == PSCI_SYSTEM_OFF || arg == PSCI_SYSTEM_RESET || arg == PSCI_CPU_ON_64
                   ? 0 : PSCI_NOT_SUPPORTED;
    case PSCI_CPU_ON_64:
        return machine_cpu_on(arg, get_x(2), get_x(3)) ? 0 : PSCI_INVALID_PARAMETERS;
    case PSCI_SYSTEM_OFF:
        guest_powered_off();
    case PSCI_SYSTEM_RESET:
        finish("crashed", "guest rebooted");
    default:
        return PSCI_NOT_SUPPORTED;
    }
}

static void handle_hvc(uint16_t imm)
{
    switch (imm) {
    case 0:
        set_x(0, psci());
        break;
    case HVC_REGISTER:
        txn_set_trampoline(get_x(0));
        effects_set_irq_counters((const uint64_t[]){get_x(1), get_x(2)});
        break;
    case HVC_ENTER:
        txn_begin();
        break;
    case HVC_COMMIT:
        if (!step_finish())
            txn_commit();
        break;
    case HVC_DIED:
        /* An oops on another vCPU is not this transaction failing. */
        if (txn_owned())
            txn_rollback("guest oops");
        break;
    case HVC_FLUSHED:
        txn_flushed();
        break;
    case HVC_ARM:
        step_arm(get_x(0));
        break;
    case HVC_PICK:
        set_x(0, step_pick_op(NUM_OPS));
        break;
    case HVC_PEER_SEQ:
        set_x(0, virtio_peer_seq());
        break;
    case HVC_REPORT:
        report.made = true;
        report.bad = get_x(0);
        report.lost = get_x(1);
        break;
    default:
        die("unknown hvc #0x%x", imm);
    }
}

/* ---- Other exits ---- */

static bool handle_mmio(uint32_t iss, uint64_t ipa)
{
    bool valid = iss >> 24 & 1, write = iss >> 6 & 1;
    unsigned rt = iss >> 16 & 31, size = 1u << (iss >> 22 & 3);
    unsigned slot = (ipa - VIRTIO_BASE) / VIRTIO_STRIDE;

    if (!valid)
        return false;
    if (ipa >= UART_BASE && ipa < UART_BASE + UART_SIZE) {
        if (write)
            uart_write(ipa - UART_BASE, get_x(rt));
        else
            set_x(rt, uart_read(ipa - UART_BASE));
    } else if (ipa >= VIRTIO_BASE && slot < VIRTIO_COUNT && virtio_enabled(slot)) {
        if (write)
            virtio_write(slot, ipa % VIRTIO_STRIDE, get_x(rt));
        else
            set_x(rt, virtio_read(slot, ipa % VIRTIO_STRIDE, size));
    } else {
        return false;
    }
    skip_insn();
    return true;
}

/* Registers the framework does not implement (PMU, OS lock, ...): RAZ/WI. */
static void handle_sysreg(uint32_t iss)
{
    if (iss & 1)
        set_x(iss >> 5 & 31, 0);
    skip_insn();
}

static void handle_exception(void)
{
    uint64_t esr = self->exit->exception.syndrome;
    uint64_t ipa = self->exit->exception.physical_address;
    unsigned ec = esr >> 26 & 0x3f;
    uint32_t iss = esr & 0x1ffffff;

    switch (ec) {
    case EC_HVC:
        handle_hvc(iss & 0xffff);
        return;
    case EC_SYSREG:
        handle_sysreg(iss);
        return;
    case EC_STEP_LOWER:
        step_handle();
        return;
    case EC_BRK: /* only trapped while stepping; it belongs to the guest */
        inject_exception(esr);
        return;
    case EC_INSN_ABORT_LOWER:
    case EC_DATA_ABORT_LOWER:
        /* RAM always stays mapped, readable and executable, so an abort on it is a
         * write (the page-table walker setting an access or dirty flag counts). It is
         * a translation fault, not a permission fault, if the page was never touched. */
        if (txn_handle_abort(ipa))
            return;
        if (ec == EC_DATA_ABORT_LOWER && handle_mmio(iss, ipa))
            return;
        break;
    }

    char why[128];
    snprintf(why, sizeof why, "unhandled exit esr=0x%llx ipa=0x%llx pc=0x%llx", esr, ipa,
             get_reg(HV_REG_PC));
    if (!txn_owned())
        die("%s", why);
    txn_rollback(why);
}

/* ---- Setup ---- */

static size_t load(const char *path, uint64_t offset, uint64_t limit)
{
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st))
        die("cannot open %s", path);
    if (st.st_size == 0 || (uint64_t)st.st_size > limit - offset)
        die("%s: empty, or does not fit in guest RAM", path);
    for (off_t done = 0; done < st.st_size;) {
        ssize_t n = read(fd, ram + offset + done, st.st_size - done);
        if (n <= 0)
            die("cannot read %s", path);
        done += n;
    }
    close(fd);
    return st.st_size;
}

/* Returns the entry point. See Documentation/arch/arm64/booting.rst. */
static uint64_t load_kernel(const char *path)
{
    uint64_t text_offset, image_size;
    size_t size = load(path, 0, INITRD_OFFSET);
    if (size < 64 || memcmp(ram + 56, "ARM\x64", 4))
        die("%s: not an arm64 Image", path);
    memcpy(&text_offset, ram + 8, 8);
    memcpy(&image_size, ram + 16, 8);
    if (text_offset != 0 || image_size > INITRD_OFFSET)
        die("%s: unsupported Image layout", path);
    return RAM_BASE;
}

static void build_dtb(const char *cmdline, size_t initrd_size)
{
    enum { PHANDLE_GIC = 1, SPI = 0, PPI = 1, LEVEL_HIGH = 4 };
    size_t gicd_size, gicr_size;
    struct fdt f;

    HV(hv_gic_get_distributor_size(&gicd_size));
    HV(hv_gic_get_redistributor_region_size(&gicr_size));

    fdt_begin(&f, ram + DTB_OFFSET, DTB_MAX);
    FDT_CELLS(&f, "#address-cells", 2);
    FDT_CELLS(&f, "#size-cells", 2);
    fdt_str(&f, "compatible", "linux,dummy-virt");
    FDT_CELLS(&f, "interrupt-parent", PHANDLE_GIC);

    fdt_node(&f, "chosen");
    fdt_str(&f, "bootargs", cmdline);
    fdt_str(&f, "stdout-path", "/uart@9000000");
    FDT_CELLS(&f, "linux,initrd-start", FDT_U64(RAM_BASE + INITRD_OFFSET));
    FDT_CELLS(&f, "linux,initrd-end", FDT_U64(RAM_BASE + INITRD_OFFSET + initrd_size));
    fdt_end_node(&f);

    fdt_node(&f, "memory@40000000");
    fdt_str(&f, "device_type", "memory");
    FDT_CELLS(&f, "reg", FDT_U64(RAM_BASE), FDT_U64(ram_size));
    fdt_end_node(&f);

    fdt_node(&f, "cpus");
    FDT_CELLS(&f, "#address-cells", 1);
    FDT_CELLS(&f, "#size-cells", 0);
    for (unsigned i = 0; i < num_cpus; i++) {
        char name[16];
        snprintf(name, sizeof name, "cpu@%u", i);
        fdt_node(&f, name);
        fdt_str(&f, "device_type", "cpu");
        fdt_str(&f, "compatible", "arm,armv8");
        fdt_str(&f, "enable-method", "psci");
        FDT_CELLS(&f, "reg", i);
        fdt_end_node(&f);
    }
    fdt_end_node(&f);

    fdt_node(&f, "psci");
    fdt_str(&f, "compatible", "arm,psci-1.0");
    fdt_str(&f, "method", "hvc");
    fdt_end_node(&f);

    fdt_node(&f, "interrupt-controller@8000000");
    fdt_str(&f, "compatible", "arm,gic-v3");
    fdt_prop(&f, "interrupt-controller", "", 0);
    FDT_CELLS(&f, "#interrupt-cells", 3);
    FDT_CELLS(&f, "reg", FDT_U64(GICD_BASE), FDT_U64(gicd_size), FDT_U64(GICR_BASE),
              FDT_U64(gicr_size));
    FDT_CELLS(&f, "phandle", PHANDLE_GIC);
    fdt_end_node(&f);

    /* Secure, non-secure, virtual, hypervisor. */
    fdt_node(&f, "timer");
    fdt_str(&f, "compatible", "arm,armv8-timer");
    FDT_CELLS(&f, "interrupts", PPI, 13, LEVEL_HIGH, PPI, 14, LEVEL_HIGH, PPI, 11,
              LEVEL_HIGH, PPI, 10, LEVEL_HIGH);
    fdt_prop(&f, "always-on", "", 0);
    fdt_end_node(&f);

    fdt_node(&f, "uart@9000000");
    fdt_str(&f, "compatible", "arm,sbsa-uart");
    FDT_CELLS(&f, "reg", FDT_U64(UART_BASE), FDT_U64(UART_SIZE));
    FDT_CELLS(&f, "interrupts", SPI, UART_SPI, LEVEL_HIGH);
    FDT_CELLS(&f, "current-speed", 115200);
    fdt_end_node(&f);

    for (unsigned i = 0; i < VIRTIO_COUNT; i++) {
        uint64_t base = VIRTIO_BASE + i * VIRTIO_STRIDE;
        char name[32];
        if (!virtio_enabled(i))
            continue;
        snprintf(name, sizeof name, "virtio@%llx", base);
        fdt_node(&f, name);
        fdt_str(&f, "compatible", "virtio,mmio");
        FDT_CELLS(&f, "reg", FDT_U64(base), FDT_U64(VIRTIO_STRIDE));
        FDT_CELLS(&f, "interrupts", SPI, VIRTIO_SPI + i, LEVEL_HIGH);
        fdt_prop(&f, "dma-coherent", "", 0);
        fdt_end_node(&f);
    }

    fdt_finish(&f);
}

static void create_gic(void)
{
    uint32_t spi_base, spi_count;
    hv_gic_config_t config = hv_gic_config_create();
    HV(hv_gic_config_set_distributor_base(config, GICD_BASE));
    HV(hv_gic_config_set_redistributor_base(config, GICR_BASE));
    HV(hv_gic_create(config));
    os_release(config);
    HV(hv_gic_get_spi_interrupt_range(&spi_base, &spi_count));
    if (spi_base != 32 || spi_count < VIRTIO_SPI + VIRTIO_COUNT)
        die("unexpected SPI range %u+%u", spi_base, spi_count);
    uart_init(spi_base + UART_SPI);
    if (opt.disk)
        virtio_enable(VIRTIO_DISK, spi_base + VIRTIO_SPI + VIRTIO_DISK);
    if (opt.net)
        virtio_enable(VIRTIO_NET, spi_base + VIRTIO_SPI + VIRTIO_NET);
}

static const char usage[] =
    "usage: vmm [options] Image initrd cmdline\n"
    "  --ram MIB          guest RAM (default 512)\n"
    "  --timeout SECONDS  call it hung after this long (default 120)\n"
    "  --smp              second vCPU; in a trial it runs the background load\n"
    "  --disk, --net      virtio devices; in a trial every operation uses them\n"
    "  --irqs             in a trial, leave interrupts on during the handler\n"
    "  --track            see every writer of a page: vCPUs take turns in the window\n"
    "  --no-rewind        roll back only the crashed vCPU, not the others or the GIC\n"
    "  --no-hold          let I/O out during the window instead of at commit\n"
    "  --seed N           run one trial: crash a random operation at a random point\n"
    "  --crash-step N     crash at the Nth instruction instead of a random one\n"
    "  --builtin-bug      crash at the operation's own bug instead\n"
    "  --no-crash         control: the same trial, but nothing crashes\n"
    "  --record FILE      append the trial's result to FILE as a line of JSON\n";

static uint64_t number(const char *s)
{
    char *end;
    uint64_t v = strtoull(s, &end, 0);
    if (!*s || *end) {
        fprintf(stderr, "vmm: bad number '%s'\n", s);
        exit(2);
    }
    return v;
}

static void parse_options(int argc, char **argv)
{
    static const struct option options[] = {
        {"ram", required_argument, 0, 'r'},     {"timeout", required_argument, 0, 't'},
        {"smp", no_argument, 0, 's'},           {"disk", no_argument, 0, 'd'},
        {"net", no_argument, 0, 'n'},           {"irqs", no_argument, 0, 'i'},
        {"track", no_argument, 0, 'w'},         {"seed", required_argument, 0, 'S'},
        {"crash-step", required_argument, 0, 'c'}, {"builtin-bug", no_argument, 0, 'b'},
        {"no-crash", no_argument, 0, 'N'},      {"record", required_argument, 0, 'R'},
        {"no-rewind", no_argument, 0, 'W'},     {"no-hold", no_argument, 0, 'H'},
        {0},
    };
    for (int c; (c = getopt_long(argc, argv, "", options, NULL)) != -1;)
        switch (c) {
        case 'r': opt.ram_mib = number(optarg); break;
        case 't': opt.timeout = number(optarg); break;
        case 's': opt.smp = true; break;
        case 'd': opt.disk = true; break;
        case 'n': opt.net = true; break;
        case 'i': opt.irqs = true; break;
        case 'w': opt.track = true; break;
        case 'S': opt.trial = true; opt.seed = number(optarg); break;
        case 'c': opt.crash_step = number(optarg); break;
        case 'b': opt.builtin_bug = true; break;
        case 'W': opt.no_rewind = true; break;
        case 'H': opt.no_hold = true; break;
        case 'N': opt.no_crash = true; break;
        case 'R': opt.record = optarg; break;
        default: fputs(usage, stderr); exit(2);
        }
    if (argc - optind != 3 || opt.ram_mib < 128 || opt.ram_mib > 2048) {
        fputs(usage, stderr);
        exit(2);
    }
}

int main(int argc, char **argv)
{
    char cmdline[1024];

    parse_options(argc, argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    num_cpus = opt.smp ? 2 : 1;
    ram_size = opt.ram_mib * MiB;
    ram = alloc_pages(ram_size);
    step_init(opt.seed, opt.crash_step);

    snprintf(cmdline, sizeof cmdline, "%s", argv[optind + 2]);
    if (opt.trial) {
        size_t n = strlen(cmdline);
        snprintf(cmdline + n, sizeof cmdline - n,
                 " rdinit=/trial rb_smp=%d rb_disk=%d rb_net=%d rb_irqs=%d rb_random=%d"
                 " rb_crash=%d",
                 opt.smp, opt.disk, opt.net, opt.irqs, !opt.builtin_bug, !opt.no_crash);
    }
    uint64_t entry = load_kernel(argv[optind]);
    size_t initrd_size = load(argv[optind + 1], INITRD_OFFSET, DTB_OFFSET);

    HV(hv_vm_create(NULL));
    create_gic();
    build_dtb(cmdline, initrd_size);
    /* The guest starts with its MMU off and so reads RAM uncached. */
    sys_dcache_flush(ram, ram_size);
    sys_icache_invalidate(ram, INITRD_OFFSET);
    HV(hv_vm_map(ram, RAM_BASE, ram_size, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
    txn_init(opt.track, !opt.no_rewind);
    virtio_set_hold(!opt.no_hold);

    machine_run(entry, RAM_BASE + DTB_OFFSET, opt.timeout, handle_exception);
    finish("hung", "timeout");
}
