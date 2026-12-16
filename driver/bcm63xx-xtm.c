// SPDX-License-Identifier: GPL-2.0
/*
 * bcm63xx-xtm.c — PTM (VDSL2) data path for the BCM63168/63268 SAR, FAP-less.
 *
 * Exposes the DSL line as an Ethernet netdev ("ptm0"): VLANs, bridging and
 * PPPoE then work with the stock Linux stack. Two pieces:
 *  - SAR/XTM processor (0x10007800..): configured by replaying the register
 *    state READ LIVE from a stock modem in Showtime (, Achilles,
 *    VDSL2 17a PTM) — the stock config driver (bcmxtmcfg) is closed.
 *  - SAR iuDMA (0x1000c000): same engine as OpenWrt's bcm6368-enetsw; the
 *    host-only path mirrors Broadcom's GPL bcmxtmrt "!CONFIG_BCM_FAP" branch:
 *    RX on channel 0 (NAPI), TX on channel 4; TX status carries
 *    SOP|EOP|OWN|FSTAT_CT_PTM|PTM_ENET_FCS|PTM_CRC (the SAR appends Ethernet
 *    FCS + PTM TC-CRC16); RX frames carry a 6-byte trailer (FCS + CRC16).
 *
 * STATUS: builds; NOT yet run on hardware (TG788 mule, bring-up step M5).
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/io.h>
#include <linux/clk.h>
#include <linux/reset.h>
#include <linux/pm_runtime.h>
#include <linux/interrupt.h>
#include <linux/dma-mapping.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/timer.h>
#include <linux/if_vlan.h>
#include <linux/of_net.h>

#ifndef timer_container_of		/* renamed in 6.16 */
#define timer_container_of(var, t, f)	from_timer(var, t, f)
#endif

/* MMIO: Broadcom registers and the PHY's LMEM/SDRAM structures are native
 * big-endian; use the raw accessors like OpenWrt's bmips drivers do
 * (readl/ioread32 may byte-swap depending on SWAP_IO_SPACE). */
#define DRV_NAME		"bcm63xx-xtm"

/* iuDMA (same layout as bcm6368-enetsw) */
#define DMA_CFG_REG		0x00
#define DMA_CFG_EN		BIT(0)
#define DMA_CHAN_WIDTH		0x10
#define DMAC_CHANCFG_REG	0x0
#define DMAC_CHANCFG_EN		BIT(0)
#define DMAC_CHANCFG_PKTHALT	BIT(1)
#define DMAC_IR_REG		0x4
#define DMAC_IRMASK_REG		0x8
#define DMAC_MAXBURST_REG	0xc
#define DMAC_IR_ALL		0x7	/* BUFDONE | PKTDONE | NOTOWNER */
#define DMAS_RSTART_REG		0x0
#define DMAS_SRAM2_REG		0x4
#define DMAS_SRAM3_REG		0x8
#define DMAS_SRAM4_REG		0xc
#define SAR_DMA_MAX_BURST	8

#define RX_CHAN			0	/* SAR_RX_DMA_BASE_CHAN */
#define TX_CHAN			4	/* SAR_TX_DMA_BASE_CHAN */

struct xtm_desc {
	u32 len_stat;
	u32 address;
};
#define DESC_LEN_SHIFT		16
#define DESC_LEN_MASK		(0xfff << DESC_LEN_SHIFT)
#define DESC_OWNER		BIT(15)
#define DESC_EOP		BIT(14)
#define DESC_SOP		BIT(13)
#define DESC_WRAP		BIT(12)
/* XTM frame-status bits in the low 12 bits (bcmxtmrtimpl.h, GPL) */
#define FSTAT_PTM_CRC		0x001
#define FSTAT_PTM_ENET_FCS	0x002
#define FSTAT_CT_PTM		(0xf << 4)
#define FSTAT_MATCH_ID_MASK	0x07f
#define FSTAT_ERROR		0x800
#define PTM_TRAILER_LEN		6	/* Ethernet FCS (4) + PTM TC-CRC16 (2) */
#define PTM_MAX_TX_FRAME_LEN	1980

static bool force_carrier;
module_param(force_carrier, bool, 0644);
MODULE_PARM_DESC(force_carrier, "bring ptm0 carrier up at open (bring-up testing; normally driven by DSL showtime)");

#define RX_RING_SIZE		128
#define TX_RING_SIZE		128
#define RX_BUF_SIZE		(PTM_MAX_TX_FRAME_LEN + PTM_TRAILER_LEN + 64)

/* SAR config replay (offset from 0x10007800, value), live from Achilles. */
struct xtm_reg { u16 off; u32 val; };
static const struct xtm_reg sar_cfg[] = {
	/* TX/RX SAR + scheduler */
	{ 0x060, 0x00003ef1 }, { 0x064, 0x07000781 }, { 0x068, 0x00140000 },
	{ 0x074, 0x00000001 }, { 0x078, 0x00000010 }, { 0x07c, 0x000000b1 },
	{ 0x080, 0x000003f7 }, { 0x084, 0x000003f6 }, { 0x088, 0x000003f6 },
	{ 0x08c, 0x000003f6 }, { 0x090, 0x810000f1 }, { 0x094, 0x00140000 },
	{ 0x09c, 0x00200f00 }, { 0x0a0, 0x00000020 }, { 0x0a4, 0x0000ffff },
	/* SST arbitration / link-state map */
	{ 0x200, 0x000000ff }, { 0x228, 0x000000fa }, { 0x22c, 0x00001f40 },
	{ 0x230, 0x000000ff }, { 0x258, 0x000000e4 },
	/* RX packet buffer (config regs only; Data/Ptr/counters skipped) */
	{ 0x300, 0x28000100 }, { 0x304, 0x007f0009 }, { 0x308, 0x0001ffff },
	{ 0x30c, 0x40000000 }, { 0x31c, 0x00210010 }, { 0x320, 0x00180010 },
	{ 0x324, 0x00080000 }, { 0x328, 0x001f0017 }, { 0x32c, 0x000f0007 },
	{ 0x330, 0xffffffff }, { 0x334, 0xffffffff },
	/* RX mux: VCID -> RX queue */
	{ 0x408, 0x03020100 }, { 0x40c, 0x07060504 }, { 0x410, 0x0b0a0908 },
	{ 0x414, 0x0f0e0d0c }, { 0x418, 0x00000010 },
	/* RX PAF (PTM fragment assembly): config only */
	{ 0x800, 0x000426cf }, { 0x80c, 0xfffffff0 }, { 0x810, 0x0040ffff },
	{ 0x814, 0x00400816 }, { 0x818, 0x0000000f }, { 0x81c, 0x000000ee },
	{ 0x820, 0x00000100 }, { 0x824, 0x00000041 },
	/* RX bonding block (single line) */
	{ 0x900, 0x0001ff40 }, { 0x904, 0x00010000 }, { 0x90c, 0x76543210 },
	{ 0x910, 0x00000444 }, { 0x920, 0x04440000 }, { 0x930, 0x00007fff },
	{ 0x934, 0x05050505 }, { 0x938, 0x05050505 }, { 0x960, 0x04440444 },
	{ 0x968, 0x04440444 },
	/* per-queue shaper entries that stock programs */
	{ 0x1044, 0x00007830 }, { 0x1084, 0x00007830 },
	/* RX CAM entry 0: valid, PTM */
	{ 0x140, 0x10000000 }, { 0x144, 0x0000000f },
	/* TX channels 0..7: PTM, FCS + CRC enable */
	{ 0x000, 3 }, { 0x004, 3 }, { 0x008, 3 }, { 0x00c, 3 },
	{ 0x010, 3 }, { 0x014, 3 }, { 0x018, 3 }, { 0x01c, 3 },
	/* SAR interrupt mask as stock leaves it */
	{ 0x054, 0xffffffff },
};

struct xtm_priv {
	struct net_device	*ndev;
	struct device		*dev;
	void __iomem		*sar, *dma, *dmac, *dmas;
	struct clk		*clk;
	struct reset_control	*rst;
	int			irq;

	struct xtm_desc		*rx_desc;
	dma_addr_t		rx_desc_dma;
	void			*rx_buf[RX_RING_SIZE];
	dma_addr_t		rx_addr[RX_RING_SIZE];
	int			rx_curr, rx_dirty, rx_count;
	unsigned int		rx_frag_size;

	struct xtm_desc		*tx_desc;
	dma_addr_t		tx_desc_dma;
	struct sk_buff		*tx_skb[TX_RING_SIZE];
	int			tx_curr, tx_dirty, tx_free;
	spinlock_t		tx_lock;
	struct timer_list	tx_timer;

	struct napi_struct	napi;
};

static inline void dmac_wr(struct xtm_priv *p, int ch, u32 reg, u32 v)
{ __raw_writel(v, p->dmac + ch * DMA_CHAN_WIDTH + reg); }
static inline u32 dmac_rd(struct xtm_priv *p, int ch, u32 reg)
{ return __raw_readl(p->dmac + ch * DMA_CHAN_WIDTH + reg); }
static inline void dmas_wr(struct xtm_priv *p, int ch, u32 reg, u32 v)
{ __raw_writel(v, p->dmas + ch * DMA_CHAN_WIDTH + reg); }

static void xtm_sar_configure(struct xtm_priv *p)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(sar_cfg); i++)
		__raw_writel(sar_cfg[i].val, p->sar + sar_cfg[i].off);
	wmb();
}

/* ---- RX ---------------------------------------------------------------- */
static int xtm_rx_refill(struct xtm_priv *p, bool napi)
{
	while (p->rx_count < RX_RING_SIZE) {
		int i = p->rx_dirty;
		struct xtm_desc *d = &p->rx_desc[i];
		u32 ls;

		if (!p->rx_buf[i]) {
			void *buf = napi ? napi_alloc_frag(p->rx_frag_size)
					 : netdev_alloc_frag(p->rx_frag_size);
			dma_addr_t a;

			if (!buf)
				break;
			a = dma_map_single(p->dev, buf + NET_SKB_PAD, RX_BUF_SIZE,
					   DMA_FROM_DEVICE);
			if (dma_mapping_error(p->dev, a)) {
				skb_free_frag(buf);
				break;
			}
			p->rx_buf[i] = buf;
			p->rx_addr[i] = a;
			d->address = a;
		}
		ls = (RX_BUF_SIZE << DESC_LEN_SHIFT) | DESC_OWNER;
		if (i == RX_RING_SIZE - 1)
			ls |= DESC_WRAP;
		wmb();
		d->len_stat = ls;
		p->rx_dirty = (i + 1) % RX_RING_SIZE;
		p->rx_count++;
	}
	/* bcmPktDma_XtmFreeRecvBuf_Iudma: re-enable the channel per buffer */
	dmac_wr(p, RX_CHAN, DMAC_CHANCFG_REG, DMAC_CHANCFG_EN);
	return 0;
}

static int xtm_rx(struct xtm_priv *p, int budget)
{
	int done = 0;

	while (done < budget && p->rx_count > 0) {
		struct xtm_desc *d = &p->rx_desc[p->rx_curr];
		u32 ls = d->len_stat;
		int i = p->rx_curr;
		struct sk_buff *skb;
		unsigned int len;
		void *buf;

		if (ls & DESC_OWNER)
			break;
		rmb();
		p->rx_curr = (i + 1) % RX_RING_SIZE;
		p->rx_count--;
		done++;

		len = (ls & DESC_LEN_MASK) >> DESC_LEN_SHIFT;
		if ((ls & (DESC_SOP | DESC_EOP)) != (DESC_SOP | DESC_EOP) ||
		    (ls & FSTAT_ERROR) || len <= PTM_TRAILER_LEN + ETH_HLEN) {
			p->ndev->stats.rx_errors++;
			continue;	/* buffer stays mapped, re-posted by refill */
		}
		/* We strip the 6-byte PTM trailer (4 FCS + 2 CRC) unconditionally.
		 * GPL bcmxtmrt only strips it when !CNI_HW_REMOVE_TRAILER (the SAR
		 * can be configured to drop it in HW). This is correct IFF our
		 * replayed SAR config leaves the trailer in the RX buffer.
		 * VERIFY ON FIRST RX (docs/README.md#dsl-data-path-ip-over-ptm P5): if frames come
		 * up 6 bytes short / FCS-bad, the SAR is already removing it. */
		len -= PTM_TRAILER_LEN;

		buf = p->rx_buf[i];
		dma_unmap_single(p->dev, p->rx_addr[i], RX_BUF_SIZE, DMA_FROM_DEVICE);
		p->rx_buf[i] = NULL;
		skb = napi_build_skb(buf, p->rx_frag_size);
		if (!skb) {
			skb_free_frag(buf);
			p->ndev->stats.rx_dropped++;
			continue;
		}
		skb_reserve(skb, NET_SKB_PAD);
		skb_put(skb, len);
		skb->protocol = eth_type_trans(skb, p->ndev);
		p->ndev->stats.rx_packets++;
		p->ndev->stats.rx_bytes += len;
		napi_gro_receive(&p->napi, skb);
	}
	xtm_rx_refill(p, true);
	return done;
}

/* ---- TX ---------------------------------------------------------------- */
static int xtm_tx_reclaim(struct xtm_priv *p, bool force)
{
	unsigned int bytes = 0;
	int released = 0;

	spin_lock_bh(&p->tx_lock);
	while (p->tx_free < TX_RING_SIZE) {
		struct xtm_desc *d = &p->tx_desc[p->tx_dirty];
		struct sk_buff *skb;

		if (!force && (d->len_stat & DESC_OWNER))
			break;
		rmb();
		skb = p->tx_skb[p->tx_dirty];
		p->tx_skb[p->tx_dirty] = NULL;
		dma_unmap_single(p->dev, d->address, skb->len, DMA_TO_DEVICE);
		p->tx_dirty = (p->tx_dirty + 1) % TX_RING_SIZE;
		p->tx_free++;
		bytes += skb->len;
		dev_consume_skb_any(skb);
		released++;
	}
	spin_unlock_bh(&p->tx_lock);
	if (released) {
		netdev_completed_queue(p->ndev, released, bytes);
		if (netif_queue_stopped(p->ndev))
			netif_wake_queue(p->ndev);
	}
	return released;
}

static void xtm_tx_timer(struct timer_list *t)
{
	struct xtm_priv *p = timer_container_of(p, t, tx_timer);

	xtm_tx_reclaim(p, false);
	if (netif_running(p->ndev))
		mod_timer(&p->tx_timer, jiffies + msecs_to_jiffies(10));
}

static netdev_tx_t xtm_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct xtm_priv *p = netdev_priv(ndev);
	struct xtm_desc *d;
	dma_addr_t a;
	u32 ls;

	if (skb_put_padto(skb, ETH_ZLEN))	/* SAR needs >= 60 B */
		return NETDEV_TX_OK;
	if (skb->len > PTM_MAX_TX_FRAME_LEN) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	spin_lock_bh(&p->tx_lock);
	if (!p->tx_free) {
		netif_stop_queue(ndev);
		spin_unlock_bh(&p->tx_lock);
		return NETDEV_TX_BUSY;
	}
	a = dma_map_single(p->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(p->dev, a)) {
		spin_unlock_bh(&p->tx_lock);
		dev_kfree_skb_any(skb);
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	d = &p->tx_desc[p->tx_curr];
	p->tx_skb[p->tx_curr] = skb;
	d->address = a;
	ls = (skb->len << DESC_LEN_SHIFT) | DESC_SOP | DESC_EOP | DESC_OWNER |
	     FSTAT_CT_PTM | FSTAT_PTM_ENET_FCS | FSTAT_PTM_CRC;	/* VCID 0 */
	if (p->tx_curr == TX_RING_SIZE - 1)
		ls |= DESC_WRAP;
	p->tx_curr = (p->tx_curr + 1) % TX_RING_SIZE;
	p->tx_free--;
	wmb();
	d->len_stat = ls;
	wmb();
	dmac_wr(p, TX_CHAN, DMAC_CHANCFG_REG, DMAC_CHANCFG_EN);
	if (!p->tx_free)
		netif_stop_queue(ndev);
	netdev_sent_queue(ndev, skb->len);
	spin_unlock_bh(&p->tx_lock);

	ndev->stats.tx_packets++;
	ndev->stats.tx_bytes += skb->len;
	return NETDEV_TX_OK;
}

/* ---- IRQ / NAPI -------------------------------------------------------- */
static irqreturn_t xtm_isr(int irq, void *data)
{
	struct xtm_priv *p = data;

	dmac_wr(p, RX_CHAN, DMAC_IRMASK_REG, 0);
	dmac_wr(p, RX_CHAN, DMAC_IR_REG, DMAC_IR_ALL);
	napi_schedule(&p->napi);
	return IRQ_HANDLED;
}

static int xtm_poll(struct napi_struct *napi, int budget)
{
	struct xtm_priv *p = container_of(napi, struct xtm_priv, napi);
	int done;

	xtm_tx_reclaim(p, false);
	done = xtm_rx(p, budget);
	if (done < budget && napi_complete_done(napi, done))
		dmac_wr(p, RX_CHAN, DMAC_IRMASK_REG, DMAC_IR_ALL);
	return done;
}

/* ---- open / stop --------------------------------------------------------- */
static void xtm_dma_chan_setup(struct xtm_priv *p, int ch, dma_addr_t ring, bool irq)
{
	dmac_wr(p, ch, DMAC_CHANCFG_REG, 0);
	dmac_wr(p, ch, DMAC_MAXBURST_REG, SAR_DMA_MAX_BURST);
	dmac_wr(p, ch, DMAC_IRMASK_REG, 0);
	dmac_wr(p, ch, DMAC_IR_REG, DMAC_IR_ALL);
	dmas_wr(p, ch, DMAS_RSTART_REG, ring);
	dmas_wr(p, ch, DMAS_SRAM2_REG, 0);
	dmas_wr(p, ch, DMAS_SRAM3_REG, 0);
	dmas_wr(p, ch, DMAS_SRAM4_REG, 0);
	if (irq)
		dmac_wr(p, ch, DMAC_IRMASK_REG, DMAC_IR_ALL);
}

static int xtm_open(struct net_device *ndev)
{
	struct xtm_priv *p = netdev_priv(ndev);
	int ret;

	p->rx_desc = dma_alloc_coherent(p->dev, RX_RING_SIZE * sizeof(*p->rx_desc),
					&p->rx_desc_dma, GFP_KERNEL);
	p->tx_desc = dma_alloc_coherent(p->dev, TX_RING_SIZE * sizeof(*p->tx_desc),
					&p->tx_desc_dma, GFP_KERNEL);
	if (!p->rx_desc || !p->tx_desc) {
		ret = -ENOMEM;
		goto err_free;
	}
	p->rx_curr = p->rx_dirty = p->rx_count = 0;
	p->tx_curr = p->tx_dirty = 0;
	p->tx_free = TX_RING_SIZE;

	xtm_sar_configure(p);
	__raw_writel(DMA_CFG_EN, p->dma + DMA_CFG_REG);
	xtm_dma_chan_setup(p, RX_CHAN, p->rx_desc_dma, true);
	xtm_dma_chan_setup(p, TX_CHAN, p->tx_desc_dma, false);	/* TX polled */
	xtm_rx_refill(p, false);

	ret = request_irq(p->irq, xtm_isr, 0, ndev->name, p);
	if (ret)
		goto err_free;
	napi_enable(&p->napi);
	netdev_reset_queue(ndev);
	/* carrier follows DSL showtime: bcm63xx-xdsl toggles it on ptm0 */
	if (force_carrier)
		netif_carrier_on(ndev);
	else
		netif_carrier_off(ndev);
	netif_start_queue(ndev);
	mod_timer(&p->tx_timer, jiffies + msecs_to_jiffies(10));
	return 0;

err_free:
	if (p->rx_desc)
		dma_free_coherent(p->dev, RX_RING_SIZE * sizeof(*p->rx_desc),
				  p->rx_desc, p->rx_desc_dma);
	if (p->tx_desc)
		dma_free_coherent(p->dev, TX_RING_SIZE * sizeof(*p->tx_desc),
				  p->tx_desc, p->tx_desc_dma);
	p->rx_desc = NULL;
	p->tx_desc = NULL;
	return ret;
}

static int xtm_stop(struct net_device *ndev)
{
	struct xtm_priv *p = netdev_priv(ndev);
	int i;

	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	timer_delete_sync(&p->tx_timer);
	napi_disable(&p->napi);
	dmac_wr(p, RX_CHAN, DMAC_IRMASK_REG, 0);
	dmac_wr(p, RX_CHAN, DMAC_CHANCFG_REG, DMAC_CHANCFG_PKTHALT);
	dmac_wr(p, TX_CHAN, DMAC_CHANCFG_REG, DMAC_CHANCFG_PKTHALT);
	free_irq(p->irq, p);
	xtm_tx_reclaim(p, true);
	for (i = 0; i < RX_RING_SIZE; i++)
		if (p->rx_buf[i]) {
			dma_unmap_single(p->dev, p->rx_addr[i], RX_BUF_SIZE, DMA_FROM_DEVICE);
			skb_free_frag(p->rx_buf[i]);
			p->rx_buf[i] = NULL;
		}
	dma_free_coherent(p->dev, RX_RING_SIZE * sizeof(*p->rx_desc), p->rx_desc, p->rx_desc_dma);
	dma_free_coherent(p->dev, TX_RING_SIZE * sizeof(*p->tx_desc), p->tx_desc, p->tx_desc_dma);
	p->rx_desc = NULL;
	p->tx_desc = NULL;
	return 0;
}

static const struct net_device_ops xtm_netdev_ops = {
	.ndo_open		= xtm_open,
	.ndo_stop		= xtm_stop,
	.ndo_start_xmit		= xtm_start_xmit,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
};

static int xtm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct net_device *ndev;
	struct xtm_priv *p;
	int ret;

	ndev = devm_alloc_etherdev(dev, sizeof(*p));
	if (!ndev)
		return -ENOMEM;
	SET_NETDEV_DEV(ndev, dev);
	p = netdev_priv(ndev);
	p->ndev = ndev;
	p->dev = dev;
	spin_lock_init(&p->tx_lock);
	timer_setup(&p->tx_timer, xtm_tx_timer, 0);
	p->rx_frag_size = SKB_DATA_ALIGN(NET_SKB_PAD + RX_BUF_SIZE) +
			  SKB_DATA_ALIGN(sizeof(struct skb_shared_info));

	p->sar = devm_platform_ioremap_resource_byname(pdev, "sar");
	if (IS_ERR(p->sar))
		return PTR_ERR(p->sar);
	p->dma = devm_platform_ioremap_resource_byname(pdev, "dma");
	if (IS_ERR(p->dma))
		return PTR_ERR(p->dma);
	p->dmac = devm_platform_ioremap_resource_byname(pdev, "dma-channels");
	if (IS_ERR(p->dmac))
		return PTR_ERR(p->dmac);
	p->dmas = devm_platform_ioremap_resource_byname(pdev, "dma-sram");
	if (IS_ERR(p->dmas))
		return PTR_ERR(p->dmas);
	p->irq = platform_get_irq(pdev, 0);
	if (p->irq < 0)
		return p->irq;

	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	pm_runtime_enable(dev);
	pm_runtime_get_sync(dev);		/* SAR power domain */
	p->clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(p->clk))
		return PTR_ERR(p->clk);
	p->rst = devm_reset_control_get_optional_exclusive(dev, NULL);
	if (IS_ERR(p->rst))
		return PTR_ERR(p->rst);
	reset_control_reset(p->rst);

	ret = of_get_ethdev_address(dev->of_node, ndev);
	if (ret)
		eth_hw_addr_random(ndev);
	strscpy(ndev->name, "ptm%d", sizeof(ndev->name));
	ndev->netdev_ops = &xtm_netdev_ops;
	ndev->min_mtu = ETH_ZLEN - ETH_HLEN;
	ndev->max_mtu = PTM_MAX_TX_FRAME_LEN - ETH_HLEN - VLAN_HLEN;
	netif_napi_add(ndev, &p->napi, xtm_poll);
	platform_set_drvdata(pdev, ndev);

	ret = register_netdev(ndev);
	if (ret) {
		netif_napi_del(&p->napi);
		pm_runtime_put(dev);
		pm_runtime_disable(dev);
		return ret;
	}
	dev_info(dev, "PTM netdev %s (SAR config replay, %zu regs), MAC %pM\n",
		 ndev->name, ARRAY_SIZE(sar_cfg), ndev->dev_addr);
	return 0;
}

static void xtm_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct xtm_priv *p = netdev_priv(ndev);

	unregister_netdev(ndev);
	netif_napi_del(&p->napi);
	pm_runtime_put(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
}

static const struct of_device_id xtm_of_match[] = {
	{ .compatible = "brcm,bcm63268-xtm" },
	/*
	 * BCM63381 (TG788vac v3): same SAR + iuDMA engine, only the bases
	 * differ (SAR 0x10014000, SAR-DMA 0x10017800), and they come from DT
	 * by name, so the driver is base-agnostic. Power-up is via PMB SAR
	 * (1:8) through the node's power-domains. The sar_cfg[] replay below
	 * still holds BCM63268 live values; a 63381 line needs its own replay
	 * captured at showtime, so this binds and sets up DMA but needs DSL.
	 */
	{ .compatible = "brcm,bcm63381-xtm" },
	{ }
};
MODULE_DEVICE_TABLE(of, xtm_of_match);

static struct platform_driver xtm_driver = {
	.probe	= xtm_probe,
	.remove	= xtm_remove,
	.driver	= { .name = DRV_NAME, .of_match_table = xtm_of_match },
};
module_platform_driver(xtm_driver);

MODULE_DESCRIPTION("BCM63168/63268 SAR PTM data path (FAP-less)");
MODULE_LICENSE("GPL");
