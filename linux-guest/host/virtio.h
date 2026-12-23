/* virtio-mmio disk (in memory, blank at start) and network card. The other end of the
 * network is a peer that echoes the background load and tracks the driver's packets. */
#ifndef VIRTIO_H
#define VIRTIO_H

#include <stdbool.h>
#include <stdint.h>

#define VIRTIO_BASE 0x0a000000ull
#define VIRTIO_STRIDE 0x1000ull
#define VIRTIO_COUNT 2 /* slot 0: disk, slot 1: network */

enum { VIRTIO_DISK = 0, VIRTIO_NET = 1 };

struct virtqueue {
    uint32_t num, ready;
    uint64_t desc, avail, used; /* guest physical */
    uint16_t next_avail, next_used;
};

/* Device state mirrored by driver state in guest RAM, so part of the snapshot. The
 * disk's contents and the packets already sent are not. */
struct virtio_state {
    uint32_t features_sel, queue_sel, status, interrupt;
    struct virtqueue queues[2];
};

void virtio_enable(unsigned slot, uint32_t intid);
bool virtio_enabled(unsigned slot);
uint32_t virtio_read(unsigned slot, uint32_t offset, unsigned size);
void virtio_write(unsigned slot, uint32_t offset, uint32_t value);
void virtio_save(struct virtio_state out[VIRTIO_COUNT]);
void virtio_restore(const struct virtio_state in[VIRTIO_COUNT]);

/* With hold on, requests made during a transaction wait: a commit serves them, and a
 * rollback takes them back out of the queues along with the rest of guest RAM. So a
 * handler must not wait for its own I/O. */
void virtio_set_hold(bool on);
void virtio_release(void); /* after a commit */
uint64_t virtio_peer_seq(void);

#endif
