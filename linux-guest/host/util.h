#ifndef UTIL_H
#define UTIL_H

#include <Hypervisor/Hypervisor.h>
#include <stdint.h>

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define MiB (1ull << 20)

#define HV(call)                                                             \
    do {                                                                     \
        hv_return_t r_ = (call);                                             \
        if (r_ != HV_SUCCESS)                                                \
            die("%s: hv error 0x%x", #call, (unsigned)r_);                   \
    } while (0)

_Noreturn void die(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void *alloc_pages(size_t size); /* zeroed, and only backed once touched */
uint64_t now_ns(void);

#endif
