#include "effects.h"

#include <stdarg.h>
#include <string.h>

#include "machine.h"
#include "txn.h"
#include "util.h"

static struct {
    uint64_t t_ns;
    unsigned cpu;
    const char *kind;
    char detail[64];
} list[512];
static size_t count, dropped;
static uint64_t start_ns, console_bytes;

/* Timer and inter-processor interrupts never exit to the VMM, so ask the kernel. */
static uint64_t irq_counter_ipa[MAX_CPUS], irqs_at_start[MAX_CPUS];

static uint64_t irqs_taken(unsigned cpu)
{
    uint64_t v = 0;
    const void *p = irq_counter_ipa[cpu] ? guest_ptr(irq_counter_ipa[cpu], sizeof v) : NULL;
    if (p)
        memcpy(&v, p, sizeof v);
    return v;
}

void effects_set_irq_counters(const uint64_t ipa[2])
{
    memcpy(irq_counter_ipa, ipa, sizeof irq_counter_ipa);
}

void effects_begin(void)
{
    count = dropped = 0;
    console_bytes = 0;
    start_ns = now_ns();
    for (unsigned i = 0; i < MAX_CPUS; i++)
        irqs_at_start[i] = irqs_taken(i);
}

void effect(const char *kind, const char *fmt, ...)
{
    if (!txn_active())
        return;
    if (count == ARRAY_LEN(list)) {
        dropped++;
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(list[count].detail, sizeof list[count].detail, fmt, ap);
    va_end(ap);
    list[count].t_ns = now_ns() - start_ns;
    list[count].cpu = self->index;
    list[count].kind = kind;
    count++;
}

void effect_console_byte(void)
{
    if (txn_active())
        console_bytes++;
}

void effects_write_json(FILE *f)
{
    fprintf(f, "\"irqs_cpu0\": %llu, \"irqs_cpu1\": %llu, \"console_bytes\": %llu, ",
            irqs_taken(0) - irqs_at_start[0], irqs_taken(1) - irqs_at_start[1],
            console_bytes);
    fprintf(f, "\"effects_dropped\": %zu, \"effects\": [", dropped);
    for (size_t i = 0; i < count; i++)
        fprintf(f, "%s{\"us\": %.1f, \"cpu\": %u, \"kind\": \"%s\", \"detail\": \"%s\"}",
                i ? ", " : "", list[i].t_ns / 1e3, list[i].cpu, list[i].kind,
                list[i].detail);
    fprintf(f, "]");
}
