// SPDX-License-Identifier: GPL-2.0
/*
 * bcm63xx-xdsl.c — open driver for the Broadcom BCM63168/63268 DSL core
 * (DHIF mailbox + shared-SDRAM MIPS PHY), for the mainline bmips 6.x kernel.
 *
 * Loads the vendor PHY image (adsl_phy.bin) verbatim and drives it over the
 * reverse-engineered mailbox. Every step mirrors the stock adsldd sequence,
 * reconstructed from disassembly and validated against a live stock modem.
 * Nothing autostarts by default: bring-up is
 * stepped by hand through debugfs (see docs/README.md#dsl-vdsl2).
 *
 * Stock sequence reproduced here (AdslCoreHwReset + __BcmAdslCoreStart):
 *   ctrl &= ~6; ctrl |= 5; ctrl &= ~2              PHY held, clocks on
 *   load LMEM seg -> LMEM, SDRAM seg -> page+0xCE000, marker @page_top-8
 *   clear xface (0x70 B @ LMEM+0x5FF90), xface->sdram_base = KSEG1(image)
 *   DHIF INTMASK: ack pending, |= 1
 *   ctrl |= 7                                       PHY runs
 *   poll until the PHY has initialised sbSta (<= 500 ms)
 *   wait status 0x116 (OEM data address)  -> send {0x118,0xff} (SNR filter)
 *                                         -> send AFE info (0x106/0x16f)
 *   start: send 0x106/0x19c (extra cfg), then 0x103 START_PHYSICAL_LAYER
 *          with G.992.3/G.992.5/G.993.2 blocks in the shared pool.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/firmware.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/gpio/consumer.h>
#include <linux/debugfs.h>
#include <linux/reset/bcm63xx_pmb.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/pkt_sched.h>

/* MMIO: Broadcom registers and the PHY's LMEM/SDRAM structures are native
 * big-endian; use the raw accessors like OpenWrt's bmips drivers do
 * (readl/ioread32 may byte-swap depending on SWAP_IO_SPACE). */
#include "bcm63xx-xdsl-regs.h"
#include "vant6-startcfg.h"

#define DRV_NAME		"bcm63xx-xdsl"
#define XDSL_FW_NAME		"adsl_phy.bin"

/*
 * Per-chip differences. BCM63381 (TG788): same mailbox protocol, but the PHY
 * MIPS is held/released through the PMC: BPCM misc_control (+0x30) of PMB
 * device VDSL3_MIPS (bus 1, device 12) instead of the 63268 ctrl register;
 * the interface block sits at LMEM+0x4FF90 (default and image trailer of the
 * TG788 adsl_phy.bin); the AFE info carries the raw PERF chip id.
 * Sources:, Broadcom GPL pmc_dsl.c.
 */
struct xdsl_chip {
	u32	xface_off;
	bool	pmb_mips;
};

static const struct xdsl_chip xdsl_63268 = { .xface_off = ADSL_PHY_XFACE_OFFSET };
static const struct xdsl_chip xdsl_63381 = { .xface_off = 0x0004FF90u, .pmb_mips = true };

#define XDSL_PMB_VDSL3_MIPS	12		/* device on PMB bus 1 */
#define XDSL_BPCM_MISC_CTRL	0x30
#define XDSL_MIPS_EXT_MCLK_RST	BIT(26)
#define XDSL_MIPS_EXT_MCLK_EN	BIT(27)
#define XDSL_MIPS_POR_RESET_N	BIT(28)
#define XDSL_MIPS_RESET_N	BIT(29)
#define XDSL_PAGE_SIZE		0x200000u	/* phyDesc+0x2c, live */
#define XDSL_PHY_FOOTPRINT	0x129BB0u	/* phyDesc+0x08, live (incl. BSS) */
#define XDSL_XFACE_SIZE		0x70u
#define XDSL_KSEG1(pa)		(0xA0000000u | (u32)(pa))
#define XDSL_CHIPID_PHYS	0x10000000u
#define XDSL_RING_WAIT_MS	500		/* stock: sltiu ..., 0x1f4 */
#define XDSL_MAX_REC		1024		/* sanity bound for one record */

static bool autostart;
module_param(autostart, bool, 0444);
MODULE_PARM_DESC(autostart, "load+start at probe (default off: step via debugfs)");

static uint phy_feat = VANT6_PHY_FEAT;
module_param(phy_feat, uint, 0644);
MODULE_PARM_DESC(phy_feat, "PHY feature word for command encoding (live A2pv6F039x6: 0x1B7B1)");

static bool cmd_wakeup;
module_param(cmd_wakeup, bool, 0644);
MODULE_PARM_DESC(cmd_wakeup, "ring DHIF doorbell after each command (stock acCmdWakeup=0: off)");

enum xdsl_state { XS_IDLE, XS_WAIT_HS, XS_READY, XS_STARTED, XS_ERROR };
static const char * const xs_name[] = { "idle", "wait-handshake", "ready", "started", "error" };

struct bcm63xx_xdsl {
	struct device		*dev;
	void __iomem		*dhif, *lmem, *ctrl, *page, *pmb;
	const struct xdsl_chip	*chip;
	u32			chip_id;
	phys_addr_t		page_pa;
	u32			pool_cur;	/* phys; shared pool grows down */
	struct xdsl_xface __iomem *xface;
	struct gpio_desc	*afe_pwr;
	u32			afe_id, chip_rev;
	int			irq;
	struct work_struct	rx_work, hs_work;
	struct mutex		lock;		/* state + command ring */
	enum xdsl_state		state;
	u32			oem_phy;
	u32			train_state, train_val;
	unsigned long		n_status, n_cmds, n_printf, n_exc, n_resync, n_irq;
	u8			vce_mac[6];	/* vectoring VCE (status 0x19d) */
	bool			vce_valid;
	unsigned long		n_erb_frames, n_erb_drop;
	struct dentry		*dbg;
};

/* ---- register helpers --------------------------------------------------- */
static inline u32 dhif_rd(struct bcm63xx_xdsl *x, u32 off) { return __raw_readl(x->dhif + off); }
static inline void dhif_wr(struct bcm63xx_xdsl *x, u32 off, u32 v) { __raw_writel(v, x->dhif + off); }
static inline u32 ctrl_rd(struct bcm63xx_xdsl *x) { return __raw_readl(x->ctrl); }
static inline void ctrl_wr(struct bcm63xx_xdsl *x, u32 v) { __raw_writel(v, x->ctrl); }

/* BPCM read-modify-write, one bit at a time as pmc_dsl_mipscore_enable() does */
static int xdsl_bpcm_bit(struct bcm63xx_xdsl *x, u32 bit, bool set)
{
	u32 v;
	int ret = bpcm_rd(x->pmb, XDSL_PMB_VDSL3_MIPS, XDSL_BPCM_MISC_CTRL, &v);

	if (ret)
		return ret;
	v = set ? v | bit : v & ~bit;
	return bpcm_wr(x->pmb, XDSL_PMB_VDSL3_MIPS, XDSL_BPCM_MISC_CTRL, v);
}

static u32 xdsl_mips_ctrl(struct bcm63xx_xdsl *x)
{
	u32 v = 0;

	if (x->chip->pmb_mips)
		bpcm_rd(x->pmb, XDSL_PMB_VDSL3_MIPS, XDSL_BPCM_MISC_CTRL, &v);
	else
		v = ctrl_rd(x);
	return v;
}

/* hold the PHY MIPS in reset (clocks on on the 63268) */
static int xdsl_phy_hold(struct bcm63xx_xdsl *x)
{
	int ret;

	if (!x->chip->pmb_mips) {
		ctrl_wr(x, (ctrl_rd(x) & ~6u) | 5u);	/* HwReset +0xac..+0xe8 */
		ctrl_wr(x, ctrl_rd(x) & ~2u);
		return 0;
	}
	ret = xdsl_bpcm_bit(x, XDSL_MIPS_RESET_N, false);
	ret = ret ?: xdsl_bpcm_bit(x, XDSL_MIPS_POR_RESET_N, false);
	ret = ret ?: xdsl_bpcm_bit(x, XDSL_MIPS_EXT_MCLK_EN, false);
	ret = ret ?: xdsl_bpcm_bit(x, XDSL_MIPS_EXT_MCLK_RST, false);
	return ret;
}

static int xdsl_phy_run(struct bcm63xx_xdsl *x)
{
	int ret;

	if (!x->chip->pmb_mips) {
		ctrl_wr(x, ctrl_rd(x) | XDSL_CTRL_RUN);
		return 0;
	}
	ret = xdsl_bpcm_bit(x, XDSL_MIPS_EXT_MCLK_EN, true);
	ret = ret ?: xdsl_bpcm_bit(x, XDSL_MIPS_EXT_MCLK_RST, true);
	ret = ret ?: xdsl_bpcm_bit(x, XDSL_MIPS_POR_RESET_N, true);
	ret = ret ?: xdsl_bpcm_bit(x, XDSL_MIPS_RESET_N, true);
	return ret;
}

/* PHY-view / host-KSEG1 address -> our mapping (live-confirmed windows) */
static void __iomem *xdsl_phy2host(struct bcm63xx_xdsl *x, u32 a)
{
	u32 off;

	if ((a >> 24) == XDSL_PHY_LMEM_VIEW_TAG)
		return x->lmem + (a & XDSL_PHY_LMEM_MASK);
	if ((a & 0xF0000000u) == XDSL_PHY_SDRAM_VIEW) {
		off = a & XDSL_PHY_SDRAM_MASK;
		return off < XDSL_PAGE_SIZE ? x->page + off : NULL;
	}
	if ((a & 0xE0000000u) == 0xA0000000u) {		/* host KSEG1 pointer */
		off = (a & 0x1FFFFFFFu) - (u32)x->page_pa;
		return off < XDSL_PAGE_SIZE ? x->page + off : NULL;
	}
	return NULL;
}

/* shared pool: stock AdslCoreSharedMemInit/Alloc, top of page, grows down */
static u32 xdsl_pool_alloc(struct bcm63xx_xdsl *x, u32 size, void __iomem **va)
{
	u32 floor = (u32)x->page_pa + XDSL_PHY_SDRAM_LINK_OFF + XDSL_PHY_FOOTPRINT;

	size = ALIGN(size, 4);
	if (x->pool_cur - size < floor)
		return 0;
	x->pool_cur -= size;
	*va = x->page + (x->pool_cur - (u32)x->page_pa);
	return x->pool_cur;
}

/* ---- command ring (host -> PHY), FlattenBufferCommandWrite semantics ---- */
static int xdsl_cmd_write(struct bcm63xx_xdsl *x, const u32 *w, unsigned int n)
{
	struct xdsl_ring __iomem *r = &x->xface->sb_cmd;
	u32 start = __raw_readl(&r->start), send = __raw_readl(&r->stretch_end);
	u32 end = __raw_readl(&r->end), rd = __raw_readl(&r->read_ptr);
	u32 wp = __raw_readl(&r->write_ptr), len = n * 4, nw;
	void __iomem *dst;
	unsigned int i;
	int room;

	if (!start || !send || !end)
		return -ENODEV;			/* PHY has not set up its rings */
	room = (int)(rd - wp);
	if (room <= 0)
		room = (int)(end - wp);
	if (room - 1 < 0x18 || room - 1 < (int)(len + 4))
		return -ENOSPC;
	dst = xdsl_phy2host(x, wp);
	if (!dst)
		return -EFAULT;
	for (i = 0; i < n; i++)
		__raw_writel(w[i], dst + 4 * i);
	__raw_writel(XDSL_RING_SENTINEL, dst + len);
	nw = wp + len + 4;			/* writer steps past the sentinel */
	if (nw < send) {
		__raw_writel(nw, &r->write_ptr);
	} else if (rd != start) {
		__raw_writel(nw, &r->stretch_ptr);	/* record ran into overflow area */
		__raw_writel(start, &r->write_ptr);
	} else {
		return -EBUSY;			/* reader parked at start: full */
	}
	wmb();
	if (cmd_wakeup)
		dhif_wr(x, DHIF_HOST_MSG, DHIF_HOST_MSG_KICK);
	x->n_cmds++;
	dev_dbg(x->dev, "cmd 0x%x (%u words)\n", w[0], n);
	return 0;
}

static int xdsl_cmd_simple(struct bcm63xx_xdsl *x, u32 op, u32 val)
{
	u32 w[2] = { op, val };

	return xdsl_cmd_write(x, w, 2);
}

/* 0x103 START_PHYSICAL_LAYER encoding (FlattenCommand case + c7) */
static unsigned int xdsl_flatten_start(const u8 *p, u32 f, u32 *w)
{
	unsigned int n = 0;

#define B32(o) get_unaligned_be32(p + (o))
#define B16(o) ((u32)get_unaligned_be16(p + (o)))
	w[n++] = B32(0x00);
	w[n++] = B32(0x04);
	w[n++] = B32(0x08);
	w[n++] = p[0x56];
	w[n++] = B16(0x54);
	if (f & XDSL_PHYFEAT_ALT_LAYOUT) {
		w[n++] = B16(0x4c); w[n++] = B16(0x4e); w[n++] = B16(0x50); w[n++] = B16(0x52);
	}
	if (f & XDSL_PHYFEAT_BLK_A) {
		w[n++] = B16(0x2c); w[n++] = B16(0x2e); w[n++] = B16(0x30); w[n++] = B16(0x32);
		w[n++] = B32(0x28);
	}
	if (f & XDSL_PHYFEAT_BLK_B) {
		w[n++] = B16(0x38); w[n++] = B16(0x3a); w[n++] = B16(0x3c); w[n++] = B16(0x3e);
		w[n++] = B32(0x34);
	}
	if (f & XDSL_PHYFEAT_BLK_C) {
		w[n++] = B16(0x44); w[n++] = B16(0x46); w[n++] = B16(0x48); w[n++] = B16(0x4a);
		w[n++] = B32(0x40);
	}
	w[n++] = B32(0x10); w[n++] = B32(0x0c); w[n++] = B32(0x14); w[n++] = B16(0x1c);
	if (f & XDSL_PHYFEAT_EXTRA_GAP)
		w[n++] = B32(0x58);		/* G.992.3 block */
	if (f & XDSL_PHYFEAT_BLK_C)
		w[n++] = B32(0x5c);		/* G.992.5 block */
	if ((f & XDSL_PHYFEAT_TAIL) && (B32(0x08) & 0x02000000u))
		w[n++] = B32(0x60);		/* G.993.2 block */
#undef B32
#undef B16
	return n;
}

/* ---- PHY printf (status 0x110): fmt + %s args live in PHY memory -------- */
static void xdsl_read_str(struct bcm63xx_xdsl *x, u32 a, char *buf, size_t len)
{
	void __iomem *s = xdsl_phy2host(x, a);
	size_t i;

	if (!s) {
		scnprintf(buf, len, "<%08x>", a);
		return;
	}
	for (i = 0; i + 1 < len; i++) {
		buf[i] = __raw_readb(s + i);
		if (!buf[i])
			return;
	}
	buf[i] = 0;
}

static void xdsl_phy_printf(struct bcm63xx_xdsl *x, void __iomem *rec)
{
	char fmt[160], out[256], spec[16], sarg[96];
	u32 nargs = __raw_readl(rec + 8), ai = 0;
	size_t o = 0;
	const char *p;

	xdsl_read_str(x, __raw_readl(rec + 4), fmt, sizeof(fmt));
	for (p = fmt; *p && o + 1 < sizeof(out); p++) {
		size_t k = 0;
		u32 arg;

		if (*p != '%') {
			out[o++] = *p;
			continue;
		}
		if (p[1] == '%') {
			out[o++] = '%';
			p++;
			continue;
		}
		spec[k++] = *p++;
		while (*p && strchr("-+ #0123456789.", *p) && k < sizeof(spec) - 3)
			spec[k++] = *p++;
		while (*p == 'l' || *p == 'h')
			p++;			/* PHY args are 32-bit */
		if (!*p)
			break;
		arg = ai < nargs ? __raw_readl(rec + 12 + 4 * ai) : 0;
		ai++;
		spec[k++] = *p;
		spec[k] = 0;
		switch (*p) {
		case 's':
			xdsl_read_str(x, arg, sarg, sizeof(sarg));
			o += scnprintf(out + o, sizeof(out) - o, spec, sarg);
			break;
		case 'd': case 'i':
			o += scnprintf(out + o, sizeof(out) - o, spec, (int)arg);
			break;
		case 'u': case 'x': case 'X': case 'o': case 'c':
			o += scnprintf(out + o, sizeof(out) - o, spec, arg);
			break;
		default:
			o += scnprintf(out + o, sizeof(out) - o, "<%%%c:%08x>", *p, arg);
		}
	}
	out[min(o, sizeof(out) - 1)] = 0;
	strim(out);
	dev_info(x->dev, "PHY: %s\n", out);
	x->n_printf++;
}

/* ---- status ring (PHY -> host), FlattenBufferStatusRead semantics ------- */
/* length of a record without its sentinel; decoded layouts first, then a
 * sentinel scan for the custom layouts we have not decoded yet */
static int xdsl_status_len(void __iomem *rec, u32 code, u32 room)
{
	u32 l;

	switch (code) {
	case DSL_ST_TRAINING:	l = 12; break;
	case DSL_ST_PRINTF:	l = 12 + 4 * min_t(u32, __raw_readl(rec + 8), 64); break;
	case DSL_ST_EXCEPTION:	l = 0x84 + 4 * min_t(u32, __raw_readl(rec + 0x80), 64); break;
	case DSL_ST_OEM_DATA_ADDR: l = 8; break;
	case DSL_ST_ATM: case DSL_ST_CONNECT_INFO: case 0x106: case DSL_ST_DSP_CONTROL:
	case DSL_ST_G997: case 0x114: case 0x117: case 0x11e: case 0x120: case 0x121:
	case 0x128: case DSL_ST_STATUS_BUF_CHANGE: case DSL_ST_CMD_BUF_CHANGE:
		l = 0;			/* undecoded: scan */
		break;
	default:		l = 8; break;	/* plain {code, value} */
	}
	if (l && l + 4 <= room && __raw_readl(rec + l) == XDSL_RING_SENTINEL)
		return l;
	for (l = 8; l + 4 <= min_t(u32, room, XDSL_MAX_REC); l += 4)
		if (__raw_readl(rec + l) == XDSL_RING_SENTINEL)
			return l;
	return -EINVAL;
}

/* ---- G.993.5 vectoring backchannel (ERB over Ethernet on ptm0) ----------
 * Stock: AdslCoreIntTaskHandler status 0x196 -> BcmXdslSendErrorSamples;
 * frame layout = Lantiq GPL ltq-vectoring `struct erb_head`. */
static void xdsl_vect_send(struct bcm63xx_xdsl *x, u32 phy_ptr)
{
	void __iomem *es = xdsl_phy2host(x, phy_ptr);
	struct net_device *nd;
	u16 line, sync, nbytes, off = 0;
	u8 seg = 0;

	if (!es || !x->vce_valid) {
		x->n_erb_drop++;
		return;
	}
	line = __raw_readw(es);
	sync = __raw_readw(es + 2);
	nbytes = __raw_readw(es + 4);
	if (!nbytes || nbytes > XDSL_ERB_MAX_BYTES)
		return;
	nd = dev_get_by_name(&init_net, XDSL_PTM_IFNAME);
	if (!nd || !netif_running(nd)) {
		x->n_erb_drop++;
		if (nd)
			dev_put(nd);
		return;
	}
	while (off < nbytes) {
		u16 chunk = min_t(u16, nbytes - off, XDSL_ERB_MAX_SEG);
		unsigned int flen = ETH_HLEN + XDSL_ERB_HDR_LEN + chunk;
		struct sk_buff *skb = alloc_skb(flen + NET_SKB_PAD, GFP_KERNEL);
		u8 *h;

		if (!skb) {
			x->n_erb_drop++;
			break;
		}
		skb_reserve(skb, NET_SKB_PAD);
		h = skb_put(skb, flen);
		memcpy(h, x->vce_mac, ETH_ALEN);
		memcpy(h + 6, nd->dev_addr, ETH_ALEN);
		put_unaligned_be16(XDSL_ERB_HDR_LEN + chunk, h + 12);	/* 802.3 length */
		h[14] = 0xaa; h[15] = 0xaa; h[16] = 0x03;		/* LLC */
		h[17] = 0x00; h[18] = 0x19; h[19] = 0xa7;		/* ITU-T OUI */
		h[20] = 0x00; h[21] = 0x03;				/* backchannel PID */
		put_unaligned_be16(line, h + 22);
		put_unaligned_be16(sync, h + 24);
		h[26] = seg | (off + chunk >= nbytes ? 0xc0 : 0);	/* last: |= 0xC0 */
		memcpy_fromio(h + 27, es + 6 + off, chunk);
		skb_reset_mac_header(skb);
		skb->dev = nd;
		skb->priority = TC_PRIO_CONTROL;
		skb->protocol = htons(ETH_P_802_2);
		dev_queue_xmit(skb);
		x->n_erb_frames++;
		off += chunk;
		seg++;
	}
	dev_put(nd);
}

/* ptm0 carrier follows the line: decoupled, found by name (no module deps) */
static void xdsl_set_ptm_carrier(struct bcm63xx_xdsl *x, bool up)
{
	struct net_device *nd = dev_get_by_name(&init_net, XDSL_PTM_IFNAME);

	if (!nd)
		return;
	if (up && !netif_carrier_ok(nd)) {
		netif_carrier_on(nd);
		dev_info(x->dev, "line up -> %s carrier on\n", XDSL_PTM_IFNAME);
	} else if (!up && netif_carrier_ok(nd)) {
		netif_carrier_off(nd);
		dev_info(x->dev, "line down -> %s carrier off\n", XDSL_PTM_IFNAME);
	}
	dev_put(nd);
}

static void xdsl_handle_status(struct bcm63xx_xdsl *x, void __iomem *rec, u32 code, u32 len)
{
	x->n_status++;
	switch (code) {
	case DSL_ST_VECT_MAC: {			/* VceMacAddress {u8 mac[6]; u8 type} */
		void __iomem *m = xdsl_phy2host(x, __raw_readl(rec + 4));

		if (m && __raw_readb(m + 6) == 0) {	/* addressType 0 = MAC */
			memcpy_fromio(x->vce_mac, m, ETH_ALEN);
			x->vce_valid = true;
			dev_info(x->dev, "vectoring: VCE MAC %pM\n", x->vce_mac);
		}
		break;
	}
	case DSL_ST_VECT_ERR_SAMPLES:		/* VectorErrorSample in PHY memory */
		xdsl_vect_send(x, __raw_readl(rec + 4));
		break;
	case DSL_ST_OEM_DATA_ADDR:
		x->oem_phy = __raw_readl(rec + 4);
		dev_info(x->dev, "M3: PHY handshake, OEM data @%08x\n", x->oem_phy);
		if (x->state == XS_WAIT_HS)
			schedule_work(&x->hs_work);
		break;
	case DSL_ST_PRINTF:
		xdsl_phy_printf(x, rec);
		break;
	case DSL_ST_EXCEPTION:
		x->n_exc++;
		dev_err(x->dev, "PHY EXCEPTION: epc?=%08x ra?=%08x (%u stack words)\n",
			__raw_readl(rec + 4), __raw_readl(rec + 8), __raw_readl(rec + 0x80));
		print_hex_dump(KERN_ERR, "phy-exc: ", DUMP_PREFIX_OFFSET, 16, 4,
			       (void __force *)rec, min_t(u32, len, 0x84), false);
		break;
	case DSL_ST_TRAINING:
		x->train_state = __raw_readl(rec + 4);
		x->train_val = __raw_readl(rec + 8);
		dev_info(x->dev, "training: state %u value %u\n", x->train_state, x->train_val);
		if (x->train_state == DSL_TRAIN_STARTED_G994P1)	/* retrain from scratch */
			xdsl_set_ptm_carrier(x, false);
		break;
	case DSL_ST_CONNECT_INFO:		/* rates negotiated: line is up */
		dev_info(x->dev, "connect info (len %u) -> showtime\n", len);
		xdsl_set_ptm_carrier(x, true);
		break;
	default:
		dev_dbg(x->dev, "status 0x%x len %u w1=%08x\n", code, len,
			len >= 8 ? __raw_readl(rec + 4) : 0);
	}
}

static void xdsl_rx_work(struct work_struct *w)
{
	struct bcm63xx_xdsl *x = container_of(w, struct bcm63xx_xdsl, rx_work);
	struct xdsl_ring __iomem *r;
	unsigned int budget = 256;

	if (!x->xface)		/* nothing loaded yet (e.g. a PHY left running by stock) */
		return;
	r = &x->xface->sb_sta;
	while (budget--) {
		u32 start = __raw_readl(&r->start), end = __raw_readl(&r->end);
		u32 rd = __raw_readl(&r->read_ptr), wp = __raw_readl(&r->write_ptr);
		void __iomem *rec;
		u32 code, room;
		int len;

		if (!start || !end || rd == wp)
			break;
		if ((int)(wp - rd) < 0) {		/* writer wrapped */
			u32 sp = __raw_readl(&r->stretch_ptr);

			if (rd == sp) {
				__raw_writel(start, &r->read_ptr);
				continue;
			}
			room = sp - rd;
		} else {
			room = wp - rd;
		}
		rec = xdsl_phy2host(x, rd);
		if (!rec)
			break;
		code = __raw_readl(rec) & DSL_STATUS_CODE_MASK;
		len = xdsl_status_len(rec, code, room);
		if (len < 0) {				/* stock: resync read = write */
			x->n_resync++;
			dev_warn(x->dev, "status 0x%x: no sentinel, resync\n", code);
			__raw_writel(wp, &r->read_ptr);
			break;
		}
		xdsl_handle_status(x, rec, code, len);
		__raw_writel(rd + len + 4, &r->read_ptr);
	}
}

static irqreturn_t xdsl_irq(int irq, void *data)
{
	struct bcm63xx_xdsl *x = data;
	u32 v = dhif_rd(x, DHIF_INTSTATUS);

	dhif_wr(x, DHIF_INTSTATUS, v);		/* write back = W1C ack (stock) */
	if (!(v & DHIF_MSGINT_BIT))
		return IRQ_NONE;
	if (!x->xface)
		return IRQ_HANDLED;
	x->n_irq++;
	schedule_work(&x->rx_work);
	return IRQ_HANDLED;
}

/* ---- firmware load + PHY run -------------------------------------------- */
static int xdsl_parse_fw(const struct firmware *fw, u32 *lo, u32 *ll, u32 *so, u32 *sl)
{
	const struct xdsl_fw_hdr *h = (const void *)fw->data;

	if (fw->size < sizeof(*h) || be32_to_cpu(h->magic) != XDSL_FW_MAGIC)
		return -EINVAL;
	*lo = be32_to_cpu(h->lmem_off);  *ll = be32_to_cpu(h->lmem_len);
	*so = be32_to_cpu(h->sdram_off); *sl = be32_to_cpu(h->sdram_len);
	if (*lo + *ll != *so || *so + *sl != fw->size)
		return -EINVAL;
	return 0;
}

static int xdsl_load(struct bcm63xx_xdsl *x)
{
	const struct firmware *fw;
	struct xdsl_ring __iomem *s;
	u32 lo, ll, so, sl, v;
	unsigned long t;
	int ret;

	if (x->state != XS_IDLE && x->state != XS_ERROR)
		return -EBUSY;

	ret = request_firmware(&fw, XDSL_FW_NAME, x->dev);
	if (ret)
		return dev_err_probe(x->dev, ret, "missing /lib/firmware/%s\n", XDSL_FW_NAME);
	ret = xdsl_parse_fw(fw, &lo, &ll, &so, &sl);
	if (!ret && (ll > x->chip->xface_off || XDSL_PHY_SDRAM_LINK_OFF + sl > XDSL_PAGE_SIZE))
		ret = -E2BIG;
	if (ret) {
		release_firmware(fw);
		dev_err(x->dev, "bad PHY image (%d)\n", ret);
		return ret;
	}

	if (x->afe_pwr) {				/* line-driver power (GPIO 10) */
		gpiod_set_value_cansleep(x->afe_pwr, 1);
		msleep(10);
	}

	/* hold the PHY MIPS before touching its memory */
	ret = xdsl_phy_hold(x);
	if (ret) {
		release_firmware(fw);
		dev_err(x->dev, "cannot hold the PHY MIPS (%d)\n", ret);
		return ret;
	}
	dev_info(x->dev, "PHY MIPS held, ctrl %08x\n", xdsl_mips_ctrl(x));

	/* image: page zeroed (PHY BSS), LMEM seg, SDRAM seg at link offset */
	memset_io(x->page, 0, XDSL_PAGE_SIZE);
	memcpy_toio(x->lmem, fw->data + lo, ll);
	memcpy_toio(x->page + XDSL_PHY_SDRAM_LINK_OFF, fw->data + so, sl);
	release_firmware(fw);
	/* pSdramReserved marker (AdslCoreSetSdramImageAddr) */
	__raw_writel(0xDEADBEEFu, x->page + XDSL_PAGE_SIZE - 8);
	__raw_writel(0, x->page + XDSL_PAGE_SIZE - 4);
	x->pool_cur = (u32)x->page_pa + XDSL_PAGE_SIZE - 0x20;

	/* interface block: cleared by host, rings filled in by the PHY */
	x->xface = x->lmem + x->chip->xface_off;
	memset_io(x->xface, 0, XDSL_XFACE_SIZE);
	__raw_writel(XDSL_KSEG1(x->page_pa + XDSL_PHY_SDRAM_LINK_OFF), &x->xface->sdram_base);
	x->oem_phy = 0;

	/* DHIF: ack anything pending, enable mailbox interrupt */
	v = dhif_rd(x, DHIF_INTMASK);
	dhif_wr(x, DHIF_INTMASK, v);
	dhif_wr(x, DHIF_INTMASK, dhif_rd(x, DHIF_INTMASK) | DHIF_MSGINT_MASK_BIT);
	wmb();

	ret = xdsl_phy_run(x);				/* PHY runs */
	if (ret) {
		dev_err(x->dev, "cannot release the PHY MIPS (%d)\n", ret);
		x->state = XS_ERROR;
		return ret;
	}
	dev_info(x->dev, "PHY released (lmem %u B, sdram %u B), ctrl=%08x\n", ll, sl, xdsl_mips_ctrl(x));

	/* wait for the PHY to initialise its status ring */
	s = &x->xface->sb_sta;
	t = jiffies + msecs_to_jiffies(XDSL_RING_WAIT_MS);
	while (!__raw_readl(&s->start) || !__raw_readl(&s->stretch_end) || !__raw_readl(&s->end)) {
		if (time_after(jiffies, t)) {
			dev_err(x->dev, "PHY did not set up its rings within %d ms\n",
				XDSL_RING_WAIT_MS);
			x->state = XS_ERROR;
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	dev_info(x->dev, "M3a: PHY rings up: sta %08x..%08x cmd %08x..%08x\n",
		 __raw_readl(&s->start), __raw_readl(&s->end),
		 __raw_readl(&x->xface->sb_cmd.start), __raw_readl(&x->xface->sb_cmd.end));
	x->state = XS_WAIT_HS;
	schedule_work(&x->rx_work);	/* the handshake may already be queued */
	return 0;
}

/* after status 0x116: HwReset +0x424..+0x43c */
static void xdsl_hs_work(struct work_struct *w)
{
	struct bcm63xx_xdsl *x = container_of(w, struct bcm63xx_xdsl, hs_work);
	void __iomem *va;
	u32 pa, cmd[4];
	int ret;

	mutex_lock(&x->lock);
	if (x->state != XS_WAIT_HS)
		goto out;
	ret = xdsl_cmd_simple(x, 0x118, 0xff);		/* SendFilterSNRMarginCmd */
	if (ret)
		goto fail;
	pa = xdsl_pool_alloc(x, sizeof(vant6_afe_info), &va);	/* SendAfeInfo(1) */
	if (!pa) {
		ret = -ENOMEM;
		goto fail;
	}
	memcpy_toio(va, vant6_afe_info, sizeof(vant6_afe_info));
	__raw_writel(x->chip->pmb_mips ? x->chip_id : 0x63268000u | (x->chip_rev & 0xff), va + 4);
	if (x->afe_id)
		__raw_writel(x->afe_id, va + 8);
	cmd[0] = 0x106; cmd[1] = VANT6_AFEINFO_SUBCMD;
	cmd[2] = sizeof(vant6_afe_info); cmd[3] = XDSL_KSEG1(pa);
	ret = xdsl_cmd_write(x, cmd, 4);
	if (ret)
		goto fail;
	x->state = XS_READY;
	dev_info(x->dev, "M3b: SNR-filter + AFE info sent; ready to start\n");
	mutex_unlock(&x->lock);
	return;		/* with autostart, probe triggers start after this work */
fail:
	dev_err(x->dev, "post-handshake commands failed (%d)\n", ret);
	x->state = XS_ERROR;
out:
	mutex_unlock(&x->lock);
}

/* __BcmAdslCoreStart: 0x106/0x19c extra cfg, then 0x103 with param blocks */
static int xdsl_start(struct bcm63xx_xdsl *x)
{
	u32 extra[7] = { 0x106, VANT6_EXTRACFG_SUBCMD, VANT6_EXTRACFG_FLAGS, 0, 0, 0, 0 };
	u8 cp[sizeof(vant6_conn_param)];
	u32 words[48], pa, sz;
	void __iomem *va;
	unsigned int n;
	int ret;

	if (x->state != XS_READY)
		return -EAGAIN;
	ret = xdsl_cmd_write(x, extra, ARRAY_SIZE(extra));
	if (ret)
		return ret;

	sz = 0x1ce + ((phy_feat & XDSL_PHYFEAT_BLK_C) ? 0x1ce : 0) +
	     ((phy_feat & XDSL_PHYFEAT_TAIL) ? 0x1c : 0) + 0x10;
	pa = xdsl_pool_alloc(x, sz, &va);
	if (!pa)
		return -ENOMEM;
	memset_io(va, 0, sz);
	memcpy_toio(va, vant6_g9923, sizeof(vant6_g9923));
	memcpy_toio(va + 0x1ce, vant6_g9925, sizeof(vant6_g9925));
	memcpy_toio(va + 0x39c, vant6_g9932, sizeof(vant6_g9932));

	memcpy(cp, vant6_conn_param, sizeof(cp));
	put_unaligned_be32(XDSL_KSEG1(pa), cp + 0x58);
	put_unaligned_be32(XDSL_KSEG1(pa + 0x1ce), cp + 0x5c);
	put_unaligned_be32(XDSL_KSEG1(pa + 0x39c), cp + 0x60);
	n = xdsl_flatten_start(cp, phy_feat, words);
	ret = xdsl_cmd_write(x, words, n);
	if (ret)
		return ret;
	x->state = XS_STARTED;
	dev_info(x->dev, "M4: START_PHYSICAL_LAYER sent (%u words) — watch for training\n", n);
	return 0;
}

static void xdsl_stop(struct bcm63xx_xdsl *x)
{
	dhif_wr(x, DHIF_INTMASK, dhif_rd(x, DHIF_INTMASK) & ~DHIF_MSGINT_MASK_BIT);
	xdsl_phy_hold(x);				/* hold PHY MIPS */
	cancel_work_sync(&x->rx_work);
	if (x->afe_pwr)
		gpiod_set_value_cansleep(x->afe_pwr, 0);
	x->state = XS_IDLE;
	dev_info(x->dev, "PHY held in reset, AFE power off\n");
}

/* ---- debugfs: stepwise bring-up + inspection ---------------------------- */
static void dump_ring(struct seq_file *m, const char *n, struct xdsl_ring __iomem *r)
{
	seq_printf(m, "%s: start=%08x stretch_end=%08x end=%08x stretch_ptr=%08x read=%08x write=%08x\n",
		   n, __raw_readl(&r->start), __raw_readl(&r->stretch_end), __raw_readl(&r->end),
		   __raw_readl(&r->stretch_ptr), __raw_readl(&r->read_ptr), __raw_readl(&r->write_ptr));
}

static int xdsl_state_show(struct seq_file *m, void *v)
{
	struct bcm63xx_xdsl *x = m->private;

	seq_printf(m, "state: %s\nctrl: %08x  intmask: %08x\nchip_rev: %02x  afe_id: %08x  phy_feat: %08x\n",
		   xs_name[x->state], xdsl_mips_ctrl(x), dhif_rd(x, DHIF_INTMASK),
		   x->chip_rev, x->afe_id, phy_feat);
	seq_printf(m, "page: %pa  pool_cur: %08x  oem_phy: %08x\n", &x->page_pa, x->pool_cur, x->oem_phy);
	seq_printf(m, "irqs %lu  status %lu  cmds %lu  printf %lu  exceptions %lu  resyncs %lu\n",
		   x->n_irq, x->n_status, x->n_cmds, x->n_printf, x->n_exc, x->n_resync);
	seq_printf(m, "training: state %u value %u\n", x->train_state, x->train_val);
	seq_printf(m, "vectoring: VCE %s%pM  ERB frames sent %lu dropped %lu\n",
		   x->vce_valid ? "" : "(unknown) ", x->vce_mac, x->n_erb_frames, x->n_erb_drop);
	if (x->xface) {
		dump_ring(m, "sb_sta", &x->xface->sb_sta);
		dump_ring(m, "sb_cmd", &x->xface->sb_cmd);
		seq_printf(m, "sdram_base: %08x\n", __raw_readl(&x->xface->sdram_base));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(xdsl_state);

static ssize_t xdsl_cmd_store(struct file *f, const char __user *ub, size_t len, loff_t *pos)
{
	struct bcm63xx_xdsl *x = file_inode(f)->i_private;
	char buf[16];
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ub, len))
		return -EFAULT;
	buf[len] = 0;
	strim(buf);

	if (!strcmp(buf, "load")) {
		mutex_lock(&x->lock);
		ret = xdsl_load(x);
		mutex_unlock(&x->lock);
	} else if (!strcmp(buf, "start")) {
		mutex_lock(&x->lock);
		ret = xdsl_start(x);
		mutex_unlock(&x->lock);
	} else if (!strcmp(buf, "stop")) {
		mutex_lock(&x->lock);
		xdsl_stop(x);
		mutex_unlock(&x->lock);
		ret = 0;
	} else if (!strcmp(buf, "poll")) {
		schedule_work(&x->rx_work);	/* in case the IRQ line is wrong */
		ret = 0;
	} else if (!strcmp(buf, "kick")) {
		dhif_wr(x, DHIF_HOST_MSG, DHIF_HOST_MSG_KICK);
		ret = 0;
	} else {
		ret = -EINVAL;
	}
	return ret ? ret : len;
}

static const struct file_operations xdsl_cmd_fops = {
	.owner = THIS_MODULE,
	.write = xdsl_cmd_store,
	.llseek = noop_llseek,
};

/* ---- probe -------------------------------------------------------------- */
static int xdsl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reserved_mem *rmem;
	struct device_node *np;
	struct bcm63xx_xdsl *x;
	void __iomem *chipid;
	int ret;

	x = devm_kzalloc(dev, sizeof(*x), GFP_KERNEL);
	if (!x)
		return -ENOMEM;
	x->dev = dev;
	platform_set_drvdata(pdev, x);
	mutex_init(&x->lock);
	INIT_WORK(&x->rx_work, xdsl_rx_work);
	INIT_WORK(&x->hs_work, xdsl_hs_work);

	x->dhif = devm_platform_ioremap_resource_byname(pdev, "dhif");
	if (IS_ERR(x->dhif))
		return PTR_ERR(x->dhif);
	x->lmem = devm_platform_ioremap_resource_byname(pdev, "lmem");
	if (IS_ERR(x->lmem))
		return PTR_ERR(x->lmem);
	x->chip = of_device_get_match_data(dev);
	if (x->chip->pmb_mips) {
		/* PMB master of bus 1, shared with the bcm-pmb driver (no request) */
		struct resource *r = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pmb");

		if (!r)
			return dev_err_probe(dev, -EINVAL, "no \"pmb\" reg\n");
		x->pmb = devm_ioremap(dev, r->start, resource_size(r));
		if (!x->pmb)
			return -ENOMEM;
	} else {
		x->ctrl = devm_platform_ioremap_resource_byname(pdev, "ctrl");
		if (IS_ERR(x->ctrl))
			return PTR_ERR(x->ctrl);
	}

	/* the PHY's 2 MB SDRAM page: must be 2 MB aligned (the PHY derives its
	 * TLB window from sdram_base & 0x1FE00000) */
	np = of_parse_phandle(dev->of_node, "memory-region", 0);
	rmem = np ? of_reserved_mem_lookup(np) : NULL;
	of_node_put(np);
	if (!rmem || rmem->size < XDSL_PAGE_SIZE || (rmem->base & (XDSL_PAGE_SIZE - 1)))
		return dev_err_probe(dev, -EINVAL, "need a 2MB-aligned 2MB memory-region\n");
	x->page_pa = rmem->base;
	x->page = devm_ioremap(dev, rmem->base, XDSL_PAGE_SIZE);
	if (!x->page)
		return -ENOMEM;

	chipid = devm_ioremap(dev, XDSL_CHIPID_PHYS, 4);
	x->chip_id = chipid ? __raw_readl(chipid) : 0;
	x->chip_rev = x->chip_id & 0xff;

	x->afe_pwr = devm_gpiod_get_optional(dev, "afe-power", GPIOD_OUT_LOW);
	if (IS_ERR(x->afe_pwr))
		return PTR_ERR(x->afe_pwr);
	if (of_property_read_u32(dev->of_node, "brcm,afe-id", &x->afe_id))
		x->afe_id = 0;

	/* a PHY left running by the previous kernel may have a message pending:
	 * mask and ack the mailbox interrupt until a load enables it again */
	dhif_wr(x, DHIF_INTMASK, dhif_rd(x, DHIF_INTMASK) & ~DHIF_MSGINT_MASK_BIT);
	dhif_wr(x, DHIF_INTSTATUS, dhif_rd(x, DHIF_INTSTATUS));

	x->irq = platform_get_irq(pdev, 0);
	if (x->irq < 0)
		return x->irq;
	ret = devm_request_irq(dev, x->irq, xdsl_irq, 0, DRV_NAME, x);
	if (ret)
		return ret;

	x->dbg = debugfs_create_dir(DRV_NAME, NULL);
	debugfs_create_file("state", 0444, x->dbg, x, &xdsl_state_fops);
	debugfs_create_file("cmd", 0200, x->dbg, x, &xdsl_cmd_fops);

	dev_info(dev, "xDSL core: chip %08x, afe %08x, page %pa, PHY MIPS ctrl %08x — %s\n",
		 x->chip_id, x->afe_id, &x->page_pa, xdsl_mips_ctrl(x),
		 autostart ? "autostart" : "idle (echo load > /sys/kernel/debug/" DRV_NAME "/cmd)");

	if (autostart) {
		mutex_lock(&x->lock);
		ret = xdsl_load(x);
		mutex_unlock(&x->lock);
		if (!ret) {
			flush_work(&x->rx_work);
			flush_work(&x->hs_work);
			mutex_lock(&x->lock);
			ret = xdsl_start(x);
			mutex_unlock(&x->lock);
		}
		if (ret)
			dev_warn(dev, "autostart stopped at state %s (%d)\n", xs_name[x->state], ret);
	}
	return 0;
}

static void xdsl_remove(struct platform_device *pdev)
{
	struct bcm63xx_xdsl *x = platform_get_drvdata(pdev);

	debugfs_remove_recursive(x->dbg);
	mutex_lock(&x->lock);
	if (x->state != XS_IDLE)
		xdsl_stop(x);
	mutex_unlock(&x->lock);
	cancel_work_sync(&x->hs_work);
	cancel_work_sync(&x->rx_work);
}

static const struct of_device_id xdsl_of_match[] = {
	{ .compatible = "brcm,bcm63168-xdsl", .data = &xdsl_63268 },
	{ .compatible = "brcm,bcm63268-xdsl", .data = &xdsl_63268 },
	{ .compatible = "brcm,bcm63381-xdsl", .data = &xdsl_63381 },
	{ }
};
MODULE_DEVICE_TABLE(of, xdsl_of_match);

static struct platform_driver xdsl_driver = {
	.probe	= xdsl_probe,
	.remove	= xdsl_remove,
	.driver	= { .name = DRV_NAME, .of_match_table = xdsl_of_match },
};
module_platform_driver(xdsl_driver);

MODULE_DESCRIPTION("Open BCM63168/63268/63381 VDSL2/ADSL core driver (mailbox + SDRAM PHY)");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(XDSL_FW_NAME);
