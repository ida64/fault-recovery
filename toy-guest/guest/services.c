#include "services.h"

#define PTE_NORMAL_RW_XN (0x703ull | 3ull << 53)

/* Deliberately not static: crash_now() is opaque, so every store made before it
 * is really in memory when the service dies. */
struct counter counter;
struct node list_head, list_nodes[LIST_NODES];
struct account account;
struct frame frames[2];
uint64_t current_frame;
uint64_t crash_switch[SVC_COUNT];

extern uint64_t l3_table[];
void crash_now(uint64_t kind);

static volatile struct frame *const window = (volatile struct frame *)WINDOW_VA;
static volatile uint64_t *const window_slot =
    &l3_table[(WINDOW_VA - RAM_BASE) >> PAGE_SHIFT];

static void crash_point(int service)
{
    if (crash_switch[service] != CRASH_NONE)
        crash_now(crash_switch[service]);
}

uint64_t window_pte(void) { return *window_slot; }
uint64_t frame_pte(uint64_t frame) { return (uint64_t)&frames[frame] | PTE_NORMAL_RW_XN; }

/* Break-before-make. */
static void map_window(uint64_t frame)
{
    *window_slot = 0;
    __asm__ volatile("dsb ishst\n tlbi vaae1is, %0\n dsb ish\n isb"
                     :: "r"((uint64_t)WINDOW_VA >> 12) : "memory");
    *window_slot = frame_pte(frame);
    __asm__ volatile("dsb ishst\n isb" ::: "memory");
}

void services_init(void)
{
    struct node *prev = &list_head;
    for (int i = 0; i < LIST_NODES; i++) {
        struct node *n = &list_nodes[i];
        n->value = i;
        n->prev = prev;
        prev->next = n;
        prev = n;
    }
    prev->next = &list_head;
    list_head.prev = prev;

    account.from = LOCK_TOTAL;
    frames[1].tag = 1;
    map_window(0);
}

/* Bump a counter and its shadow. Dies with the two out of step. */
long do_svc_counter(void)
{
    counter.value++;
    crash_point(SVC_COUNTER);
    counter.shadow++;
    return 0;
}

/* Move the first node to the tail. Dies with that node on no list. */
long do_svc_list(void)
{
    struct node *n = list_head.next;
    list_head.next = n->next;
    n->next->prev = &list_head;
    n->next = n->prev = 0;
    crash_point(SVC_LIST);
    n->prev = list_head.prev;
    n->next = &list_head;
    n->prev->next = n;
    list_head.prev = n;
    return 0;
}

/* Move one unit between balances. Dies holding the lock, one unit missing. */
long do_svc_lock(void)
{
    while (__atomic_exchange_n(&account.locked, 1, __ATOMIC_ACQUIRE))
        ;
    account.from--;
    crash_point(SVC_LOCK);
    account.to++;
    __atomic_store_n(&account.locked, 0, __ATOMIC_RELEASE);
    return 0;
}

/* Point the window at the other frame. Dies with the new PTE live, cached in the
 * TLB and written through, but current_frame still naming the old frame. */
long do_svc_remap(void)
{
    uint64_t next = !current_frame;
    map_window(next);
    window->touched++;
    crash_point(SVC_REMAP);
    current_frame = next;
    return 0;
}
