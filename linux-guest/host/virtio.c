#include "virtio.h"

#include <arpa/inet.h>
#include <string.h>

#include "../abi.h"
#include "effects.h"
#include "machine.h"
#include "txn.h"
#include "util.h"

enum { /* registers */
    MAGIC = 0x000, VERSION = 0x004, DEVICE_ID = 0x008, VENDOR_ID = 0x00c,
    DEVICE_FEATURES = 0x010, DEVICE_FEATURES_SEL = 0x014,
    QUEUE_SEL = 0x030, QUEUE_NUM_MAX = 0x034, QUEUE_NUM = 0x038, QUEUE_READY = 0x044,
    QUEUE_NOTIFY = 0x050, INTERRUPT_STATUS = 0x060, INTERRUPT_ACK = 0x064, STATUS = 0x070,
    DESC_LOW = 0x080, DESC_HIGH = 0x084, AVAIL_LOW = 0x090, AVAIL_HIGH = 0x094,
    USED_LOW = 0x0a0, USED_HIGH = 0x0a4, CONFIG = 0x100,
};

#define QUEUE_SIZE 256
#define FEATURE_VERSION_1 (1ull << 32)
#define FEATURE_NET_MAC (1ull << 5)

#define DESC_NEXT 1
#define DESC_WRITE 2
#define AVAIL_NO_INTERRUPT 1

struct desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
};

struct chain {
    uint16_t head;
    unsigned n;
    struct desc d[QUEUE_SIZE];
};

#define SECTOR 512ull
#define DISK_BYTES (8 * MiB)
enum { BLK_IN = 0, BLK_OUT = 1 };
enum { BLK_OK = 0, BLK_IOERR = 1 };

enum { NET_RX = 0, NET_TX = 1 };
#define NET_HEADER 12
#define MAX_FRAME 1526

static struct device {
    bool enabled;
    uint32_t intid;
    bool held; /* notified during the open transaction */
    struct virtio_state s;
} devices[VIRTIO_COUNT];

static const uint8_t mac[6] = {0x52, 0x54, 0, 0, 0, 1};
static uint8_t *disk;
static uint64_t peer_seq;
static bool hold;

void virtio_enable(unsigned slot, uint32_t intid)
{
    devices[slot].enabled = true;
    devices[slot].intid = intid;
    if (slot == VIRTIO_DISK)
        disk = alloc_pages(DISK_BYTES);
}

bool virtio_enabled(unsigned slot) { return devices[slot].enabled; }
uint64_t virtio_peer_seq(void) { return peer_seq; }

static void update_irq(struct device *d)
{
    HV(hv_gic_set_spi(d->intid, d->s.interrupt != 0));
}

void virtio_save(struct virtio_state out[VIRTIO_COUNT])
{
    for (unsigned i = 0; i < VIRTIO_COUNT; i++)
        out[i] = devices[i].s;
}

void virtio_restore(const struct virtio_state in[VIRTIO_COUNT])
{
    for (unsigned i = 0; i < VIRTIO_COUNT; i++) {
        devices[i].s = in[i];
        devices[i].held = false;
        if (devices[i].enabled)
            update_irq(&devices[i]);
    }
}

/* ---- Guest memory. A rollback can hand us nonsense, hence the checks. ---- */

static const void *readable(uint64_t ipa, size_t len)
{
    const void *p = guest_ptr(ipa, len);
    if (!p)
        die("virtio: guest passed bad address 0x%llx+%zu", ipa, len);
    return p;
}

/* For writes: also puts the old contents in the undo log. */
static void *writable(uint64_t ipa, size_t len)
{
    void *p = (void *)readable(ipa, len);
    txn_log_device_write(ipa, len);
    return p;
}

/* ---- Queues ---- */

static bool pop(struct virtqueue *q, struct chain *c)
{
    const uint16_t *avail = readable(q->avail, 4 + 2 * q->num);
    const struct desc *table = readable(q->desc, sizeof *table * q->num);

    if (!q->ready || q->next_avail == __atomic_load_n(&avail[1], __ATOMIC_ACQUIRE))
        return false;
    c->head = avail[2 + q->next_avail++ % q->num];
    c->n = 0;
    for (uint16_t i = c->head;; i = c->d[c->n - 1].next) {
        if (i >= q->num || c->n == q->num)
            die("virtio: guest passed a bad descriptor chain");
        c->d[c->n++] = table[i];
        if (!(c->d[c->n - 1].flags & DESC_NEXT))
            return true;
    }
}

static void push(struct device *d, struct virtqueue *q, uint16_t head, uint32_t written)
{
    const uint16_t *avail = readable(q->avail, 2);
    uint8_t *used = writable(q->used, 4 + 8 * q->num);
    uint32_t entry[2] = {head, written};

    memcpy(used + 4 + 8 * (q->next_used++ % q->num), entry, sizeof entry);
    __atomic_store_n((uint16_t *)(used + 2), q->next_used, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!(__atomic_load_n(avail, __ATOMIC_RELAXED) & AVAIL_NO_INTERRUPT)) {
        d->s.interrupt |= 1;
        effect("interrupt", "%s", d == &devices[VIRTIO_DISK] ? "disk" : "net");
        update_irq(d);
    }
}

/* ---- Disk ---- */

static void serve_disk(struct device *d)
{
    struct virtqueue *q = &d->s.queues[0];
    struct chain c;

    while (pop(q, &c)) {
        struct { uint32_t type, reserved; uint64_t sector; } header;
        uint8_t status = BLK_OK;
        uint32_t written = 0;

        if (c.n < 2 || c.d[0].len < sizeof header || c.d[c.n - 1].len < 1)
            die("virtio: guest passed a bad disk request");
        memcpy(&header, readable(c.d[0].addr, sizeof header), sizeof header);
        if (header.type != BLK_IN && header.type != BLK_OUT)
            status = BLK_IOERR;

        uint64_t offset = header.sector * SECTOR;
        for (unsigned i = 1; i < c.n - 1 && status == BLK_OK; i++) {
            uint32_t len = c.d[i].len;
            if (header.sector > DISK_BYTES / SECTOR || len > DISK_BYTES - offset) {
                status = BLK_IOERR;
            } else if (header.type == BLK_OUT) {
                memcpy(disk + offset, readable(c.d[i].addr, len), len);
                effect("disk_write", "sector %llu, %u bytes", offset / SECTOR, len);
            } else {
                memcpy(writable(c.d[i].addr, len), disk + offset, len);
                written += len;
                effect("disk_read", "sector %llu, %u bytes", offset / SECTOR, len);
            }
            offset += len;
        }
        *(uint8_t *)writable(c.d[c.n - 1].addr, 1) = status;
        push(d, q, c.head, written + 1);
    }
}

/* ---- Network ---- */

static void deliver(struct device *d, const uint8_t *frame, size_t len)
{
    struct virtqueue *q = &d->s.queues[NET_RX];
    uint8_t packet[NET_HEADER + MAX_FRAME] = {[10] = 1}; /* num_buffers = 1 */
    size_t total = NET_HEADER + len, done = 0;
    struct chain c;

    if (!pop(q, &c)) {
        effect("packet_dropped", "%zu bytes", len);
        return;
    }
    memcpy(packet + NET_HEADER, frame, len);
    for (unsigned i = 0; i < c.n && done < total; i++) {
        size_t n = c.d[i].len < total - done ? c.d[i].len : total - done;
        memcpy(writable(c.d[i].addr, n), packet + done, n);
        done += n;
    }
    effect("packet_in", "%zu bytes", len);
    push(d, q, c.head, done);
}

static void serve_net(struct device *d)
{
    struct virtqueue *q = &d->s.queues[NET_TX];
    struct chain c;

    while (pop(q, &c)) {
        uint8_t packet[NET_HEADER + MAX_FRAME];
        size_t len = 0;
        uint16_t type;
        uint64_t seq;

        for (unsigned i = 0; i < c.n; i++) {
            if (c.d[i].len > sizeof packet - len)
                die("virtio: guest sent an oversized frame");
            memcpy(packet + len, readable(c.d[i].addr, c.d[i].len), c.d[i].len);
            len += c.d[i].len;
        }
        push(d, q, c.head, 0);
        if (len < NET_HEADER + FRAME_LEN)
            continue;
        memcpy(&type, packet + NET_HEADER + 12, sizeof type);
        memcpy(&seq, packet + NET_HEADER + 14, sizeof seq);
        type = ntohs(type);
        effect("packet_out", "type 0x%x, seq %llu", type, seq);
        if (type == ETH_TYPE_JOURNAL)
            peer_seq = seq;
        else if (type == ETH_TYPE_LOAD)
            deliver(d, packet + NET_HEADER, len - NET_HEADER);
    }
}

static void serve(unsigned slot)
{
    if (slot == VIRTIO_DISK)
        serve_disk(&devices[slot]);
    else
        serve_net(&devices[slot]);
}

void virtio_set_hold(bool on) { hold = on; }

void virtio_release(void)
{
    for (unsigned i = 0; i < VIRTIO_COUNT; i++)
        if (devices[i].held) {
            devices[i].held = false;
            serve(i);
        }
}

/* ---- Registers ---- */

static uint64_t features(unsigned slot)
{
    return FEATURE_VERSION_1 | (slot == VIRTIO_NET ? FEATURE_NET_MAC : 0);
}

static uint32_t read_config(unsigned slot, uint32_t offset, unsigned size)
{
    uint8_t config[64] = {0};
    uint64_t sectors = DISK_BYTES / SECTOR;
    uint32_t v = 0;

    if (slot == VIRTIO_DISK)
        memcpy(config, &sectors, sizeof sectors);
    else
        memcpy(config, mac, sizeof mac);
    if (size <= sizeof v && offset <= sizeof config - size)
        memcpy(&v, config + offset, size);
    return v;
}

uint32_t virtio_read(unsigned slot, uint32_t offset, unsigned size)
{
    struct virtio_state *s = &devices[slot].s;

    effect("mmio_read", "%s +0x%x", slot == VIRTIO_DISK ? "disk" : "net", offset);
    if (offset >= CONFIG)
        return read_config(slot, offset - CONFIG, size);
    switch (offset) {
    case MAGIC: return 0x74726976;
    case VERSION: return 2;
    case DEVICE_ID: return slot == VIRTIO_DISK ? 2 : 1;
    case VENDOR_ID: return 0x79746f74;
    case DEVICE_FEATURES:
        return s->features_sel < 2 ? features(slot) >> (32 * s->features_sel) : 0;
    case QUEUE_NUM_MAX: return s->queue_sel < ARRAY_LEN(s->queues) ? QUEUE_SIZE : 0;
    case QUEUE_READY:
        return s->queue_sel < ARRAY_LEN(s->queues) ? s->queues[s->queue_sel].ready : 0;
    case INTERRUPT_STATUS: return s->interrupt;
    case STATUS: return s->status;
    default: return 0;
    }
}

static void set_low(uint64_t *v, uint32_t x) { *v = (*v & ~0xffffffffull) | x; }
static void set_high(uint64_t *v, uint32_t x) { *v = (*v & 0xffffffffull) | (uint64_t)x << 32; }

void virtio_write(unsigned slot, uint32_t offset, uint32_t value)
{
    struct device *d = &devices[slot];
    struct virtio_state *s = &d->s;
    struct virtqueue *q = &s->queues[s->queue_sel < ARRAY_LEN(s->queues) ? s->queue_sel : 0];

    effect("mmio_write", "%s +0x%x = 0x%x", slot == VIRTIO_DISK ? "disk" : "net", offset,
           value);
    switch (offset) {
    case DEVICE_FEATURES_SEL: s->features_sel = value; break;
    case QUEUE_SEL: s->queue_sel = value; break;
    case QUEUE_NUM:
        if (value == 0 || value > QUEUE_SIZE)
            die("virtio: guest set queue size %u", value);
        q->num = value;
        break;
    case QUEUE_READY: q->ready = value; break;
    case DESC_LOW: set_low(&q->desc, value); break;
    case DESC_HIGH: set_high(&q->desc, value); break;
    case AVAIL_LOW: set_low(&q->avail, value); break;
    case AVAIL_HIGH: set_high(&q->avail, value); break;
    case USED_LOW: set_low(&q->used, value); break;
    case USED_HIGH: set_high(&q->used, value); break;
    case QUEUE_NOTIFY:
        if (slot == VIRTIO_NET && value == NET_RX)
            break; /* new receive buffers are picked up when a packet arrives */
        if (hold && txn_active()) {
            effect("held", "%s request", slot == VIRTIO_DISK ? "disk" : "net");
            d->held = true;
        } else {
            serve(slot);
        }
        break;
    case INTERRUPT_ACK:
        s->interrupt &= ~value;
        update_irq(d);
        break;
    case STATUS:
        if (value == 0) {
            *s = (struct virtio_state){0};
            update_irq(d);
        } else {
            s->status = value;
        }
        break;
    }
}
