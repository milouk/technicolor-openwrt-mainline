// SPDX-License-Identifier: GPL-2.0
/*
 * BCM63268 (BCM63168) and BCM63381 PCM block + PCM IUDMA driver.
 *
 * Structure follows the GPL pgid69/bcm63xx-phone PCM driver (pcm_pcm.c:
 * PLL init, timeslot allocation table, IUDMA descriptor rings), ported to
 * a DT platform driver for mainline 6.x.  The register values are the
 * ones the stock TG789vac v2 firmware programs: stock endpointdd.ko
 * pcm63268_init() with the VANT-6 arguments (mode 0: no MSIF, no DECT,
 * 8 kHz), halPcmEnable() and halPcmIsr(); see docs/README.md#voice-slic-pcm-dahdi
 * section 3 for the per-register provenance.
 *
 * Register layout: GPL Broadcom headers (63268_map_part.h / 63268_common.h
 * PCM_BASE 0x1000b000, PCM_DMA_BASE 0x1000b800; Broadcom DUAL/GPL
 * pcm_regs.h "IMPL2" PcmControlRegisters; pgid69 inc_bcm63xx.h IUDMA).
 *
 * The block also feeds PCLK/FSYNC to the SLIC, so it registers a clock
 * ("pclk", 2.048 MHz) that the SLIC driver enables before it releases the
 * SLIC from reset.  Preparing that clock does the stock PLL + PCM framing
 * bring-up; the DMA rings are only started by bcm63268_pcm_start().
 *
 * BCM63381 ("brcm,bcm63381-pcm", TG788vac v3): PCM at 0x10010c00, IUDMA at
 * 0x10011000, an NCO instead of the PLL, GPIO 70-73 muxed to PCM through
 * the GPIO test-port registers, IUDMA channel reset + global interrupt mask,
 * maxBurst 4, master enable after the channels, BURSTHALT on stop and the
 * RX stream rotated by one word.  All from the stock TG788 endpointdd
 * (pcm63381_init/deinit, halPcmEnable, halPcmProcessIngress/Egress); see
 *
 *
 * DMA buffer layout (both SoCs, stock halPcmProcessIngress/Egress): the
 * PCM block always streams its 8 channel FIFOs, one 32-bit word per channel
 * per two frames; in 16-bit mode a word holds two consecutive samples of
 * its channel, the earlier one in the upper half.  Channel n is word n on
 * TX and word (n + rx_word_rot) & 7 on RX (rot 1 on 63381, 0 on 63268).
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#include "bcm63268-pcm.h"

#ifndef __BIG_ENDIAN
#error "BCM63xx PCM/IUDMA descriptors are big-endian; BMIPS only"
#endif

/* ---- PCM control block (PCM_BASE) ---- */
#define PCM_CTRL		0x00
#define  PCM_ENABLE		BIT(31)
#define PCM_CHAN_CTRL		0x04
#define PCM_INT_PENDING		0x08
#define PCM_INT_MASK		0x0c
#define  PCM_TX_UNDERFLOW	BIT(0)
#define  PCM_RX_OVERFLOW	BIT(1)
#define PCM_PLL_CTRL1		0x10
#define  PCM_PLL_PWRDN		BIT(31)
#define  PCM_PLL_PWRDN_CH1	BIT(30)
#define  PCM_PLL_REFCMP_PWRDN	BIT(29)
#define  PCM_CLK16_RESET	BIT(28)
#define  PCM_PLL_ARESET		BIT(27)
#define  PCM_PLL_DRESET		BIT(26)
#define PCM_PLL_CTRL2		0x14
#define PCM_PLL_CTRL3		0x18
#define PCM_PLL_CTRL4		0x1c
#define PCM_PLL_STAT		0x20
#define  PCM_PLL_LOCK		BIT(0)
#define PCM_SLOT_ALLOC_TBL	0x40	/* 16 words, 8 x 4-bit entries */
#define  PCM_TS_VALID		0x8
#define PCM_PLL_CH2_CTRL	0x80
#define PCM_MSIF_INTF		0x84
#define PCM_REG_SIZE		0x8c

/* BCM63381: the clock comes from an NCO, 0x10-0x24 differ from 63268 */
#define PCM63381_CLK_CNTL0	0x10	/* NCO frequency control word */
#define PCM63381_CLK_CNTL1	0x14
#define PCM63381_CLK_CNTL2	0x18
#define PCM63381_FCW		0xa7c5ac47	/* stock "MISC FCW to PCM NCO" */
#define PCM63381_CLK1_PCM	0x40000000	/* PCM mode (no ISI/ZSI) */
#define PCM63381_CTRL		0x23800101
#define PCM63381_CTRL_MODE0	0x00200000	/* -> 0x23a00101 */

/*
 * Stock pcm63268_init() values, mode 0 (VANT-6: flags 2 -> no MSIF,
 * numDect 0 -> no 16 kHz/DECT PLL set).
 */
#define STOCK_PLL_CTRL1		0x1c311114
#define STOCK_PLL_CTRL2		0x0226e978
#define STOCK_PLL_CTRL3		0x210064c0
#define STOCK_PLL_CTRL4		0x00000015
#define STOCK_PLL_CH2		0x00000028
#define STOCK_MSIF		0x00000000
/* CLOCK_INV | FS_TRIG | DATA_OFF | DATA_16_8 | CLOCK_SEL=2048k | 256 bits */
#define STOCK_PCM_CTRL		0x23a00100
#define STOCK_CHAN_CTRL		0x0000ffff	/* pcm63268_init(.., 0xffff, ..) */
#define PCM_PCLK_HZ		2048000

/* ---- PCM IUDMA (PCM_DMA_BASE) ---- */
#define DMA_CTRL_CFG		0x000
#define  DMA_MASTER_EN		BIT(0)
#define DMA_CHAN_RESET		0x034	/* 63381: |= RX|TX before channel setup */
#define DMA_GBL_INT_MASK	0x044	/* 63381: RX on, TX off */
#define DMA_CHAN(c)		(0x200 + (c) * 0x10)
#define  DMAC_CFG		0x0
#define   DMAC_ENDMA		BIT(0)
#define   DMAC_PKTHALT		BIT(1)
#define   DMAC_BURSTHALT	BIT(2)
#define  DMAC_INT_STAT		0x4
#define  DMAC_INT_MASK		0x8
#define   DMAC_IR_BUFDONE	BIT(0)
#define   DMAC_IR_PKTDONE	BIT(1)
#define   DMAC_IR_NOTVLD	BIT(2)
#define  DMAC_MAXBURST		0xc
#define DMA_SRAM(c)		(0x400 + (c) * 0x10)
#define  DMAS_BASE		0x0
#define  DMAS_STATE		0x4
#define  DMAS_LEN_STATUS	0x8
#define  DMAS_BUF_PTR		0xc
#define DMA_REG_SIZE		0x420

#define PCM_DMA_RX		0	/* stock .data+0x410: rx chan 0 */
#define PCM_DMA_TX		1	/* stock .data+0x424: tx chan 1 */

#define DESC_OWN		0x8000
#define DESC_EOP		0x4000
#define DESC_SOP		0x2000
#define DESC_WRAP		0x1000

#define PCM_MAX_CHANS		8
#define PCM_NDESC		4
#define PCM_BYTES_PER_FRAME	16	/* 8 words x 4 bytes per 2 frames */

/* GPIO test-port pinmux (63381: GPIO_BASE 0x10000180 + 0x3c) */
#define PINMUX_DATA_MSB		0x0
#define PINMUX_DATA_LSB		0x4
#define PINMUX_CMD		0x8
#define  PINMUX_LOAD_MUX_REG	0x21
#define PINMUX_DATA_SHIFT	12
#define PINMUX_PCM		1

static unsigned int frames_per_desc = 40;	/* 5 ms = 640 bytes, as stock */
module_param(frames_per_desc, uint, 0444);
MODULE_PARM_DESC(frames_per_desc, "8 kHz frames per DMA descriptor (multiple of 8, default 40 = 5 ms)");

static bool chan_reset_clear;
module_param(chan_reset_clear, bool, 0444);
MODULE_PARM_DESC(chan_reset_clear,
	"63381: clear the IUDMA channel reset bits after channel setup (stock never does; default 0)");

struct iudma_desc {
	u16 len;
	u16 status;
	u32 addr;
};

struct bcm63268_pcm;

struct pcm_soc_data {
	int (*framing_on)(struct bcm63268_pcm *p);
	void (*framing_off)(struct bcm63268_pcm *p);
	u32 maxburst;
	unsigned int rx_word_rot;
	bool iudma_63381;	/* chan reset, gbl mask, master last, BURSTHALT */
	bool clk_rst;		/* PERF clock gate + soft reset are required */
};

/* debugfs self-test: 1 kHz tone out on one channel, stats per RX word */
struct pcm_test {
	bool on;
	unsigned int ch;
	u64 frames;
	u64 energy[PCM_MAX_CHANS];
	s64 ci[PCM_MAX_CHANS], cq[PCM_MAX_CHANS];
	s16 snap[2 * PCM_MAX_CHANS];	/* first group of the last RX buffer */
};

struct bcm63268_pcm {
	struct device *dev;
	const struct pcm_soc_data *soc;
	void __iomem *base;
	void __iomem *dma;
	void __iomem *pinmux;
	struct clk *clk;
	struct reset_control *rst;
	struct clk_hw pclk;
	int irq_rx, irq_tx;
	unsigned int nchans;
	u32 ts[PCM_MAX_CHANS];

	struct mutex hw_lock;		/* framing / start / stop */
	bool framing;
	bool running;

	spinlock_t lock;		/* IRQ vs start/stop */
	bcm63268_pcm_cb cb;
	void *cb_ctx;

	unsigned int bufsz;		/* bytes per descriptor */
	struct iudma_desc *rx_desc, *tx_desc;
	dma_addr_t rx_desc_dma, tx_desc_dma;
	u8 *rx_buf, *tx_buf;
	dma_addr_t rx_buf_dma, tx_buf_dma;
	unsigned int rx_head, tx_head;

	s16 *txq;			/* software FIFO, callback -> TX descs */
	unsigned int txq_len, txq_rd, txq_wr, txq_cnt;
	s16 chunk_rx[BCM63268_PCM_FRAMES_PER_CB * PCM_MAX_CHANS];
	s16 chunk_tx[BCM63268_PCM_FRAMES_PER_CB * PCM_MAX_CHANS];

	unsigned long stat_rx_notvld, stat_tx_notvld, stat_tx_underrun;
	unsigned long stat_irqs;
	struct pcm_test test;
	struct dentry *dbg;
};

/* s16 index of frame f of the channel FIFO in 32-bit word w (8-word groups) */
static inline unsigned int pcm_s16_idx(unsigned int f, unsigned int w)
{
	return (f >> 1) * 16 + 2 * w + (f & 1);
}

static u32 pcm_rd(struct bcm63268_pcm *p, u32 off)
{
	return __raw_readl(p->base + off);
}

static void pcm_wr(struct bcm63268_pcm *p, u32 off, u32 val)
{
	__raw_writel(val, p->base + off);
}

static u32 dma_rd(struct bcm63268_pcm *p, u32 off)
{
	return __raw_readl(p->dma + off);
}

static void dma_wr(struct bcm63268_pcm *p, u32 off, u32 val)
{
	__raw_writel(val, p->dma + off);
}

static void pcm_set(struct bcm63268_pcm *p, u32 off, u32 bits)
{
	pcm_wr(p, off, pcm_rd(p, off) | bits);
}

static void pcm_clr(struct bcm63268_pcm *p, u32 off, u32 bits)
{
	pcm_wr(p, off, pcm_rd(p, off) & ~bits);
}

/* timeslot ts -> PCM channel i (4-bit entry, ts&7 == 0 at [31:28]) */
static void pcm_slot_table(struct bcm63268_pcm *p)
{
	unsigned int i;

	for (i = 0; i < 16; i++)
		pcm_wr(p, PCM_SLOT_ALLOC_TBL + 4 * i, 0);
	for (i = 0; i < p->nchans; i++) {
		u32 off = PCM_SLOT_ALLOC_TBL + 4 * (p->ts[i] >> 3);
		u32 sh = 28 - 4 * (p->ts[i] & 7);
		u32 v = pcm_rd(p, off);

		v &= ~(0xfu << sh);
		v |= (PCM_TS_VALID | i) << sh;
		pcm_wr(p, off, v);
	}
}

/* stock pcm63381_deinit: BURSTHALT, wait for ENDMA to drop (bounded here) */
static void pcm_dma_halt(struct bcm63268_pcm *p, unsigned int c)
{
	unsigned int i;

	if (!p->soc->iudma_63381) {
		dma_wr(p, DMA_CHAN(c) + DMAC_CFG, DMAC_PKTHALT);
		return;
	}
	for (i = 0; i < 1000; i++) {
		dma_wr(p, DMA_CHAN(c) + DMAC_CFG, DMAC_BURSTHALT);
		if (!(dma_rd(p, DMA_CHAN(c) + DMAC_CFG) & DMAC_ENDMA))
			return;
		udelay(1);
	}
	dev_warn(p->dev, "DMA channel %u did not halt\n", c);
}

/* ------------------------------------------------------------------ */
/* framing bring-up: stock pcm63268_init() up to "Set up PCM registers" */

static int pcm_framing_on_63268(struct bcm63268_pcm *p)
{
	int ret;

	ret = clk_prepare_enable(p->clk);		/* PERF clk bit 11 */
	if (ret)
		return ret;
	/* SOFT_RST_PCM: assert, 50 ms, release */
	reset_control_assert(p->rst);
	msleep(50);
	reset_control_deassert(p->rst);

	/* stock .text+0x3d8e0: put the PLL into reset/power-down, 10 ms */
	pcm_set(p, PCM_PLL_CTRL1, PCM_CLK16_RESET);
	pcm_set(p, PCM_PLL_CTRL1, PCM_PLL_ARESET);
	pcm_set(p, PCM_PLL_CTRL1, PCM_PLL_DRESET);
	pcm_set(p, PCM_PLL_CTRL1, PCM_PLL_PWRDN | PCM_PLL_PWRDN_CH1 |
				  PCM_PLL_REFCMP_PWRDN);
	msleep(10);

	/* power up, program, release analog reset then clk16 reset */
	pcm_wr(p, PCM_PLL_CTRL1, pcm_rd(p, PCM_PLL_CTRL1) & 0x1fffffff);
	pcm_wr(p, PCM_PLL_CTRL1, STOCK_PLL_CTRL1);
	pcm_wr(p, PCM_PLL_CTRL2, STOCK_PLL_CTRL2);
	pcm_wr(p, PCM_PLL_CTRL3, STOCK_PLL_CTRL3);
	pcm_wr(p, PCM_PLL_CTRL4, STOCK_PLL_CTRL4);
	pcm_wr(p, PCM_PLL_CH2_CTRL, STOCK_PLL_CH2);
	pcm_wr(p, PCM_MSIF_INTF, STOCK_MSIF);
	pcm_clr(p, PCM_PLL_CTRL1, PCM_PLL_ARESET);
	pcm_clr(p, PCM_PLL_CTRL1, PCM_CLK16_RESET);
	msleep(10);
	if (!(pcm_rd(p, PCM_PLL_STAT) & PCM_PLL_LOCK)) {
		dev_err(p->dev, "PLL did not lock (stat 0x%08x)\n",
			pcm_rd(p, PCM_PLL_STAT));
		ret = -EIO;
		goto err;
	}

	pcm_wr(p, PCM_CTRL, STOCK_PCM_CTRL);
	pcm_wr(p, PCM_CHAN_CTRL, 0);
	pcm_slot_table(p);
	pcm_set(p, PCM_INT_PENDING, PCM_TX_UNDERFLOW | PCM_RX_OVERFLOW);
	pcm_clr(p, PCM_INT_MASK, PCM_TX_UNDERFLOW | PCM_RX_OVERFLOW);

	/* DMA engine master enable (channels stay idle), then PCM enable */
	dma_wr(p, DMA_CTRL_CFG, DMA_MASTER_EN);
	pcm_set(p, PCM_CTRL, PCM_ENABLE);
	pcm_set(p, PCM_CHAN_CTRL, STOCK_CHAN_CTRL);
	msleep(100);
	dev_info(p->dev, "PLL locked, PCM framing on (ctrl 0x%08x, pclk %u Hz)\n",
		 pcm_rd(p, PCM_CTRL), PCM_PCLK_HZ);
	return 0;
err:
	clk_disable_unprepare(p->clk);
	return ret;
}

/* stock pcm63268_deinit order (subset): PCM off, PLL reset, clock off */
static void pcm_framing_off_63268(struct bcm63268_pcm *p)
{
	pcm_clr(p, PCM_CTRL, PCM_ENABLE);
	pcm_wr(p, PCM_CHAN_CTRL, 0);
	dma_wr(p, DMA_CTRL_CFG, 0);
	pcm_set(p, PCM_PLL_CTRL1, PCM_CLK16_RESET);
	pcm_set(p, PCM_PLL_CTRL1, PCM_PLL_ARESET);
	pcm_set(p, PCM_PLL_CTRL1, PCM_PLL_DRESET);
	pcm_set(p, PCM_PLL_CTRL1, PCM_PLL_PWRDN | PCM_PLL_PWRDN_CH1 |
				  PCM_PLL_REFCMP_PWRDN);
	reset_control_assert(p->rst);
	clk_disable_unprepare(p->clk);
}

/*
 * BCM63381, stock pcm63381_init() clkInit + regInit + PcmTsAllocate +
 * enable.  After a kexec from a fully booted stock kernel the block is
 * already running with stock's DMA rings: stop that first.
 */
static int pcm_framing_on_63381(struct bcm63268_pcm *p)
{
	static const u8 pins[] = { 70, 71, 72, 73 };
	unsigned int i;

	if (dma_rd(p, DMA_CHAN(PCM_DMA_RX) + DMAC_CFG) & DMAC_ENDMA ||
	    dma_rd(p, DMA_CHAN(PCM_DMA_TX) + DMAC_CFG) & DMAC_ENDMA) {
		dev_info(p->dev, "stopping DMA left running by the previous kernel\n");
		pcm_dma_halt(p, PCM_DMA_RX);
		pcm_dma_halt(p, PCM_DMA_TX);
	}
	pcm_wr(p, PCM_CHAN_CTRL, 0);
	pcm_wr(p, PCM_CTRL, 0);
	dma_wr(p, DMA_CTRL_CFG, dma_rd(p, DMA_CTRL_CFG) & ~DMA_MASTER_EN);

	if (p->pinmux) {
		for (i = 0; i < ARRAY_SIZE(pins); i++) {
			__raw_writel(0, p->pinmux + PINMUX_DATA_MSB);
			__raw_writel(pins[i] | (PINMUX_PCM << PINMUX_DATA_SHIFT),
				     p->pinmux + PINMUX_DATA_LSB);
			__raw_writel(PINMUX_LOAD_MUX_REG, p->pinmux + PINMUX_CMD);
		}
	}

	pcm_wr(p, PCM63381_CLK_CNTL0, PCM63381_FCW);
	pcm_wr(p, PCM63381_CLK_CNTL1, PCM63381_CLK1_PCM);
	pcm_wr(p, PCM63381_CLK_CNTL2, 0xb0);
	pcm_wr(p, PCM63381_CLK_CNTL2, 0x30);
	pcm_wr(p, PCM63381_CLK_CNTL2, 0x70);
	pcm_wr(p, PCM63381_CLK_CNTL2, 0x30);

	pcm_wr(p, PCM_CTRL, PCM63381_CTRL);
	pcm_set(p, PCM_CTRL, PCM63381_CTRL_MODE0);
	pcm_wr(p, PCM_CHAN_CTRL, 0);
	pcm_slot_table(p);
	pcm_wr(p, PCM_INT_MASK, 0);
	pcm_set(p, PCM_CTRL, PCM_ENABLE);
	pcm_set(p, PCM_CHAN_CTRL, 0x00ff);
	pcm_set(p, PCM_CHAN_CTRL, 0xff00);
	usleep_range(1000, 2000);	/* stock has none; let the NCO settle */
	dev_info(p->dev, "NCO running, PCM framing on (ctrl 0x%08x, slots 0x%08x, pclk %u Hz)\n",
		 pcm_rd(p, PCM_CTRL), pcm_rd(p, PCM_SLOT_ALLOC_TBL), PCM_PCLK_HZ);
	return 0;
}

/* stock pcm63381_deinit order */
static void pcm_framing_off_63381(struct bcm63268_pcm *p)
{
	pcm_wr(p, PCM_CHAN_CTRL, 0);
	pcm_clr(p, PCM_CTRL, PCM_ENABLE);
	pcm_wr(p, PCM_CTRL, 0);
	pcm_wr(p, PCM_INT_PENDING, pcm_rd(p, PCM_INT_PENDING));
	pcm_dma_halt(p, PCM_DMA_RX);
	dma_wr(p, DMA_CHAN(PCM_DMA_RX) + DMAC_INT_MASK, 0);
	dma_wr(p, DMA_CHAN(PCM_DMA_RX) + DMAC_INT_STAT,
	       dma_rd(p, DMA_CHAN(PCM_DMA_RX) + DMAC_INT_STAT));
	pcm_dma_halt(p, PCM_DMA_TX);
	dma_wr(p, DMA_CHAN(PCM_DMA_TX) + DMAC_INT_MASK, 0);
	dma_wr(p, DMA_CHAN(PCM_DMA_TX) + DMAC_INT_STAT,
	       dma_rd(p, DMA_CHAN(PCM_DMA_TX) + DMAC_INT_STAT));
	dma_wr(p, DMA_CHAN_RESET, dma_rd(p, DMA_CHAN_RESET) | BIT(PCM_DMA_RX) | BIT(PCM_DMA_TX));
	dma_wr(p, DMA_CTRL_CFG, dma_rd(p, DMA_CTRL_CFG) & ~DMA_MASTER_EN);
	for (unsigned int i = 0; i < 16; i++)
		pcm_wr(p, PCM_SLOT_ALLOC_TBL + 4 * i, 0);
}

static int pcm_framing_on(struct bcm63268_pcm *p)
{
	return p->soc->framing_on(p);
}

static void pcm_framing_off(struct bcm63268_pcm *p)
{
	p->soc->framing_off(p);
}

/* ---- PCLK clock provider for the SLIC ---- */

static int pcm_pclk_prepare(struct clk_hw *hw)
{
	struct bcm63268_pcm *p = container_of(hw, struct bcm63268_pcm, pclk);
	int ret = 0;

	mutex_lock(&p->hw_lock);
	if (!p->framing) {
		ret = pcm_framing_on(p);
		p->framing = !ret;
	}
	mutex_unlock(&p->hw_lock);
	return ret;
}

static void pcm_pclk_unprepare(struct clk_hw *hw)
{
	struct bcm63268_pcm *p = container_of(hw, struct bcm63268_pcm, pclk);

	mutex_lock(&p->hw_lock);
	if (p->framing && !p->running) {
		pcm_framing_off(p);
		p->framing = false;
	}
	mutex_unlock(&p->hw_lock);
}

static unsigned long pcm_pclk_recalc(struct clk_hw *hw, unsigned long parent)
{
	return PCM_PCLK_HZ;
}

static const struct clk_ops pcm_pclk_ops = {
	.prepare = pcm_pclk_prepare,
	.unprepare = pcm_pclk_unprepare,
	.recalc_rate = pcm_pclk_recalc,
};

/* ------------------------------------------------------------------ */
/* DMA rings                                                            */

static void pcm_desc_give(struct iudma_desc *d, dma_addr_t buf, u16 len,
			  u16 flags, bool last)
{
	WRITE_ONCE(d->addr, (u32)buf);
	WRITE_ONCE(d->len, len);
	wmb();	/* buffer + len visible before OWN */
	WRITE_ONCE(d->status, DESC_OWN | flags | (last ? DESC_WRAP : 0));
}

static void pcm_chan_setup(struct bcm63268_pcm *p, unsigned int c,
			   dma_addr_t ring)
{
	/* stock: maxBurst 2 (63268) / 4 (63381), state RAM base/zero,
	 * clear + mask BUFDONE|NOTVLD */
	dma_wr(p, DMA_CHAN(c) + DMAC_CFG, 0);
	dma_wr(p, DMA_CHAN(c) + DMAC_MAXBURST, p->soc->maxburst);
	dma_wr(p, DMA_SRAM(c) + DMAS_BASE, (u32)ring);
	dma_wr(p, DMA_SRAM(c) + DMAS_STATE, 0);
	dma_wr(p, DMA_SRAM(c) + DMAS_LEN_STATUS, 0);
	dma_wr(p, DMA_SRAM(c) + DMAS_BUF_PTR, 0);
	dma_wr(p, DMA_CHAN(c) + DMAC_INT_STAT,
	       dma_rd(p, DMA_CHAN(c) + DMAC_INT_STAT));
	dma_wr(p, DMA_CHAN(c) + DMAC_INT_MASK, DMAC_IR_BUFDONE | DMAC_IR_NOTVLD);
}

static void pcm_kick(struct bcm63268_pcm *p)
{
	/* halPcmEnable / halPcmIsr: config |= ENDMA, TX first, then RX */
	dma_wr(p, DMA_CHAN(PCM_DMA_TX) + DMAC_CFG,
	       dma_rd(p, DMA_CHAN(PCM_DMA_TX) + DMAC_CFG) | DMAC_ENDMA);
	dma_wr(p, DMA_CHAN(PCM_DMA_RX) + DMAC_CFG,
	       dma_rd(p, DMA_CHAN(PCM_DMA_RX) + DMAC_CFG) | DMAC_ENDMA);
}

static void pcm_txq_push(struct bcm63268_pcm *p, const s16 *s, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		if (p->txq_cnt == p->txq_len) {	/* overflow: drop oldest */
			p->txq_rd = (p->txq_rd + 1) % p->txq_len;
			p->txq_cnt--;
		}
		p->txq[p->txq_wr] = s[i];
		p->txq_wr = (p->txq_wr + 1) % p->txq_len;
		p->txq_cnt++;
	}
}

/* 1 kHz at 8 kHz, -12 dBFS; cos = sin shifted by 2 samples */
static const s16 pcm_test_sine[8] = { 0, 5793, 8192, 5793, 0, -5793, -8192, -5793 };

static void pcm_test_rx(struct bcm63268_pcm *p, const s16 *b16)
{
	struct pcm_test *t = &p->test;
	unsigned int f, w;

	for (f = 0; f < frames_per_desc; f++) {
		unsigned int ph = (t->frames + f) & 7;

		for (w = 0; w < PCM_MAX_CHANS; w++) {
			s32 v = b16[pcm_s16_idx(f, w)];

			t->energy[w] += (u64)((s64)v * v);
			t->ci[w] += (s64)v * pcm_test_sine[ph];
			t->cq[w] += (s64)v * pcm_test_sine[(ph + 2) & 7];
		}
	}
	t->frames += frames_per_desc;
	memcpy(t->snap, b16, sizeof(t->snap));
}

static void pcm_process_rx(struct bcm63268_pcm *p)
{
	const unsigned int nfr = BCM63268_PCM_FRAMES_PER_CB;
	unsigned int rot = p->soc->rx_word_rot;

	while (!(READ_ONCE(p->rx_desc[p->rx_head].status) & DESC_OWN)) {
		unsigned int idx = p->rx_head;
		const s16 *b16 = (const s16 *)(p->rx_buf + idx * p->bufsz);
		unsigned int f0, fr, n;

		rmb();	/* descriptor status before buffer contents */
		if (p->test.on)
			pcm_test_rx(p, b16);
		for (f0 = 0; f0 + nfr <= frames_per_desc; f0 += nfr) {
			if (!p->cb)
				break;
			for (fr = 0; fr < nfr; fr++)
				for (n = 0; n < p->nchans; n++)
					p->chunk_rx[fr * p->nchans + n] =
						b16[pcm_s16_idx(f0 + fr, (n + rot) & 7)];
			p->cb(p->cb_ctx, p->chunk_rx, p->chunk_tx, nfr);
			pcm_txq_push(p, p->chunk_tx, nfr * p->nchans);
		}
		pcm_desc_give(&p->rx_desc[idx], p->rx_buf_dma + idx * p->bufsz,
			      p->bufsz, 0, idx == PCM_NDESC - 1);
		p->rx_head = (idx + 1) % PCM_NDESC;
	}
}

static void pcm_process_tx(struct bcm63268_pcm *p)
{
	while (!(READ_ONCE(p->tx_desc[p->tx_head].status) & DESC_OWN)) {
		unsigned int idx = p->tx_head;
		s16 *b16 = (s16 *)(p->tx_buf + idx * p->bufsz);
		unsigned int f, n;
		bool under = false;

		/* channel n -> word n; the other words stay at their zero */
		for (f = 0; f < frames_per_desc; f++) {
			for (n = 0; n < p->nchans; n++) {
				s16 v = 0;

				if (p->txq_cnt) {
					v = p->txq[p->txq_rd];
					p->txq_rd = (p->txq_rd + 1) % p->txq_len;
					p->txq_cnt--;
				} else {
					under = true;
				}
				b16[pcm_s16_idx(f, n)] = v;
			}
		}
		if (under)
			p->stat_tx_underrun++;
		pcm_desc_give(&p->tx_desc[idx], p->tx_buf_dma + idx * p->bufsz,
			      p->bufsz, DESC_SOP | DESC_EOP, idx == PCM_NDESC - 1);
		p->tx_head = (idx + 1) % PCM_NDESC;
	}
}

static irqreturn_t pcm_irq(int irq, void *data)
{
	struct bcm63268_pcm *p = data;
	u32 srx, stx;

	spin_lock(&p->lock);
	p->stat_irqs++;
	srx = dma_rd(p, DMA_CHAN(PCM_DMA_RX) + DMAC_INT_STAT);
	stx = dma_rd(p, DMA_CHAN(PCM_DMA_TX) + DMAC_INT_STAT);
	dma_wr(p, DMA_CHAN(PCM_DMA_RX) + DMAC_INT_STAT, srx);
	dma_wr(p, DMA_CHAN(PCM_DMA_TX) + DMAC_INT_STAT, stx);
	if (!p->running) {
		spin_unlock(&p->lock);
		return (srx | stx) ? IRQ_HANDLED : IRQ_NONE;
	}
	if (srx & DMAC_IR_NOTVLD)
		p->stat_rx_notvld++;
	if (stx & DMAC_IR_NOTVLD)
		p->stat_tx_notvld++;
	pcm_process_rx(p);
	pcm_process_tx(p);
	pcm_kick(p);
	spin_unlock(&p->lock);
	return (srx | stx) ? IRQ_HANDLED : IRQ_NONE;
}

/* ------------------------------------------------------------------ */
/* exported API                                                         */

static DEFINE_MUTEX(pcm_list_lock);
static LIST_HEAD(pcm_list);

struct pcm_entry {
	struct list_head node;
	struct bcm63268_pcm *pcm;
};

struct bcm63268_pcm *bcm63268_pcm_get(struct device_node *np)
{
	struct bcm63268_pcm *found = ERR_PTR(-EPROBE_DEFER);
	struct pcm_entry *e;

	mutex_lock(&pcm_list_lock);
	list_for_each_entry(e, &pcm_list, node) {
		if (e->pcm->dev->of_node == np) {
			found = e->pcm;
			get_device(found->dev);
			break;
		}
	}
	mutex_unlock(&pcm_list_lock);
	return found;
}
EXPORT_SYMBOL_GPL(bcm63268_pcm_get);

void bcm63268_pcm_put(struct bcm63268_pcm *pcm)
{
	if (!IS_ERR_OR_NULL(pcm))
		put_device(pcm->dev);
}
EXPORT_SYMBOL_GPL(bcm63268_pcm_put);

struct device *bcm63268_pcm_dev(struct bcm63268_pcm *pcm)
{
	return pcm->dev;
}
EXPORT_SYMBOL_GPL(bcm63268_pcm_dev);

unsigned int bcm63268_pcm_nchans(struct bcm63268_pcm *pcm)
{
	return pcm->nchans;
}
EXPORT_SYMBOL_GPL(bcm63268_pcm_nchans);

int bcm63268_pcm_start(struct bcm63268_pcm *p, bcm63268_pcm_cb cb, void *ctx)
{
	unsigned long flags;
	unsigned int i;
	int ret = 0;

	mutex_lock(&p->hw_lock);
	if (p->running) {
		ret = -EBUSY;
		goto out;
	}
	if (!p->framing) {
		ret = pcm_framing_on(p);
		if (ret)
			goto out;
		p->framing = true;
	}

	spin_lock_irqsave(&p->lock, flags);
	p->cb = cb;
	p->cb_ctx = ctx;
	p->rx_head = p->tx_head = 0;
	p->txq_rd = p->txq_wr = p->txq_cnt = 0;
	memset(p->tx_buf, 0, PCM_NDESC * p->bufsz);
	/* stock: RX descs owned, TX SOP|EOP; we hand all TX descs to DMA
	 * with silence so TX runs from the first frame */
	for (i = 0; i < PCM_NDESC; i++) {
		pcm_desc_give(&p->rx_desc[i], p->rx_buf_dma + i * p->bufsz,
			      p->bufsz, 0, i == PCM_NDESC - 1);
		pcm_desc_give(&p->tx_desc[i], p->tx_buf_dma + i * p->bufsz,
			      p->bufsz, DESC_SOP | DESC_EOP, i == PCM_NDESC - 1);
	}
	if (p->soc->iudma_63381)	/* stock pcm63381_iudmaInit */
		dma_wr(p, DMA_CHAN_RESET, dma_rd(p, DMA_CHAN_RESET) |
		       BIT(PCM_DMA_RX) | BIT(PCM_DMA_TX));
	pcm_chan_setup(p, PCM_DMA_RX, p->rx_desc_dma);
	pcm_chan_setup(p, PCM_DMA_TX, p->tx_desc_dma);
	if (p->soc->iudma_63381) {
		if (chan_reset_clear)
			dma_wr(p, DMA_CHAN_RESET, dma_rd(p, DMA_CHAN_RESET) &
			       ~(BIT(PCM_DMA_RX) | BIT(PCM_DMA_TX)));
		dma_wr(p, DMA_GBL_INT_MASK, (dma_rd(p, DMA_GBL_INT_MASK) |
		       BIT(PCM_DMA_RX)) & ~BIT(PCM_DMA_TX));
		dma_wr(p, DMA_CTRL_CFG, DMA_MASTER_EN);
	}
	p->running = true;
	pcm_kick(p);
	spin_unlock_irqrestore(&p->lock, flags);
out:
	mutex_unlock(&p->hw_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm63268_pcm_start);

void bcm63268_pcm_stop(struct bcm63268_pcm *p)
{
	unsigned long flags;

	mutex_lock(&p->hw_lock);
	spin_lock_irqsave(&p->lock, flags);
	if (p->running) {
		pcm_dma_halt(p, PCM_DMA_RX);
		pcm_dma_halt(p, PCM_DMA_TX);
		dma_wr(p, DMA_CHAN(PCM_DMA_RX) + DMAC_INT_MASK, 0);
		dma_wr(p, DMA_CHAN(PCM_DMA_TX) + DMAC_INT_MASK, 0);
		p->running = false;
		p->cb = NULL;
	}
	spin_unlock_irqrestore(&p->lock, flags);
	mutex_unlock(&p->hw_lock);
	synchronize_irq(p->irq_rx);
	if (p->irq_tx > 0)
		synchronize_irq(p->irq_tx);
}
EXPORT_SYMBOL_GPL(bcm63268_pcm_stop);

/* ------------------------------------------------------------------ */
/* debugfs self-test                                                    */

static void pcm_test_cb(void *ctx, const s16 *rx, s16 *tx, unsigned int nframes)
{
	struct bcm63268_pcm *p = ctx;
	static unsigned int ph;
	unsigned int f, n;

	for (f = 0; f < nframes; f++, ph++)
		for (n = 0; n < p->nchans; n++)
			tx[f * p->nchans + n] = n == p->test.ch ?
				pcm_test_sine[ph & 7] : 0;
}

static int pcm_dbg_selftest_show(struct seq_file *s, void *unused)
{
	struct bcm63268_pcm *p = s->private;
	struct pcm_test t;
	unsigned long flags;
	unsigned int w;
	u64 n;

	spin_lock_irqsave(&p->lock, flags);
	t = p->test;
	spin_unlock_irqrestore(&p->lock, flags);
	seq_printf(s, "running %d test %d tx-channel %u frames %llu irqs %lu rx_notvld %lu tx_notvld %lu tx_underrun %lu\n",
		   p->running, t.on, t.ch, t.frames, p->stat_irqs, p->stat_rx_notvld,
		   p->stat_tx_notvld, p->stat_tx_underrun);
	seq_printf(s, "ctrl 0x%08x chan 0x%08x slots 0x%08x dma cfg 0x%08x rx 0x%08x tx 0x%08x\n",
		   pcm_rd(p, PCM_CTRL), pcm_rd(p, PCM_CHAN_CTRL),
		   pcm_rd(p, PCM_SLOT_ALLOC_TBL), dma_rd(p, DMA_CTRL_CFG),
		   dma_rd(p, DMA_CHAN(PCM_DMA_RX) + DMAC_CFG),
		   dma_rd(p, DMA_CHAN(PCM_DMA_TX) + DMAC_CFG));
	seq_printf(s, "logical channel n is TX word n, RX word (n+%u)&7\n", p->soc->rx_word_rot);
	n = t.frames;
	if (!n)
		return 0;
	for (w = 0; w < PCM_MAX_CHANS; w++) {
		u64 ms = div64_u64(t.energy[w], n);
		s64 ai = div64_s64(2 * t.ci[w], (s64)n * 8192);
		s64 aq = div64_s64(2 * t.cq[w], (s64)n * 8192);
		u64 a2 = (u64)(ai * ai + aq * aq);

		seq_printf(s, "RX word %u: rms %5u  1kHz amplitude %5u  tone share %3llu%%\n",
			   w, int_sqrt64(ms), int_sqrt64(a2),
			   ms ? div64_u64(100 * a2, 2 * ms) : 0);
	}
	seq_puts(s, "first RX group (16 x s16):");
	for (w = 0; w < 2 * PCM_MAX_CHANS; w++)
		seq_printf(s, " %04x", (u16)t.snap[w]);
	seq_putc(s, '\n');
	return 0;
}

static int pcm_dbg_selftest_open(struct inode *inode, struct file *f)
{
	return single_open(f, pcm_dbg_selftest_show, inode->i_private);
}

/* "start <ch>": 1 kHz tone on logical channel ch, stats on every RX word; "stop" */
static ssize_t pcm_dbg_selftest_write(struct file *f, const char __user *ubuf,
				      size_t len, loff_t *ppos)
{
	struct bcm63268_pcm *p = ((struct seq_file *)f->private_data)->private;
	unsigned int ch;
	unsigned long flags;
	char buf[24];
	int ret = 0;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "start %u", &ch) == 1) {
		if (ch >= p->nchans)
			return -EINVAL;
		spin_lock_irqsave(&p->lock, flags);
		memset(&p->test, 0, sizeof(p->test));
		p->test.ch = ch;
		p->test.on = true;
		spin_unlock_irqrestore(&p->lock, flags);
		ret = bcm63268_pcm_start(p, pcm_test_cb, p);
		if (ret)
			p->test.on = false;
	} else if (!strncmp(buf, "stop", 4)) {
		bcm63268_pcm_stop(p);
		p->test.on = false;
	} else {
		return -EINVAL;
	}
	return ret ?: len;
}

static const struct file_operations pcm_dbg_selftest_fops = {
	.owner = THIS_MODULE,
	.open = pcm_dbg_selftest_open,
	.read = seq_read,
	.write = pcm_dbg_selftest_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static const struct pcm_soc_data pcm_63268_data = {
	.framing_on = pcm_framing_on_63268,
	.framing_off = pcm_framing_off_63268,
	.maxburst = 2,
	.rx_word_rot = 0,
	.clk_rst = true,
};

static const struct pcm_soc_data pcm_63381_data = {
	.framing_on = pcm_framing_on_63381,
	.framing_off = pcm_framing_off_63381,
	.maxburst = 4,
	.rx_word_rot = 1,
	.iudma_63381 = true,
};

/* ------------------------------------------------------------------ */

static int bcm63268_pcm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_init_data init = { };
	struct bcm63268_pcm *p;
	struct pcm_entry *e;
	int n, ret;

	if (!frames_per_desc || frames_per_desc % BCM63268_PCM_FRAMES_PER_CB ||
	    frames_per_desc > 160)
		return dev_err_probe(dev, -EINVAL, "bad frames_per_desc\n");

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	e = devm_kzalloc(dev, sizeof(*e), GFP_KERNEL);
	if (!p || !e)
		return -ENOMEM;
	p->dev = dev;
	p->soc = of_device_get_match_data(dev);
	if (!p->soc)
		return -ENODEV;
	mutex_init(&p->hw_lock);
	spin_lock_init(&p->lock);

	p->base = devm_platform_ioremap_resource_byname(pdev, "pcm");
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);
	p->dma = devm_platform_ioremap_resource_byname(pdev, "dma");
	if (IS_ERR(p->dma))
		return PTR_ERR(p->dma);

	if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "pinmux")) {
		p->pinmux = devm_platform_ioremap_resource_byname(pdev, "pinmux");
		if (IS_ERR(p->pinmux))
			return PTR_ERR(p->pinmux);
	}

	/* 63268: PERF clock gate + soft reset; 63381: none (PMB only) */
	p->clk = p->soc->clk_rst ? devm_clk_get(dev, NULL) :
				   devm_clk_get_optional(dev, NULL);
	if (IS_ERR(p->clk))
		return dev_err_probe(dev, PTR_ERR(p->clk), "clock\n");
	p->rst = p->soc->clk_rst ? devm_reset_control_get_exclusive(dev, NULL) :
				   devm_reset_control_get_optional_exclusive(dev, NULL);
	if (IS_ERR(p->rst))
		return dev_err_probe(dev, PTR_ERR(p->rst), "reset\n");

	n = of_property_count_u32_elems(dev->of_node, "brcm,timeslots");
	if (n <= 0 || n > PCM_MAX_CHANS)
		return dev_err_probe(dev, -EINVAL, "brcm,timeslots\n");
	p->nchans = n;
	of_property_read_u32_array(dev->of_node, "brcm,timeslots", p->ts, n);
	for (n = 0; n < p->nchans; n++)
		if (p->ts[n] > 127)
			return dev_err_probe(dev, -EINVAL, "timeslot %u\n", p->ts[n]);

	p->bufsz = frames_per_desc * PCM_BYTES_PER_FRAME;
	p->rx_desc = dmam_alloc_coherent(dev, PCM_NDESC * sizeof(struct iudma_desc),
					 &p->rx_desc_dma, GFP_KERNEL);
	p->tx_desc = dmam_alloc_coherent(dev, PCM_NDESC * sizeof(struct iudma_desc),
					 &p->tx_desc_dma, GFP_KERNEL);
	p->rx_buf = dmam_alloc_coherent(dev, PCM_NDESC * p->bufsz,
					&p->rx_buf_dma, GFP_KERNEL);
	p->tx_buf = dmam_alloc_coherent(dev, PCM_NDESC * p->bufsz,
					&p->tx_buf_dma, GFP_KERNEL);
	p->txq_len = 2 * PCM_NDESC * frames_per_desc * p->nchans;
	p->txq = devm_kcalloc(dev, p->txq_len, sizeof(s16), GFP_KERNEL);
	if (!p->rx_desc || !p->tx_desc || !p->rx_buf || !p->tx_buf || !p->txq)
		return -ENOMEM;

	ret = devm_pm_runtime_enable(dev);	/* power domain (IDDQ) */
	if (ret)
		return ret;
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;

	p->irq_rx = platform_get_irq_byname(pdev, "rx");
	if (p->irq_rx < 0) {
		ret = p->irq_rx;
		goto err_pm;
	}
	p->irq_tx = platform_get_irq_byname_optional(pdev, "tx");
	ret = devm_request_irq(dev, p->irq_rx, pcm_irq, 0, "bcm63268-pcm-rx", p);
	if (!ret && p->irq_tx > 0)
		ret = devm_request_irq(dev, p->irq_tx, pcm_irq, 0,
				       "bcm63268-pcm-tx", p);
	if (ret)
		goto err_pm;

	init.name = devm_kasprintf(dev, GFP_KERNEL, "%s-pclk", dev_name(dev));
	init.ops = &pcm_pclk_ops;
	p->pclk.init = &init;
	ret = devm_clk_hw_register(dev, &p->pclk);
	if (!ret)
		ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get,
						  &p->pclk);
	if (ret)
		goto err_pm;

	platform_set_drvdata(pdev, p);
	e->pcm = p;
	mutex_lock(&pcm_list_lock);
	list_add_tail(&e->node, &pcm_list);
	mutex_unlock(&pcm_list_lock);
	p->dbg = debugfs_create_dir(dev_name(dev), NULL);
	debugfs_create_file("selftest", 0600, p->dbg, p, &pcm_dbg_selftest_fops);
	dev_info(dev, "%u channels, %u frames (%u bytes)/desc x %u descs, RX word rotation %u\n",
		 p->nchans, frames_per_desc, p->bufsz, PCM_NDESC, p->soc->rx_word_rot);
	return 0;

err_pm:
	pm_runtime_put(dev);
	return ret;
}

static void bcm63268_pcm_remove(struct platform_device *pdev)
{
	struct bcm63268_pcm *p = platform_get_drvdata(pdev);
	struct pcm_entry *e, *tmp;

	mutex_lock(&pcm_list_lock);
	list_for_each_entry_safe(e, tmp, &pcm_list, node)
		if (e->pcm == p)
			list_del(&e->node);
	mutex_unlock(&pcm_list_lock);

	debugfs_remove_recursive(p->dbg);
	bcm63268_pcm_stop(p);
	mutex_lock(&p->hw_lock);
	if (p->framing) {
		pcm_framing_off(p);
		p->framing = false;
	}
	mutex_unlock(&p->hw_lock);
	pm_runtime_put(&pdev->dev);
}

static const struct of_device_id bcm63268_pcm_of_match[] = {
	{ .compatible = "brcm,bcm63268-pcm", .data = &pcm_63268_data },
	{ .compatible = "brcm,bcm63381-pcm", .data = &pcm_63381_data },
	{ }
};
MODULE_DEVICE_TABLE(of, bcm63268_pcm_of_match);

static struct platform_driver bcm63268_pcm_driver = {
	.driver = {
		.name = "bcm63268-pcm",
		.of_match_table = bcm63268_pcm_of_match,
	},
	.probe = bcm63268_pcm_probe,
	.remove = bcm63268_pcm_remove,
};
module_platform_driver(bcm63268_pcm_driver);

MODULE_DESCRIPTION("BCM63268/BCM63381 PCM + IUDMA driver (stock TG789vac v2 / TG788vac v3 settings)");
MODULE_LICENSE("GPL");
