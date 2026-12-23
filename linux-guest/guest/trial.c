/*
 * /trial: one randomised crash in a fresh boot, with background load on the second CPU.
 *
 * The VMM's seed picks the operation and the instruction it dies on. Everything found
 * wrong afterwards goes to the VMM as BAD_* bits; the VMM names the outcome.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../abi.h"
#include "common.h"

/* ---- Background load, on CPU 1 ----
 *
 * Each cell holds a value and its checksum. What a cell should hold is known from the
 * loop counter, which lives in a register: if a rollback takes memory back but not this
 * CPU's registers, the two disagree on the next visit.
 */

#define CELL_BYTES 16384 /* one per VMM page */
#define NUM_CELLS 8
#define DISK_SLOTS 64
#define SECTOR 512

struct cell {
	uint64_t value, checksum;
} __attribute__((aligned(CELL_BYTES)));

static volatile struct shared {
	struct cell cells[NUM_CELLS];
	uint64_t rounds, lost, bad_disk, bad_net;
	int stop;
} *shared;

static uint64_t checksum(uint64_t v)
{
	v = (v ^ v >> 30) * 0xbf58476d1ce4e5b9u;
	return v ^ v >> 27;
}

static void memory_load(uint64_t *counter)
{
	uint64_t n = *counter;

	for (int i = 0; i < 20000; i++, n++) {
		volatile struct cell *c = &shared->cells[n % NUM_CELLS];
		uint64_t want = n < NUM_CELLS ? 0 : n - NUM_CELLS;

		if (c->value != want || c->checksum != checksum(want))
			shared->lost++;
		c->value = n;
		c->checksum = checksum(n);
	}
	*counter = n;
}

/* Writes a block, then checks an older one. */
static void disk_load(int fd, uint64_t round)
{
	static uint64_t block[SECTOR / 8] __attribute__((aligned(SECTOR)));
	off_t slot = round % DISK_SLOTS, old = (round + 1) % DISK_SLOTS;

	for (size_t i = 0; i < SECTOR / 8; i++)
		block[i] = checksum(round + i);
	if (pwrite(fd, block, SECTOR, JOURNAL_BYTES + slot * SECTOR) != SECTOR)
		shared->bad_disk++;
	if (round < DISK_SLOTS)
		return;
	if (pread(fd, block, SECTOR, JOURNAL_BYTES + old * SECTOR) != SECTOR)
		shared->bad_disk++;
	for (size_t i = 0; i < SECTOR / 8; i++)
		if (block[i] != checksum(round + 1 - DISK_SLOTS + i)) {
			shared->bad_disk++;
			break;
		}
}

static int open_socket(void)
{
	struct sockaddr_ll addr = {
		.sll_family = AF_PACKET,
		.sll_protocol = htons(ETH_TYPE_LOAD),
	};
	struct timeval timeout = { .tv_sec = 1 }; /* a transaction holds packets back */
	struct ifreq ifr = { .ifr_name = "eth0" };
	int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_TYPE_LOAD));

	/* Not if_nametoindex(): it wants a socket family this kernel lacks. */
	need(fd >= 0 && !ioctl(fd, SIOCGIFINDEX, &ifr), "eth0");
	addr.sll_ifindex = ifr.ifr_ifindex;
	need(!bind(fd, (struct sockaddr *)&addr, sizeof(addr)), "packet socket");
	need(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), "timeout");
	return fd;
}

/* Sends a numbered frame and expects the peer to echo exactly that one. */
static void net_load(int fd, uint64_t round)
{
	unsigned char frame[FRAME_LEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	uint16_t type = htons(ETH_TYPE_LOAD);
	uint64_t seq = 0;

	memcpy(frame + 12, &type, sizeof(type));
	memcpy(frame + ETH_HLEN, &round, sizeof(round));
	if (send(fd, frame, sizeof(frame), 0) != sizeof(frame)) {
		shared->bad_net++;
		return;
	}
	if (recv(fd, frame, sizeof(frame), 0) == sizeof(frame))
		memcpy(&seq, frame + ETH_HLEN, sizeof(seq));
	if (seq != round) {
		shared->bad_net++;
		while (recv(fd, frame, sizeof(frame), MSG_DONTWAIT) > 0)
			; /* resynchronise */
	}
}

static void pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	need(!sched_setaffinity(0, sizeof(set), &set), "sched_setaffinity");
}

static pid_t start_load(bool disk, bool net)
{
	uint64_t counter = 0, round = 0;
	int disk_fd = -1, net_fd = -1;
	pid_t pid = fork();

	need(pid >= 0, "fork");
	if (pid)
		return pid;

	pin(1);
	if (disk) {
		disk_fd = open("/dev/vda", O_RDWR | O_DIRECT);
		need(disk_fd >= 0, "/dev/vda");
	}
	if (net)
		net_fd = open_socket();
	for (; !shared->stop; round++) {
		memory_load(&counter);
		if (disk)
			disk_load(disk_fd, round);
		if (net)
			net_load(net_fd, round + 1);
		shared->rounds++;
	}
	_exit(0);
}

static bool load_progresses(void)
{
	uint64_t rounds = shared->rounds;

	for (int i = 0; i < 100; i++) {
		usleep(10 * 1000);
		if (shared->rounds > rounds + 1)
			return true;
	}
	return false;
}

static bool stop_load(pid_t pid)
{
	shared->stop = 1;
	for (int i = 0; i < 100; i++) {
		if (waitpid(pid, NULL, WNOHANG) == pid)
			return true;
		usleep(10 * 1000);
	}
	return false;
}

/* ---- The trial ---- */

static unsigned int check(const struct state *before)
{
	struct state now = look();
	unsigned int bad = 0;

	for (int p = 0; p < NUM_PROBES; p++)
		if (now.probe[p])
			bad |= BAD_STATE;
	if (leaked(before, &now))
		bad |= BAD_STATE;
	if (kernel_complained(before, &now))
		bad |= BAD_KERNEL;
	if (probe(RB_PROBE_DISK))
		bad |= BAD_DISK;
	if (probe(RB_PROBE_NET))
		bad |= BAD_NET;
	return bad;
}

int main(void)
{
	bool smp = option("rb_smp", 0), disk = option("rb_disk", 0), net = option("rb_net", 0);
	bool random = option("rb_random", 1), crash = option("rb_crash", 1);
	unsigned int bad;
	pid_t load = 0;
	char params[64];

	snprintf(params, sizeof(params), "irqs=%ld disk=%d net=%d", option("rb_irqs", 0), disk,
		 net);
	setup(params);
	pin(0);

	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	need(shared != MAP_FAILED, "mmap");
	if (smp) {
		load = start_load(disk, net);
		need(load_progresses(), "background load");
	}

	/* Two warm-up calls, so that the measured one takes the usual path. */
	int op = ioctl(dev, RB_PICK);
	need(op >= 0 && op < RB_NUM_CASES, "RB_PICK");
	for (int i = 0; i < 2; i++)
		need(fire(cases[op].cmd, 0) == 0, cases[op].name);
	if (random) {
		need(!ioctl(dev, RB_ARM, STEP_COUNT), "RB_ARM");
		need(fire(cases[op].cmd, 0) == 0, cases[op].name);
	}
	struct state before = look();
	need(check(&before) == 0, "checks before the crash");
	if (shared->lost || shared->bad_disk || shared->bad_net) {
		printf("init: load before the crash: lost %lu, disk %lu, net %lu\n",
		       shared->lost, shared->bad_disk, shared->bad_net);
		finish(false);
	}

	/* The control run is stepped as well, so that its window lasts as long. */
	if (random)
		need(!ioctl(dev, RB_ARM, crash ? STEP_INJECT : STEP_COUNT), "RB_ARM");
	int fired = fire(cases[op].cmd, crash && !random);

	bad = fired == (crash ? EIO : 0) ? 0 : BAD_CALLER;
	bad |= check(&before);
	if (fire(cases[op].cmd, 0))
		bad |= BAD_RETRY;
	if (smp && !(load_progresses() && stop_load(load)))
		bad |= BAD_STALLED;
	bad |= check(&before);
	if (shared->lost)
		bad |= BAD_MEMORY;
	if (shared->bad_disk)
		bad |= BAD_DISK;
	if (shared->bad_net)
		bad |= BAD_NET;

	ioctl(dev, RB_REPORT, bad | (unsigned long)shared->lost << 32);
	finish(true);
}
