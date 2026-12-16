// SPDX-License-Identifier: GPL-2.0
/*
 * udplog - stream the kernel log + an IRQ/softirq heartbeat over plain UDP,
 * using the NORMAL socket stack (sock_create_kern/kernel_sendmsg), not netpoll.
 *
 * Built-in: starts at late_initcall (retries until an IPv4 route exists, so it
 * also works if ip= / netifd configure the address later). Params (cmdline:
 * udplog.host=192.168.1.255 udplog.port=6667 udplog.peek=0x10000800,...):
 *   host    dest IPv4. Default = subnet broadcast -> no ARP / no MAC needed.
 *   port    dest UDP port.
 *   hb_ms   heartbeat period (ms).
 *   replays how many times to resend the whole log from the start (seq-tagged,
 *           so the receiver can dedupe) - covers frames lost while the link
 *           was still negotiating. replay_ms = spacing.
 *   peek    up to 12 physical register addresses read (native __raw_readl;
 *           CONFIG_SWAP_IO_SPACE makes readl byte-swap on BMIPS) in every
 *           heartbeat, e.g. the vendor iuDMA channel cfg / ring-pointer regs.
 *
 * Receiver:  tcpdump -i <if> -A -n udp port 6667     (or: nc -kul 6667)
 */
#include <linux/module.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/net.h>
#include <linux/in.h>
#include <linux/inet.h>
#include <linux/kmsg_dump.h>
#include <linux/kernel_stat.h>
#include <linux/interrupt.h>
#include <linux/irqdesc.h>
#include <linux/irqnr.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/vmstat.h>
#include <linux/hrtimer.h>
#include <linux/random.h>
#include <linux/string.h>
#include <asm/irq_regs.h>
#include <net/sock.h>
#include <net/net_namespace.h>

static char *host = "192.168.1.255";
module_param(host, charp, 0444);
static ushort port = 6667;
module_param(port, ushort, 0444);
static uint hb_ms = 200;
module_param(hb_ms, uint, 0444);
static uint replays = 2;
module_param(replays, uint, 0444);
static uint replay_ms = 4000;
module_param(replay_ms, uint, 0444);
static ulong peek[12];
static int npeek;
module_param_array(peek, ulong, &npeek, 0444);
/* Kick the BCM7038 watchdog that kexec_tch(debug_wdt) arms at the jump (this
 * kernel's wdt node is disabled, so nothing else services it; without this the
 * box is reset 85 s after the jump whether or not it is healthy). Kicked from the
 * FIFO kthread only: if the system livelocks, the kicks stop and the watchdog
 * still warm-resets back to stock. */
static bool wdt_kick = true;
module_param(wdt_kick, bool, 0444);
/* Flight recorder in the prozone free pool (survives the warm reset; stock
 * never touches 0x07fe2000-0x07ff773f): a 20 Hz hard hrtimer logs the
 * interrupted EPC/RA/status/cause/task into a 64-entry ring. */
static bool bbox = true;
module_param(bbox, bool, 0444);
/* After the boot grace period, keep kicking only while someone who can reach
 * the box says so: `echo 3600 > /sys/module/udplog/parameters/keepalive_s`
 * (over SSH, i.e. proof that the network works). A box that boots but whose
 * network is dead resets ~4 min after the jump instead of staying up forever. */
static uint keepalive_s;
module_param(keepalive_s, uint, 0644);

#define PKT_MAX	1400		/* one datagram, no IP fragmentation */
#define MAX_IRQ	128

static struct task_struct *udplog_task;
static struct socket *sock;
static struct sockaddr_in dst;
static char pkt[PKT_MAX];
static char line[1024];
static unsigned int last_irq[MAX_IRQ];
static void __iomem *peek_va[12];
static unsigned int tx_ok, tx_err;

#define UDPLOG_WDT_CMD	0x100000ecUL	/* BCM7038 wdt CMD (TIMEOUT at -4) */
static unsigned int kicks;
static unsigned long last_tx_ok_j;

/* Kick only during a boot grace period, or while UDP sends actually succeed.
 * A kernel that boots but never gets a working network must still be reset by
 * the watchdog (back to stock, black box intact) instead of being kept alive. */
static unsigned long keepalive_until;

static bool udplog_kick_allowed(void)
{
	uint ka = READ_ONCE(keepalive_s);

	if (ka) {		/* a keepalive request arrived via sysfs */
		keepalive_until = jiffies + (unsigned long)ka * HZ;
		WRITE_ONCE(keepalive_s, 0);
	}
	if (jiffies_to_msecs(jiffies - INITIAL_JIFFIES) < 150000)
		return true;	/* boot grace */
	return keepalive_until && time_before(jiffies, keepalive_until);
}

static void udplog_wdt_kick(void)
{
	void __iomem *cmd = (void __iomem *)CKSEG1ADDR(UDPLOG_WDT_CMD);

	if (!wdt_kick || !udplog_kick_allowed())
		return;
	__raw_writel(0xff00, cmd);	/* WDT_START_1 / _2 = reload + run */
	__raw_writel(0x00ff, cmd);
	kicks++;
}

/* Black box page at phys 0x07ff4000 (KSEG1, uncached):
 *  +0x00 'BBX1'  +0x04 last seq  +0x08 jiffies at last tick  +0x0c boot id
 *  +0x10 wdt kicks  +0x14 heartbeats  +0x18 uptime ms at last heartbeat
 *  +0x40..0xbf  16 x {irq, count} pairs (refreshed every heartbeat)
 *  +0x100       64 x 48-byte entries: seq, jiffies, epc, ra, status, cause,
 *               pid, preempt_count, comm[16] */
#define BB_PHYS		0x07ff4000UL
#define BB_RING		0x100
#define BB_N		64
#define BB_ENT_W	12
static struct hrtimer bb_timer;
static u32 bb_seq;
static unsigned int heartbeats;

static inline u32 __iomem *bb_base(void)
{
	return (u32 __iomem *)CKSEG1ADDR(BB_PHYS);
}

static enum hrtimer_restart udplog_bb_fn(struct hrtimer *t)
{
	u32 __iomem *b = bb_base();
	u32 __iomem *e = b + BB_RING / 4 + (bb_seq % BB_N) * BB_ENT_W;
	struct pt_regs *r = get_irq_regs();
	u32 comm[4];
	int i;

	memcpy(comm, current->comm, sizeof(comm));
	__raw_writel(bb_seq, e + 0);
	__raw_writel((u32)jiffies, e + 1);
	__raw_writel(r ? (u32)r->cp0_epc : 0, e + 2);
	__raw_writel(r ? (u32)r->regs[31] : 0, e + 3);
	__raw_writel(r ? (u32)r->cp0_status : 0, e + 4);
	__raw_writel(r ? (u32)r->cp0_cause : 0, e + 5);
	__raw_writel((u32)task_pid_nr(current), e + 6);
	__raw_writel((u32)preempt_count(), e + 7);
	for (i = 0; i < 4; i++)
		__raw_writel(comm[i], e + 8 + i);
	__raw_writel(bb_seq, b + 1);
	__raw_writel((u32)jiffies, b + 2);
	bb_seq++;
	hrtimer_forward_now(t, ms_to_ktime(50));
	return HRTIMER_RESTART;
}

static int udplog_send(const char *buf, size_t len)
{
	struct msghdr msg = {
		.msg_name = &dst, .msg_namelen = sizeof(dst),
		.msg_flags = MSG_DONTWAIT,	/* never block on sndbuf / ARP */
	};
	struct kvec iov = { .iov_base = (void *)buf, .iov_len = len };
	int ret = kernel_sendmsg(sock, &msg, &iov, 1, len);

	if (ret < 0) {
		tx_err++;
	} else {
		tx_ok++;
		last_tx_ok_j = jiffies;
	}
	return ret;
}

/* nosmp/UP: CPU 0 only. Reads desc->kstat_irqs directly (kstat_irqs_cpu is
 * not exported), so this also builds as a loadable module. */
static unsigned int udplog_irqcnt(unsigned int irq)
{
	struct irq_desc *desc = irq_to_desc(irq);

	return (desc && desc->kstat_irqs) ? per_cpu(desc->kstat_irqs->cnt, 0) : 0;
}

/* Drain new printk records, packing several lines per datagram (fewer packets:
 * the hang is packet-count driven). Returns false if a send failed. */
static bool udplog_drain(struct kmsg_dump_iter *it, int budget)
{
	size_t used = 0, len;

	while (budget-- > 0) {
		if (!kmsg_dump_get_line(it, true, line, sizeof(line) - 1, &len))
			break;
		if (used + len + 24 > PKT_MAX && used) {
			if (udplog_send(pkt, used) < 0)
				return false;
			used = 0;
		}
		used += scnprintf(pkt + used, PKT_MAX - used, "L%llu %.*s",
				  it->cur_seq - 1,	/* record seq */
				  (int)len, line);
	}
	if (used && udplog_send(pkt, used) < 0)
		return false;
	return true;
}

static void udplog_heartbeat(void)
{
	unsigned int nr = min_t(unsigned int, irq_get_nr_irqs(), MAX_IRQ);
	unsigned int i, c, slot = 0;
	size_t n;

	n = scnprintf(pkt, PKT_MAX,
		      "H j=%lu up=%ums free=%lukB tx=%u/%u kick=%u bb=%u si:T%u NR%u NT%u TL%u SC%u |",
		      jiffies, jiffies_to_msecs(jiffies - INITIAL_JIFFIES),
		      global_zone_page_state(NR_FREE_PAGES) << (PAGE_SHIFT - 10),
		      tx_ok, tx_err, kicks, bb_seq,
		      kstat_softirqs_cpu(TIMER_SOFTIRQ, 0),
		      kstat_softirqs_cpu(NET_RX_SOFTIRQ, 0),
		      kstat_softirqs_cpu(NET_TX_SOFTIRQ, 0),
		      kstat_softirqs_cpu(TASKLET_SOFTIRQ, 0),
		      kstat_softirqs_cpu(SCHED_SOFTIRQ, 0));
	rcu_read_lock();
	for (i = 0; i < nr && n < PKT_MAX - 32; i++) {
		c = udplog_irqcnt(i);
		if (c) {	/* irq=total(+delta since last heartbeat) */
			n += scnprintf(pkt + n, PKT_MAX - n, " %u=%u(+%u)",
				       i, c, c - last_irq[i]);
			if (bbox && slot < 16) {
				__raw_writel(i, bb_base() + 0x10 + slot * 2);
				__raw_writel(c, bb_base() + 0x11 + slot * 2);
				slot++;
			}
		}
		last_irq[i] = c;
	}
	rcu_read_unlock();
	if (bbox) {
		heartbeats++;
		__raw_writel(kicks, bb_base() + 4);
		__raw_writel(heartbeats, bb_base() + 5);
		__raw_writel(jiffies_to_msecs(jiffies - INITIAL_JIFFIES),
			     bb_base() + 6);
	}
	for (i = 0; i < npeek && n < PKT_MAX - 32; i++)
		n += scnprintf(pkt + n, PKT_MAX - n, " P%08lx=%08x", peek[i],
			       peek_va[i] ? __raw_readl(peek_va[i]) : 0xdeadbeef);
	pkt[n++] = '\n';
	udplog_send(pkt, n);
}

static void udplog_irq_names(void)
{
	unsigned int nr = min_t(unsigned int, irq_get_nr_irqs(), MAX_IRQ);
	struct irq_desc *desc;
	size_t n = scnprintf(pkt, PKT_MAX, "N");
	unsigned int i;

	rcu_read_lock();
	for (i = 0; i < nr && n < PKT_MAX - 40; i++) {
		desc = irq_to_desc(i);
		if (desc && desc->action && desc->action->name)
			n += scnprintf(pkt + n, PKT_MAX - n, " %u:%s(hw%lu)", i,
				       desc->action->name, desc->irq_data.hwirq);
	}
	rcu_read_unlock();
	pkt[n++] = '\n';
	udplog_send(pkt, n);
}

static int udplog_thread(void *unused)
{
	struct kmsg_dump_iter it = { .cur_seq = 0 };	/* 0 => from oldest */
	unsigned long next_hb = jiffies, next_replay, next_names = jiffies;
	unsigned long next_kick;
	unsigned int done_replays = 0;

#ifdef MODULE
	sched_set_fifo(current);	/* FIFO 50: above ksoftirqd, == threadirqs */
#else
	{	/* built-in: FIFO 99, above threaded IRQ handlers (FIFO 50) */
		struct sched_param sp = { .sched_priority = MAX_RT_PRIO - 1 };

		sched_setscheduler_nocheck(current, SCHED_FIFO, &sp);
	}
#endif

	/* Wait for a usable route: -ENETUNREACH until ip= / netifd sets an IP */
	udplog_wdt_kick();
	while (!kthread_should_stop() &&
	       udplog_send("U udplog up\n", 12) < 0) {
		udplog_wdt_kick();
		msleep(100);
	}
	next_replay = jiffies + msecs_to_jiffies(replay_ms);
	next_kick = jiffies;

	while (!kthread_should_stop()) {
		udplog_drain(&it, 32);	/* cap work per wakeup */

		if (time_after_eq(jiffies, next_kick)) {
			udplog_wdt_kick();
			next_kick = jiffies + HZ;
		}

		if (time_after_eq(jiffies, next_hb)) {
			udplog_heartbeat();
			next_hb = jiffies + msecs_to_jiffies(hb_ms);
		}
		if (time_after_eq(jiffies, next_names)) {
			udplog_irq_names();	/* re-sent: IRQs get requested late */
			next_names = jiffies + 5 * HZ;
		}
		if (done_replays < replays && time_after_eq(jiffies, next_replay)) {
			udplog_send("R replay\n", 9);
			it.cur_seq = 0;	/* clamped to oldest record by get_line */
			done_replays++;
			next_replay = jiffies + msecs_to_jiffies(replay_ms);
		}
		msleep(20);	/* HZ=100 -> 2 ticks; lets softirq/NAPI run */
	}
	return 0;
}

static int __init udplog_init(void)
{
	int i, err;

	last_tx_ok_j = jiffies;
	dst.sin_family = AF_INET;
	dst.sin_port = htons(port);
	dst.sin_addr.s_addr = in_aton(host);

	err = sock_create_kern(&init_net, AF_INET, SOCK_DGRAM, IPPROTO_UDP, &sock);
	if (err)
		return err;
	sock_set_flag(sock->sk, SOCK_BROADCAST);	/* allow x.x.x.255 */
	sock->sk->sk_allocation = GFP_ATOMIC;

	for (i = 0; i < npeek; i++)
		peek_va[i] = ioremap(peek[i], 4);

	if (bbox) {
		u32 __iomem *b = bb_base();

		__raw_writel(0x42425831, b + 0);	/* 'BBX1' */
		__raw_writel(0, b + 1);
		__raw_writel(get_random_u32(), b + 3);	/* boot id */
		for (i = 0x10; i < 0x30; i++)
			__raw_writel(0, b + i);
		hrtimer_setup(&bb_timer, udplog_bb_fn, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL_HARD);
		hrtimer_start(&bb_timer, ms_to_ktime(50), HRTIMER_MODE_REL_HARD);
	}

	udplog_task = kthread_run(udplog_thread, NULL, "udplog");
	if (IS_ERR(udplog_task)) {
		sock_release(sock);
		return PTR_ERR(udplog_task);
	}
	pr_info("udplog: streaming to %pI4:%u, wdt_kick=%d, bbox=%d @%08lx\n",
		&dst.sin_addr, port, wdt_kick, bbox, BB_PHYS);
	return 0;
}

static void __exit udplog_exit(void)
{
	int i;

	if (bbox)
		hrtimer_cancel(&bb_timer);
	kthread_stop(udplog_task);
	sock_release(sock);
	for (i = 0; i < npeek; i++)
		if (peek_va[i])
			iounmap(peek_va[i]);
}

late_initcall(udplog_init);	/* == module_init when built as a module */
module_exit(udplog_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Kernel log + IRQ heartbeat over UDP via the normal stack");
