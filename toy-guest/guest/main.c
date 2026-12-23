/* Guest-side driver: call every service cleanly and with every kind of crash, and
 * check that only the clean calls had any effect. */
#include "services.h"

long call_probed(long (*fn)(void), uint64_t *intact);

static uint64_t failures;

#define HVC3(imm, a, b, c)                                              \
    do {                                                                \
        register uint64_t x0 __asm__("x0") = (uint64_t)(a);             \
        register uint64_t x1 __asm__("x1") = (uint64_t)(b);             \
        register uint64_t x2 __asm__("x2") = (uint64_t)(c);             \
        __asm__ volatile("hvc %0" :: "i"(imm), "r"(x0), "r"(x1), "r"(x2) : "memory"); \
    } while (0)

#define CHECK(cond)                                     \
    do {                                                \
        if (!(cond)) {                                  \
            failures++;                                 \
            HVC3(HVC_FAIL, #cond, service, kind);       \
        }                                               \
    } while (0)

static bool list_ok(uint64_t first)
{
    const struct node *prev = &list_head;
    for (int i = 0; i < LIST_NODES; i++) {
        const struct node *n = prev->next;
        if (!n || n == &list_head || n->prev != prev ||
            n->value != (first + i) % LIST_NODES)
            return false;
        prev = n;
    }
    return prev->next == &list_head && list_head.prev == prev;
}

/* done[s] = clean calls so far; it fully determines each service's state. */
static void check_state(const uint64_t *done, int service, int kind)
{
    const volatile struct frame *window = (const volatile struct frame *)WINDOW_VA;
    uint64_t n = done[SVC_REMAP];

    CHECK(counter.value == done[SVC_COUNTER]);
    CHECK(counter.shadow == done[SVC_COUNTER]);
    CHECK(list_ok(done[SVC_LIST] % LIST_NODES));
    CHECK(account.locked == 0);
    CHECK(account.from == LOCK_TOTAL - done[SVC_LOCK]);
    CHECK(account.to == done[SVC_LOCK]);
    CHECK(current_frame == n % 2);
    CHECK(window_pte() == frame_pte(n % 2));
    CHECK(window->tag == n % 2); /* through the TLB, not the table */
    CHECK(frames[0].touched == n / 2);
    CHECK(frames[1].touched == (n + 1) / 2);
}

void guest_main(void)
{
    static long (*const services[SVC_COUNT])(void) = {
        [SVC_COUNTER] = svc_counter,
        [SVC_LIST] = svc_list,
        [SVC_LOCK] = svc_lock,
        [SVC_REMAP] = svc_remap,
    };
    uint64_t done[SVC_COUNT] = {0};
    uint64_t commits = 0, rollbacks = 0;

    services_init();

    for (int service = 0; service < SVC_COUNT; service++) {
        /* A clean call follows each crash: the service must still work. */
        for (int step = 1; step < 2 * CRASH_COUNT; step++) {
            int kind = step % 2 ? CRASH_NONE : step / 2;
            uint64_t intact;

            crash_switch[service] = kind;
            long ret = call_probed(services[service], &intact);
            crash_switch[service] = CRASH_NONE;

            if (kind == CRASH_NONE) {
                CHECK(ret == 0);
                done[service]++;
                commits++;
            } else {
                CHECK(ret == -TOY_EIO);
                rollbacks++;
            }
            CHECK(intact);
            check_state(done, service, kind);
        }
    }
    HVC3(HVC_DONE, failures, commits, rollbacks);
}
