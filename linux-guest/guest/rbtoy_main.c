// SPDX-License-Identifier: GPL-2.0
/*
 * A deliberately buggy driver. Each buggy ioctl dies partway through changing shared
 * state. With rollback=1 it runs as a VMM transaction and fails with -EIO; with
 * rollback=0 the same code oopses normally and leaves its mess behind.
 *
 * The operations run with preemption off, and with IRQs masked unless irqs=1, so they
 * must not sleep: mutex_trylock() and GFP_ATOMIC only.
 *
 * disk=1 and net=1 make every operation also write a journal block and send a packet.
 * Both leave the machine, so a rollback cannot take them back.
 */
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/etherdevice.h>
#include <linux/fs.h>
#include <linux/kdebug.h>
#include <linux/kernel_stat.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>

#include "../abi.h"
#include "rbtoy.h"

static bool rollback = true;
module_param(rollback, bool, 0444);
static bool irqs;
module_param(irqs, bool, 0444);
static bool disk;
module_param(disk, bool, 0444);
static bool net;
module_param(net, bool, 0444);

long rb_window_checked(long (*handler)(unsigned int, bool), unsigned int cmd, bool bug);
void rb_recover(void);

/* Arguments are evaluated before any register is set: evaluating one may call. */
#define HVC(imm, a, b, c)                                                       \
	({                                                                      \
		unsigned long a_ = (unsigned long)(a);                          \
		unsigned long b_ = (unsigned long)(b);                          \
		unsigned long c_ = (unsigned long)(c);                          \
		register unsigned long x0 asm("x0") = a_;                       \
		register unsigned long x1 asm("x1") = b_;                       \
		register unsigned long x2 asm("x2") = c_;                       \
		asm volatile("hvc %1" : "+r"(x0) : "i"(imm), "r"(x1), "r"(x2)   \
			     : "memory");                                       \
		x0;                                                             \
	})

/* ---- Shared state ---- */

static unsigned long count_a, count_b; /* always equal */
static int *volatile nothing;

static DEFINE_MUTEX(lock);
static unsigned long balance_from = 1000, balance_to; /* sum is 1000, under lock */

struct item {
	struct list_head node;
};
static LIST_HEAD(items);

static void *published;

#define CANARY 0x600dca9a600dca9aUL
#define NUM_OBJS 64
struct obj {
	unsigned long canary;
	struct obj *link;
	unsigned long buf[6];
};
static struct kmem_cache *obj_cache;
static struct obj *objs[NUM_OBJS];
static struct obj *writer, *neighbour; /* neighbour sits right after writer */

/* ---- Effects outside the machine ---- */

static u64 op_seq; /* operations so far; the journal and the peer should agree */

static struct file *disk_file;
static struct page *journal_page;
static struct bio journal_bio;
static struct bio_vec journal_vec;
static DECLARE_COMPLETION(journal_done);
static bool journal_pending;

static struct net_device *netdev;

static void journal_end_io(struct bio *bio)
{
	complete(&journal_done);
}

/* Starts the write. We cannot wait for it here: that would sleep. */
static void write_journal(void)
{
	*(u64 *)page_address(journal_page) = op_seq;
	bio_init(&journal_bio, file_bdev(disk_file), &journal_vec, 1,
		 REQ_OP_WRITE | REQ_SYNC | REQ_NOWAIT);
	__bio_add_page(&journal_bio, journal_page, JOURNAL_BYTES, 0);
	journal_bio.bi_end_io = journal_end_io;
	reinit_completion(&journal_done);
	journal_pending = true;
	submit_bio(&journal_bio);
}

/* The way netpoll transmits, because the usual path does not allow masked IRQs. */
static long send_packet(void)
{
	struct netdev_queue *txq = netdev_get_tx_queue(netdev, 0);
	struct sk_buff *skb = alloc_skb(LL_RESERVED_SPACE(netdev) + FRAME_LEN, GFP_ATOMIC);
	long ret = -EBUSY;
	struct ethhdr *eth;

	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, LL_RESERVED_SPACE(netdev));
	eth = skb_put_zero(skb, FRAME_LEN);
	skb_reset_mac_header(skb);
	eth_broadcast_addr(eth->h_dest);
	ether_addr_copy(eth->h_source, netdev->dev_addr);
	eth->h_proto = htons(ETH_TYPE_JOURNAL);
	memcpy(eth + 1, &op_seq, sizeof(op_seq));
	skb->protocol = eth->h_proto;
	skb->dev = netdev;
	skb_set_queue_mapping(skb, 0);

	/* Transmit completion takes this lock from a softirq, so keep those out. With IRQs
	 * masked they already are, and enabling them again would not be allowed. */
	if (irqs)
		local_bh_disable();
	__netif_tx_lock(txq, smp_processor_id());
	if (!netif_xmit_frozen_or_stopped(txq) &&
	    netdev_start_xmit(skb, netdev, txq, false) == NETDEV_TX_OK)
		ret = 0;
	__netif_tx_unlock(txq);
	if (irqs)
		local_bh_enable();
	if (ret)
		dev_kfree_skb_any(skb);
	return ret;
}

/* ---- Buggy operations ---- */

static long op_counters(bool bug)
{
	WRITE_ONCE(count_a, count_a + 1);
	if (bug)
		WRITE_ONCE(*nothing, 1);
	WRITE_ONCE(count_b, count_b + 1);
	return 0;
}

static long op_mutex(bool bug)
{
	if (!mutex_trylock(&lock))
		return -EBUSY;
	balance_from--;
	BUG_ON(bug);
	balance_to++;
	mutex_unlock(&lock);
	return 0;
}

static long op_list(bool bug)
{
	struct item *new = kmalloc(sizeof(*new), GFP_ATOMIC);

	if (!new)
		return -ENOMEM;
	if (bug) {
		/* list_add() up to, but not including, its last store. */
		struct list_head *next = items.next;

		new->node.next = next;
		new->node.prev = &items;
		WRITE_ONCE(next->prev, &new->node);
		BUG();
	}
	list_add(&new->node, &items);
	return 0;
}

static long op_alloc(bool bug)
{
	unsigned long *new = kmalloc(RB_LEAK_BYTES, GFP_ATOMIC | __GFP_NOWARN);

	if (!new)
		return -ENOMEM;
	WRITE_ONCE(*new, 1);
	BUG_ON(bug);
	kfree(xchg(&published, new));
	return 0;
}

static long op_corrupt(bool bug)
{
	unsigned long *p = writer->buf;
	unsigned long *end = bug ? (unsigned long *)(neighbour->buf)
				 : p + ARRAY_SIZE(writer->buf);

	OPTIMIZER_HIDE_VAR(p);
	while (p < end)
		WRITE_ONCE(*p++, 0x4141414141414141UL);
	/* After an overrun this follows a smashed pointer. */
	return READ_ONCE(neighbour->link->canary) == CANARY ? 0 : -EUCLEAN;
}

static long run_op(unsigned int cmd, bool bug)
{
	op_seq++;
	if (disk)
		write_journal();
	if (net) {
		long ret = send_packet();

		if (ret)
			return ret;
	}

	switch (cmd) {
	case RB_NULL_DEREF:
		return op_counters(bug);
	case RB_MUTEX_HELD:
		return op_mutex(bug);
	case RB_HALF_LIST:
		return op_list(bug);
	case RB_UNPUBLISHED:
		return op_alloc(bug);
	case RB_CORRUPT:
		return op_corrupt(bug);
	default:
		return -ENOTTY;
	}
}

/* ---- Probes ---- */

static long probe_lock(void)
{
	bool ok;

	if (!mutex_trylock(&lock))
		return -EBUSY;
	ok = balance_from + balance_to == 1000;
	mutex_unlock(&lock);
	return ok ? 0 : -EUCLEAN;
}

static long probe_list(void)
{
	struct list_head *prev = &items, *p;

	for (p = items.next; p != &items; prev = p, p = p->next)
		if (p->prev != prev)
			return -EUCLEAN;
	return items.prev == prev ? 0 : -EUCLEAN;
}

static long wait_for_journal(void)
{
	if (journal_pending && !wait_for_completion_timeout(&journal_done, 2 * HZ))
		return -ETIMEDOUT;
	journal_pending = false;
	return 0;
}

static long probe_disk(void)
{
	struct bio_vec vec;
	struct bio bio;
	struct page *page;
	long ret = wait_for_journal();

	if (!disk || ret)
		return ret;
	page = alloc_page(GFP_KERNEL);
	if (!page)
		return -ENOMEM;
	bio_init(&bio, file_bdev(disk_file), &vec, 1, REQ_OP_READ);
	__bio_add_page(&bio, page, JOURNAL_BYTES, 0);
	ret = submit_bio_wait(&bio);
	if (!ret && *(u64 *)page_address(page) != op_seq)
		ret = -EUCLEAN;
	bio_uninit(&bio);
	__free_page(page);
	return ret;
}

static long probe_net(void)
{
	return !net || HVC(HVC_PEER_SEQ, 0, 0, 0) == op_seq ? 0 : -EUCLEAN;
}

/* ---- Entry hook ---- */

static long rbtoy_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned long flags = 0;
	long ret;

	switch (cmd) {
	case RB_PROBE_COUNTERS:
		return count_a == count_b ? 0 : -EUCLEAN;
	case RB_PROBE_LOCK:
		return probe_lock();
	case RB_PROBE_LIST:
		return probe_list();
	case RB_PROBE_NEIGHBOUR:
		return neighbour->canary == CANARY && neighbour->link == writer ?
			0 : -EUCLEAN;
	case RB_PROBE_DISK:
		return probe_disk();
	case RB_PROBE_NET:
		return probe_net();
	case RB_ARM:
		HVC(HVC_ARM, arg, 0, 0);
		return 0;
	case RB_PICK:
		return HVC(HVC_PICK, 0, 0, 0);
	case RB_REPORT:
		HVC(HVC_REPORT, (u32)arg, arg >> 32, 0);
		return 0;
	}

	ret = wait_for_journal();
	if (ret)
		return ret;

	/* The same with rollback off, so both modes run the same code. */
	preempt_disable();
	if (!irqs)
		local_irq_save(flags);
	if (rollback)
		ret = rb_window_checked(run_op, cmd, arg);
	else
		ret = run_op(cmd, arg);
	if (!irqs)
		local_irq_restore(flags);
	preempt_enable();
	return ret;
}

/* ---- Crash hook ---- */

static int rbtoy_die(struct notifier_block *nb, unsigned long event, void *data)
{
	if (event == DIE_OOPS)
		HVC(HVC_DIED, 0, 0, 0);
	/* Still here: no transaction of ours was open, so this is an ordinary oops. */
	return NOTIFY_DONE;
}

static struct notifier_block die_nb = {
	.notifier_call = rbtoy_die,
	.priority = INT_MAX,
};

/* ---- Setup ---- */

static const struct file_operations rbtoy_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = rbtoy_ioctl,
};

static struct miscdevice rbtoy_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "rbtoy",
	.fops = &rbtoy_fops,
};

static void free_objs(void)
{
	for (int i = 0; i < NUM_OBJS; i++)
		if (objs[i])
			kmem_cache_free(obj_cache, objs[i]);
	kmem_cache_destroy(obj_cache);
}

/* Slab order is random, so look for the closest pair of objects. */
static int make_objs(void)
{
	unsigned long best = PAGE_SIZE;

	obj_cache = kmem_cache_create("rbtoy_obj", sizeof(struct obj), 0,
				      SLAB_NO_MERGE, NULL);
	if (!obj_cache)
		return -ENOMEM;
	for (int i = 0; i < NUM_OBJS; i++) {
		objs[i] = kmem_cache_zalloc(obj_cache, GFP_KERNEL);
		if (!objs[i])
			return -ENOMEM;
		objs[i]->canary = CANARY;
	}
	for (int i = 0; i < NUM_OBJS; i++)
		for (int j = 0; j < NUM_OBJS; j++) {
			unsigned long gap = (unsigned long)objs[j] - (unsigned long)objs[i];

			if (i != j && gap < best) {
				best = gap;
				writer = objs[i];
				neighbour = objs[j];
			}
		}
	if (!writer)
		return -EAGAIN;
	neighbour->link = writer;
	return 0;
}

static int open_devices(void)
{
	int ret;

	if (disk) {
		journal_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!journal_page)
			return -ENOMEM;
		disk_file = bdev_file_open_by_path("/dev/vda",
						   BLK_OPEN_READ | BLK_OPEN_WRITE,
						   NULL, NULL);
		if (IS_ERR(disk_file))
			return PTR_ERR(disk_file);
	}
	if (net) {
		netdev = dev_get_by_name(&init_net, "eth0");
		if (!netdev)
			return -ENODEV;
		rtnl_lock();
		ret = dev_open(netdev, NULL);
		rtnl_unlock();
		if (ret)
			return ret;
	}
	return 0;
}

/* Lets the VMM count the interrupts each CPU takes during a transaction. */
static phys_addr_t irq_count_pa(int cpu)
{
	return cpu_online(cpu) ? virt_to_phys(&kstat_cpu(cpu).irqs_sum) : 0;
}

/* Nothing here is undone on failure: the runner treats that as fatal. */
static int __init rbtoy_init(void)
{
	int ret = make_objs();

	if (ret)
		goto err_objs;
	ret = open_devices();
	if (ret)
		goto err_objs;
	if (rollback) {
		HVC(HVC_REGISTER, rb_recover, irq_count_pa(0), irq_count_pa(1));
		ret = register_die_notifier(&die_nb);
		if (ret)
			goto err_objs;
	}
	ret = misc_register(&rbtoy_dev);
	if (ret)
		goto err_die;
	return 0;

err_die:
	if (rollback)
		unregister_die_notifier(&die_nb);
err_objs:
	free_objs();
	return ret;
}

/* No module_exit: the VMM holds a pointer to rb_recover, so never unload. */
module_init(rbtoy_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Buggy driver for hypervisor rollback");
