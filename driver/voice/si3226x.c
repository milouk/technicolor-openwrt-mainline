// SPDX-License-Identifier: GPL-2.0
/*
 * Si3226x (Si32261 Rev C) dual-FXS SLIC driver for the Technicolor
 * TG789vac v2 (VANT-6, BCM63168).
 *
 * This driver replays, register for register, the bring-up the stock
 * Broadcom/Technicolor endpointdd.ko performs on this board.  The order
 * and every address/value were recovered from the stock binary (it has
 * the ProSLIC API compiled in with symbols); the per-function provenance
 * is in docs/README.md#voice-slic-pcm-dahdi section 2 (stock function + offset).  The
 * board data (DC-DC general configuration, patch, presets) come from the
 * same binary via tools/gen_tables.py.  No NDA source is used.
 *
 * Safety rules (hard):
 *  - The chip ID / revision is checked first; anything but a Si3226x
 *    Rev C on both channels holds the SLIC in reset.
 *  - Every RAM word written during patch / general-config / preset load
 *    is read back; a mismatch aborts and holds the SLIC in reset.
 *  - The DC-DC converter (and so VBAT) is never started before the full
 *    general configuration is loaded and verified, and is only started
 *    at all when the module parameter enable_dcdc=1 is given.  The
 *    default (0) stops after general config + first calibration with the
 *    converter still powered down, so the loaded state can be compared
 *    with the stock state through debugfs before VBAT is ever enabled.
 *  - Any error during converter power-up shuts the converter down the
 *    stock way and holds the SLIC in reset.
 */

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "si3226x.h"
#include "si3226x_regs.h"
#include "si3226x_tables.h"

static bool enable_dcdc;
module_param(enable_dcdc, bool, 0444);
MODULE_PARM_DESC(enable_dcdc,
	"Start the DC-DC converter (VBAT) after the general config is verified (default 0 = never)");

static bool verify_ram = true;
module_param(verify_ram, bool, 0444);
MODULE_PARM_DESC(verify_ram,
	"Read back every configuration RAM write and abort on mismatch (default 1)");

/*
 * Country gains applied by stock initSiLabsLines through
 * ProSLIC_AudioGainSetup(): per-country table .data+0xa480, ETSI row.
 * ETSI == country 7 is INFERRED (doc section 4); keep in sync with
 * SI3226X_TBL_PRESET.
 */
#define SI3226X_ETSI_RX_GAIN_DB	(-6)
#define SI3226X_ETSI_TX_GAIN_DB	(-4)

/* Stock ProSLIC error codes, kept for log messages */
#define SI_ERR_SPIFAIL		0x08
#define SI_ERR_DCDC_SETUP	0x0a
#define SI_ERR_DCDC_DOWN	0x0c
#define SI_ERR_CALFAIL		0x10
#define SI_ERR_GAIN_RANGE	0x15

struct si_audio_gain {
	u32 acgain;
	u32 aceq[4];
};

struct si3226x {
	struct spi_device *spi;
	struct device *dev;
	struct gpio_desc *reset;
	struct clk *pclk;		/* PCM PCLK/FSYNC from bcm63268-pcm */
	struct mutex lock;		/* serialises SPI sequences + state */
	struct list_head node;

	bool ready;			/* converter up, lines configured */
	bool failed;
	u8 chip_id[SI3226X_NUM_CHANS];
	u8 ts[SI3226X_NUM_CHANS];	/* PCM timeslot (16-bit slots) */
	u8 lf[SI3226X_NUM_CHANS];
	bool offhook[SI3226X_NUM_CHANS];
	bool ringing[SI3226X_NUM_CHANS];
	struct si_audio_gain ag[2];	/* stock Si3226x_audioGain_Presets */

	si3226x_event_cb cb;
	void *cb_ctx;
	struct delayed_work poll;
	struct dentry *dbg;

	/* DMA-safe single-byte SPI buffers */
	u8 txb ____cacheline_aligned;
	u8 rxb;
};

static LIST_HEAD(si3226x_list);
static DEFINE_MUTEX(si3226x_list_lock);

/* ------------------------------------------------------------------ */
/* table helpers: the generated tables hold big-endian words           */

static u32 tbl_w(const u32 *t, unsigned int off)
{
	return t[off / 4];
}

static u8 tbl_b(const u32 *t, unsigned int off)
{
	return (t[off / 4] >> (8 * (3 - (off & 3)))) & 0xff;
}

static s16 tbl_s16(const u32 *t, unsigned int off)
{
	return (s16)((t[off / 4] >> (16 * (1 - ((off >> 1) & 1)))) & 0xffff);
}

/*
 * General configuration (DC-DC converter BOM), selected at probe from DT
 * "silabs,general-config": 9 = TG789 (VANT-6, default), 4 = TG788 (VANT-Z).
 * One SLIC per system, so a file-scope selection is enough.
 */
static const u32 *si3226x_gc = si3226x_gencfg;
static u32 si3226x_gc_index = SI3226X_GENCFG_INDEX;

#define GC_W(off)	tbl_w(si3226x_gc, off)
#define GC_B(off)	tbl_b(si3226x_gc, off)

/* general-config field offsets (MultiBOM layout, doc section 2.2) */
#define GC_DEVICE_KEY		0x00	/* u8 */
#define GC_BOMOPT		0x04
#define GC_BATTYPE		0x08
#define GC_VBATR_EXPECT		0x10
#define GC_DCDC_OITHRESH_LO	0x48
#define GC_DCDC_SWDRV_POL	0x70
#define GC_AUTOREGISTER		0xb9	/* u8 */
#define GC_ENHANCE		0xbe	/* u8 */
#define GC_ZCAL_EN		0xc4	/* u8 */
#define GC_AC_ADC_GAIN		0xe0

/* ------------------------------------------------------------------ */
/* low level SPI (stock .text+0x3a470 read / 0x3a5f4 write)            */

static u8 si_cid(unsigned int ch)
{
	return ((ch >> 2) & 2) | ((ch >> 4) & 1) | (ch & 4) |
	       ((ch << 4) & 0x10) | ((ch << 2) & 8);
}

static int si_byte(struct si3226x *si, u8 tx, u8 *rx)
{
	struct spi_transfer t = {
		.tx_buf = &si->txb,
		.rx_buf = &si->rxb,
		.len = 1,
	};
	int ret;

	si->txb = tx;
	ret = spi_sync_transfer(si->spi, &t, 1);
	if (ret)
		return ret;
	if (rx)
		*rx = si->rxb;
	return 0;
}

static int si_rreg(struct si3226x *si, unsigned int ch, u8 reg, u8 *val)
{
	int ret;

	ret = si_byte(si, si_cid(ch) | SI_CTRL_READ | SI_CTRL_REG, NULL);
	if (!ret)
		ret = si_byte(si, reg, NULL);
	if (!ret)
		ret = si_byte(si, 0, val);
	if (ret)
		dev_err(si->dev, "SPI read ch%u reg %u failed: %d\n", ch, reg, ret);
	return ret;
}

static int si_wreg(struct si3226x *si, unsigned int ch, u8 reg, u8 val)
{
	int ret;

	ret = si_byte(si, si_cid(ch) | SI_CTRL_REG, NULL);
	if (!ret)
		ret = si_byte(si, reg, NULL);
	if (!ret)
		ret = si_byte(si, val, NULL);
	if (ret)
		dev_err(si->dev, "SPI write ch%u reg %u failed: %d\n", ch, reg, ret);
	return ret;
}

/* stock spins forever on RAMSTAT; we bound it */
static int si_ram_wait(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	u8 st;
	int ret;

	for (i = 0; i < 1000; i++) {
		ret = si_rreg(si, ch, SI_REG_RAMSTAT, &st);
		if (ret)
			return ret;
		if (!(st & 1))
			return 0;
	}
	dev_err(si->dev, "ch%u: RAM access stuck busy\n", ch);
	return -ETIMEDOUT;
}

/* ctrl_3226x_WriteRAMWrapper */
static int si_wram_raw(struct si3226x *si, unsigned int ch, u16 addr, u32 data)
{
	u8 hi = (addr & 0x700) >> 3;
	int ret;

	ret = si_wreg(si, ch, SI_REG_RAM_ADDR_HI, hi);
	ret = ret ?: si_wreg(si, ch, SI_REG_RAM_DATA_B0, (data << 3) & 0xf8);
	ret = ret ?: si_wreg(si, ch, SI_REG_RAM_DATA_B1, (data >> 5) & 0xff);
	ret = ret ?: si_wreg(si, ch, SI_REG_RAM_DATA_B2, (data >> 13) & 0xff);
	ret = ret ?: si_wreg(si, ch, SI_REG_RAM_DATA_B3, (data >> 21) & 0xff);
	ret = ret ?: si_wreg(si, ch, SI_REG_RAM_ADDR_LO, addr & 0xff);
	ret = ret ?: si_ram_wait(si, ch);
	if (!ret && (hi & 0x80))
		ret = si_wreg(si, ch, SI_REG_RAM_ADDR_HI, hi & 0x60);
	return ret;
}

/* ctrl_3226x_ReadRAMWrapper (.text+0x3a770) */
static int si_rram(struct si3226x *si, unsigned int ch, u16 addr, u32 *val)
{
	u8 hi = (addr & 0x700) >> 3;
	u8 b0, b1, b2, b3;
	int ret;

	ret = si_wreg(si, ch, SI_REG_RAM_ADDR_HI, hi);
	ret = ret ?: si_wreg(si, ch, SI_REG_RAM_ADDR_LO, addr & 0xff);
	ret = ret ?: si_ram_wait(si, ch);
	if (!ret && (hi & 0x80))
		ret = si_wreg(si, ch, SI_REG_RAM_ADDR_HI, hi & 0x60);
	ret = ret ?: si_rreg(si, ch, SI_REG_RAM_DATA_B0, &b0);
	ret = ret ?: si_rreg(si, ch, SI_REG_RAM_DATA_B1, &b1);
	ret = ret ?: si_rreg(si, ch, SI_REG_RAM_DATA_B2, &b2);
	ret = ret ?: si_rreg(si, ch, SI_REG_RAM_DATA_B3, &b3);
	if (ret)
		return ret;
	*val = (u32)(b0 >> 3) | ((u32)b1 << 5) | ((u32)b2 << 13) | ((u32)b3 << 21);
	return 0;
}

/* configuration RAM write: read back, abort on mismatch */
static int si_wram(struct si3226x *si, unsigned int ch, u16 addr, u32 data)
{
	u32 rb;
	int ret;

	ret = si_wram_raw(si, ch, addr, data);
	if (ret || !verify_ram)
		return ret;
	ret = si_rram(si, ch, addr, &rb);
	if (ret)
		return ret;
	if ((rb & SI_RAM_MASK) != (data & SI_RAM_MASK)) {
		dev_err(si->dev, "ch%u RAM %u: wrote 0x%08x read 0x%08x -- aborting\n",
			ch, addr, data & SI_RAM_MASK, rb & SI_RAM_MASK);
		return -EIO;
	}
	return 0;
}

/*
 * Stock static setUserMode (.text+0x66164).  In the stock build the
 * "off" request returns immediately (beqz a1 at +0x1c), so once entered
 * user mode is never left; we reproduce that.
 */
static int si_user_mode_on(struct si3226x *si, unsigned int ch)
{
	u8 v;
	int ret;

	ret = si_rreg(si, ch, SI_REG_USERMODE, &v);
	if (ret || (v & 1))
		return ret;
	ret = si_wreg(si, ch, SI_REG_USERMODE, 0x02);
	ret = ret ?: si_wreg(si, ch, SI_REG_USERMODE, 0x08);
	ret = ret ?: si_wreg(si, ch, SI_REG_USERMODE, 0x0e);
	ret = ret ?: si_wreg(si, ch, SI_REG_USERMODE, 0x00);
	return ret;
}

static void si_hold_reset(struct si3226x *si)
{
	gpiod_set_value_cansleep(si->reset, 1);
	si->ready = false;
}

/* ------------------------------------------------------------------ */
/* identification (Si3226x_Init_with_Options, first three loops)       */

static int si_identify(struct si3226x *si)
{
	unsigned int ch;
	u8 a, b, id, enh, part;
	int ret;

	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		/* .text+0x660d0: channel type probe via PCMTXHI */
		ret = si_wreg(si, ch, SI_REG_PCMTXHI, 0x13);
		ret = ret ?: si_rreg(si, ch, SI_REG_PCMTXHI, &a);
		ret = ret ?: si_rreg(si, ch, SI_REG_PCMTXHI, &b);
		if (ret)
			return ret;
		if (b != 0x13) {
			dev_err(si->dev, "ch%u: not a ProSLIC (probe 0x%02x/0x%02x)\n",
				ch, a, b);
			return -ENODEV;
		}
		ret = si_rreg(si, ch, SI_REG_ID, &id);
		ret = ret ?: si_rreg(si, ch, SI_REG_ENHANCE, &enh);
		if (ret)
			return ret;
		/* getChipType(): ((ID & 0x38) >> 3) | ((ENHANCE & 0x80) >> 4) */
		part = ((id & 0x38) >> 3) | ((enh & 0x80) >> 4);
		si->chip_id[ch] = id;
		dev_info(si->dev, "ch%u: ID 0x%02x rev %u part %u\n",
			 ch, id, id & 7, part);
		/* stock requires chipRev == 3 (Rev C) for the patch (err 0x28) */
		if ((id & 7) != 3) {
			dev_err(si->dev, "ch%u: not Rev C -- refusing\n", ch);
			return -ENODEV;
		}
		/* part 0 is the only Si3226x code stock maps to its 3226x path */
		if (part != 0) {
			dev_err(si->dev, "ch%u: unexpected part code %u -- refusing\n",
				ch, part);
			return -ENODEV;
		}
	}

	/* SPI integrity check: PCMRXLO = 0x5a, read back (err 8) */
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_wreg(si, ch, SI_REG_PCMRXLO, 0x5a);
		ret = ret ?: si_rreg(si, ch, SI_REG_PCMRXLO, &a);
		if (ret)
			return ret;
		if (a != 0x5a) {
			dev_err(si->dev, "ch%u: SPI verify failed (0x%02x, err %#x)\n",
				ch, a, SI_ERR_SPIFAIL);
			return -EIO;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* patch (Si3226x_LoadPatch / Si3226x_VerifyPatch)                      */

static int si_load_patch(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	int ret;

	ret = si_user_mode_on(si, ch);
	ret = ret ?: si_wreg(si, ch, SI_REG_JMPEN, 0);
	for (i = 0; !ret && i < 16; i += 2) {
		ret = si_wreg(si, ch, SI_REG_JMP0LO + i, 0);
		ret = ret ?: si_wreg(si, ch, SI_REG_JMP0LO + i + 1, 0);
	}
	for (i = 0; !ret && i < 8; i++)
		ret = si_wram_raw(si, ch, SI_RAM_JMP8 + i, 0);
	ret = ret ?: si_wram_raw(si, ch, SI_RAM_PRAM_ADDR, 0);
	for (i = 0; !ret && i < ARRAY_SIZE(si3226x_patch_data); i++) {
		if (!si3226x_patch_data[i])
			break;
		ret = si_wram_raw(si, ch, SI_RAM_PRAM_DATA,
				  si3226x_patch_data[i] << 9);
	}
	if (ret)
		return ret;
	msleep(1);
	ret = si_wreg(si, ch, SI_REG_RAM_ADDR_HI, 0);
	for (i = 0; !ret && i < 8; i++) {
		u16 e = si3226x_patch_entries[i];

		if (!e)
			continue;
		ret = si_wreg(si, ch, SI_REG_JMP0LO + 2 * i, e & 0xff);
		ret = ret ?: si_wreg(si, ch, SI_REG_JMP0LO + 2 * i + 1, e >> 8);
	}
	for (i = 8; !ret && i < 16; i++) {
		u16 e = si3226x_patch_entries[i];

		if (e)
			ret = si_wram(si, ch, SI_RAM_JMP8 + i - 8, e & 0x1fff);
	}
	ret = ret ?: si_wram(si, ch, SI_RAM_PATCH_ID, SI3226X_PATCH_SERIAL);
	for (i = 0; !ret && i < ARRAY_SIZE(si3226x_patch_psram_addr); i++)
		ret = si_wram(si, ch, si3226x_patch_psram_addr[i],
			      si3226x_patch_psram_data[i]);
	return ret;
}

static int si_verify_patch(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	u32 v;
	u8 lo, hi;
	int ret;

	ret = si_user_mode_on(si, ch);
	ret = ret ?: si_wreg(si, ch, SI_REG_JMPEN, 0);
	ret = ret ?: si_wram_raw(si, ch, SI_RAM_PRAM_ADDR, 0);
	for (i = 0; !ret && i < ARRAY_SIZE(si3226x_patch_data); i++) {
		if (!si3226x_patch_data[i])
			break;
		ret = si_rram(si, ch, SI_RAM_PRAM_DATA, &v);
		if (!ret && (v & SI_RAM_MASK) !=
			    ((si3226x_patch_data[i] << 9) & SI_RAM_MASK)) {
			dev_err(si->dev, "ch%u: patch word %u mismatch (err 0x26)\n",
				ch, i);
			return -EIO;
		}
	}
	ret = ret ?: si_wreg(si, ch, SI_REG_RAM_ADDR_HI, 0);
	for (i = 0; !ret && i < 8; i++) {
		u16 e = si3226x_patch_entries[i];

		if (!e)
			continue;
		ret = si_rreg(si, ch, SI_REG_JMP0LO + 2 * i, &lo);
		ret = ret ?: si_rreg(si, ch, SI_REG_JMP0LO + 2 * i + 1, &hi);
		if (!ret && (lo | (hi << 8)) != e) {
			dev_err(si->dev, "ch%u: patch entry %u mismatch (err 0x27)\n",
				ch, i);
			return -EIO;
		}
	}
	for (i = 8; !ret && i < 16; i++) {
		u16 e = si3226x_patch_entries[i];

		if (!e)
			continue;
		ret = si_rram(si, ch, SI_RAM_JMP8 + i - 8, &v);
		if (!ret && (v & 0x1fff) != e) {
			dev_err(si->dev, "ch%u: patch entry %u mismatch\n", ch, i);
			return -EIO;
		}
	}
	if (ret)
		return ret;
	/* all good: enable the patch (stock: user mode on, JMPEN=1) */
	return si_wreg(si, ch, SI_REG_JMPEN, 1);
}

/* ------------------------------------------------------------------ */
/* general configuration (Si3226x_Init_with_Options .text+0x6a8d0..)   */

static const struct { u16 ram; u8 off; } si_gc_ram_map[] = {
	{ 0x2fc, 0x0c }, { 0x300, 0x10 }, { 0x2ff, 0x14 }, { 0x393, 0x18 },
	{ 0x394, 0x1c }, { 0x397, 0x20 }, { 0x398, 0x24 }, { 0x3ca, 0x38 },
	{ 0x3ec, 0x40 }, { 0x3ed, 0x44 }, { 0x3ee, 0x48 }, { 0x3ef, 0x4c },
	{ 0x604, 0x50 }, { 0x605, 0x54 }, { 0x606, 0x58 }, { 0x609, 0x60 },
	{ 0x60a, 0x64 }, { 0x60b, 0x68 }, { 0x612, 0x74 }, { 0x616, 0x7c },
	{ 0x618, 0x80 }, { 0x631, 0x88 }, { 0x632, 0x8c }, { 0x633, 0x90 },
	{ 0x634, 0x94 }, { 0x635, 0x98 }, { 0x636, 0x9c }, { 0x2f7, 0xb0 },
	{ 0x2f4, 0xb4 }, { 0x3c7, 0xc0 }, { 0x3fa, 0xc8 }, { 0x3f9, 0xcc },
	{ 0x3f5, 0xd0 }, { 0x3f4, 0xd4 }, { 0x3f3, 0xd8 }, { 0x3f2, 0xdc },
};

/* "hardcoded mods to default settings", same block in stock */
static const struct { u16 ram; u32 val; } si_gc_fixed[] = {
	{ 0x215, 0x071eb851 }, { 0x272, 0x0723f235 }, { 0x273, 0x057a9804 },
	{ 0x396, 0x00036000 }, { 0x650, 0x01100000 }, { 0x3cd, 0x00ffffff },
	{ 0x3ce, 0x00a18937 }, { 0x3cf, 0x00e49ba5 }, { 0x204, 0x0010038d },
	{ 0x201, 0x004eddb9 }, { 0x202, 0x000806d6 }, { 0x205, 0x0010059f },
	{ 0x2c4, 0x000f0000 }, { 0x2c5, 0x00106240 },
};

static int si_load_general(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	u32 v;
	u8 r;
	int ret;

	ret = si_user_mode_on(si, ch);
	ret = ret ?: si_wreg(si, ch, SI_REG_ENHANCE, 0);
	ret = ret ?: si_wreg(si, ch, SI_REG_AUTO, 0x2f);
	for (i = 0; !ret && i < ARRAY_SIZE(si_gc_ram_map); i++)
		ret = si_wram(si, ch, si_gc_ram_map[i].ram,
			      GC_W(si_gc_ram_map[i].off));
	/* reg 68: clear bits 1,2, set 5,6 (coarse sensors analog mode) */
	ret = ret ?: si_rreg(si, ch, 0x44, &r);
	ret = ret ?: si_wreg(si, ch, 0x44, (r & 0xf9) | 0x60);
	ret = ret ?: si_wreg(si, ch, SI_REG_PDN, 0x80);
	for (i = 0; !ret && i < ARRAY_SIZE(si_gc_fixed); i++)
		ret = si_wram(si, ch, si_gc_fixed[i].ram, si_gc_fixed[i].val);
	ret = ret ?: si_rram(si, ch, 0x627, &v);
	ret = ret ?: si_wram(si, ch, 0x627, v & 0x0bffffff);
	if (ret)
		return ret;

	/* stock branches on batType/bomOpt; only batType 1, bomOpt != 4 is
	 * valid for this board (MultiBOM[9]: batType 1, bomOpt 5) */
	if (GC_W(GC_BATTYPE) != 1 || GC_W(GC_BOMOPT) == 4) {
		dev_err(si->dev, "general config is not the VANT-6 one\n");
		return -EINVAL;
	}
	ret = si_wram(si, ch, 0x669, 0x00200000);
	ret = ret ?: si_wram(si, ch, 0x66b, 0x00000000);
	ret = ret ?: si_wram(si, ch, 0x61d, 0x00c00000);
	ret = ret ?: si_wram(si, ch, 0x2ee, 0x00206280);
	ret = ret ?: si_wram(si, ch, 0x5f2, 0x00000000);
	ret = ret ?: si_wram(si, ch, 0x3cb, 0x01f00000);
	ret = ret ?: si_wram(si, ch, 0x3cc, 0x0051eb80);
	/* dcdc_polarity_invert is never set by stock (no
	 * ProSLIC_SetDCDCInversionFlag call) -> plain dcdc_swdrv_pol */
	ret = ret ?: si_wram(si, ch, SI_RAM_DCDC_SWDRV_POL,
			     GC_W(GC_DCDC_SWDRV_POL));
	return ret;
}

/* Si3226x_Calibrate: all channels at once, poll CAL3 bit7 every 10 ms */
static int si_calibrate(struct si3226x *si, const u8 cal[4],
			unsigned int max_polls)
{
	unsigned int ch, n;
	u8 v, busy;
	int ret;

	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_wreg(si, ch, SI_REG_CAL0, cal[0]);
		ret = ret ?: si_wreg(si, ch, SI_REG_CAL1, cal[1]);
		ret = ret ?: si_wreg(si, ch, SI_REG_CAL2, cal[2]);
		ret = ret ?: si_wreg(si, ch, SI_REG_CAL3, cal[3]);
		if (ret)
			return ret;
	}
	for (n = 0; n <= max_polls; n++) {
		msleep(10);
		busy = 0;
		for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
			ret = si_rreg(si, ch, SI_REG_CAL3, &v);
			if (ret)
				return ret;
			busy |= v & 0x80;
		}
		if (!busy)
			return 0;
	}
	dev_err(si->dev, "calibration %02x %02x %02x timed out (err %#x)\n",
		cal[0], cal[1], cal[2], SI_ERR_CALFAIL);
	return -ETIMEDOUT;
}

static s32 si_sext29(u32 v)
{
	return (v & 0x10000000) ? (s32)(v | 0xf0000000) : (s32)v;
}

static int si_read_vbat(struct si3226x *si, unsigned int ch, s32 *vbat)
{
	u32 v;
	int ret = si_rram(si, ch, SI_RAM_MADC_VBAT, &v);

	if (!ret)
		*vbat = si_sext29(v);
	return ret;
}

/* Si3226x_PowerDownConverter (stock), used on remove and error paths */
static int si_power_down_converter(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	s32 vbat;
	u32 v;
	int ret;

	ret = si_user_mode_on(si, ch);
	ret = ret ?: si_rram(si, ch, SI_RAM_PD_DCDC, &v);
	if (ret)
		return ret;
	if (v & SI_PD_DCDC_DOWN_BIT)
		return 0;
	ret = si_wreg(si, ch, SI_REG_LINEFEED, SI_LF_FWD_OHT);
	ret = ret ?: si_wreg(si, ch, SI_REG_LINEFEED, SI_LF_OPEN);
	if (ret)
		return ret;
	msleep(50);
	ret = si_wram_raw(si, ch, SI_RAM_PD_DCDC, SI_PD_DCDC_PWRDN);
	if (ret)
		return ret;
	msleep(50);
	for (i = 0; i < 201; i++) {
		ret = si_read_vbat(si, ch, &vbat);
		if (ret)
			return ret;
		msleep(10);
		if (vbat < 0x0051eb83)
			return 0;
	}
	dev_err(si->dev, "ch%u: VBAT did not discharge (err %#x)\n",
		ch, SI_ERR_DCDC_DOWN);
	return -ETIMEDOUT;
}

/* Si3226x_PowerUpConverter, batType == 1 path (stock .text+0x667f8) */
static int si_power_up_converter(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	s32 vbat, vbath, target;
	u32 v;
	u8 enh;
	int ret;

	ret = si_user_mode_on(si, ch);
	ret = ret ?: si_rram(si, ch, SI_RAM_PD_DCDC, &v);
	if (ret)
		return ret;
	if (!(v & SI_PD_DCDC_DOWN_BIT))
		return 0;	/* already running */

	ret = si_wram_raw(si, ch, SI_RAM_DCDC_OITHRESH,
			  GC_W(GC_DCDC_OITHRESH_LO));
	ret = ret ?: si_wreg(si, ch, SI_REG_LINEFEED, SI_LF_OPEN);
	ret = ret ?: si_rreg(si, ch, SI_REG_ENHANCE, &enh);
	ret = ret ?: si_wreg(si, ch, SI_REG_ENHANCE, enh & 7);
	ret = ret ?: si_wram_raw(si, ch, SI_RAM_PD_DCDC, SI_PD_DCDC_RESET);
	/* dcdc_polarity_invert == 0 -> charge pump on */
	ret = ret ?: si_wram_raw(si, ch, SI_RAM_DCDC_CPUMP, 0x00100000);
	if (ret)
		return ret;
	msleep(10);
	ret = si_wram_raw(si, ch, SI_RAM_PD_DCDC, SI_PD_DCDC_START);
	if (ret)
		return ret;
	msleep(50);

	ret = si_rram(si, ch, SI_RAM_VBATH_EXPECT, &v);
	ret = ret ?: si_read_vbat(si, ch, &vbat);
	if (ret)
		goto fail;
	vbath = (s32)v;
	if (vbat < vbath / 2) {
		dev_err(si->dev, "ch%u: VBAT 0x%08x < VBATH_EXPECT/2 after start (err %#x)\n",
			ch, vbat, SI_ERR_DCDC_SETUP);
		ret = -EIO;
		goto fail;
	}

	ret = si_wram_raw(si, ch, SI_RAM_DCDC_STATUS, 0);
	ret = ret ?: si_wram_raw(si, ch, SI_RAM_PD_DCDC, SI_PD_DCDC_RUN);
	ret = ret ?: si_wreg(si, ch, SI_REG_ENHANCE, enh);
	if (ret)
		goto fail;
	msleep(50);
	ret = si_rram(si, ch, SI_RAM_VBATH_EXPECT, &v);
	if (ret)
		goto fail;
	target = (s32)v + (s32)0xffae147e;	/* VBATH_EXPECT - ~5 V */
	for (i = 0; i < 201; i++) {
		ret = si_read_vbat(si, ch, &vbat);
		if (ret)
			goto fail;
		msleep(10);
		if (vbat >= target) {
			dev_info(si->dev, "ch%u: DC-DC up, VBAT 0x%08x\n", ch, vbat);
			return 0;
		}
	}
	dev_err(si->dev, "ch%u: VBAT never reached target 0x%08x (err %#x)\n",
		ch, target, SI_ERR_DCDC_SETUP);
	ret = -ETIMEDOUT;
fail:
	si_wram_raw(si, ch, SI_RAM_PD_DCDC, SI_PD_DCDC_SHUTDOWN);
	return ret;
}

/* ------------------------------------------------------------------ */
/* presets (Si3226x_DCFeedSetupCfg / ZsynthSetup / RingSetup / PCMSetup) */

static const u16 si_dcfeed_ram[24] = {
	0x27a, 0x27b, 0x27c, 0x27e, 0x27f, 0x280, 0x281, 0x282,
	0x283, 0x284, 0x285, 0x355, 0x354, 0x2bd, 0x35a, 0x35b,
	0x2be, 0x356, 0x357, 0x358, 0x359, 0x2ec, 0x2f0, 0x2ef,
};

static int si_dcfeed_setup(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	u8 lf;
	int ret;

	ret = si_rreg(si, ch, SI_REG_LINEFEED, &lf);
	ret = ret ?: si_wreg(si, ch, SI_REG_LINEFEED, SI_LF_OPEN);
	for (i = 0; !ret && i < ARRAY_SIZE(si_dcfeed_ram); i++)
		ret = si_wram(si, ch, si_dcfeed_ram[i], si3226x_dcfeed_preset[i]);
	/* bomOpt == 0 extra write (0x2f0 = 0x624dd2) not taken: bomOpt 5 */
	return ret ?: si_wreg(si, ch, SI_REG_LINEFEED, lf);
}

/* static gain helper .text+0x662dc (ProSLIC dbgSetGain) */
static unsigned int si_gain_index(s32 db, int *err)
{
	unsigned int i = 0;

	while (si3226x_gain_table[i].db < db &&
	       si3226x_gain_table[i + 1].db != 255)
		i++;
	if (si3226x_gain_table[i].db < db) {
		/* ran into the terminator: stock clamps to the last entry */
		*err = SI_ERR_GAIN_RANGE;
	}
	return i;
}

static int si_set_gain(struct si3226x *si, s32 gain, int rx)
{
	const u32 *imp = si3226x_imp_preset;
	struct si_audio_gain *ag = &si->ag[rx ? 1 : 0];
	s32 pga, eq, scale_pga, scale_eq;
	unsigned int i, base;
	int err = 0;

	if (gain >= 10) {
		gain = 9;
		err = 0x16;
	} else if (gain < -30) {
		gain = -30;
		err = 0x16;
	}
	if (gain > 6) {
		pga = rx ? gain - 6 : 6;
		eq = rx ? 6 : gain - 6;
	} else if (gain > 0) {
		pga = rx ? 0 : gain;
		eq = rx ? gain : 0;
	} else {
		pga = rx ? gain : 0;
		eq = rx ? 0 : gain;
	}
	scale_pga = si3226x_gain_table[si_gain_index(pga, &err)].scale;
	scale_eq = si3226x_gain_table[si_gain_index(eq, &err)].scale;

	/* unsigned division of the preset acgain, as stock (divu) */
	ag->acgain = (tbl_w(imp, rx ? 0x6c : 0x68) / 1000) * (u32)scale_pga;
	/* aceq: sign-extended 29-bit coefficients, signed division (div) */
	base = rx ? 0x10 : 0x00;
	for (i = 0; i < 4; i++)
		ag->aceq[i] = (u32)((si_sext29(tbl_w(imp, base + 4 * i)) / 1000) *
				    scale_eq);
	return err;
}

static int si_tx_audio_gain_setup(struct si3226x *si, unsigned int ch)
{
	const struct si_audio_gain *ag = &si->ag[0];
	int ret;

	ret = si_wram(si, ch, 0x220, ag->acgain);
	ret = ret ?: si_wram(si, ch, 0x21c, ag->aceq[0]);
	ret = ret ?: si_wram(si, ch, 0x21d, ag->aceq[1]);
	ret = ret ?: si_wram(si, ch, 0x21e, ag->aceq[2]);
	ret = ret ?: si_wram(si, ch, 0x21f, ag->aceq[3]);
	return ret;
}

static int si_rx_audio_gain_setup(struct si3226x *si, unsigned int ch)
{
	const struct si_audio_gain *ag = &si->ag[1];
	int ret;

	ret = si_wram(si, ch, 0x38a, ag->acgain);
	ret = ret ?: si_wram(si, ch, 0x221, ag->acgain);
	ret = ret ?: si_wram(si, ch, 0x222, ag->aceq[0]);
	ret = ret ?: si_wram(si, ch, 0x223, ag->aceq[1]);
	ret = ret ?: si_wram(si, ch, 0x224, ag->aceq[2]);
	ret = ret ?: si_wram(si, ch, 0x225, ag->aceq[3]);
	return ret;
}

static const struct { u16 ram; u8 off; } si_zsynth_map[] = {
	{ 0x21c, 0x00 }, { 0x21d, 0x04 }, { 0x21e, 0x08 }, { 0x21f, 0x0c },
	{ 0x222, 0x10 }, { 0x223, 0x14 }, { 0x224, 0x18 }, { 0x225, 0x1c },
	{ 0x233, 0x20 }, { 0x234, 0x24 }, { 0x235, 0x28 }, { 0x236, 0x2c },
	{ 0x237, 0x30 }, { 0x238, 0x34 }, { 0x239, 0x38 }, { 0x23a, 0x3c },
	{ 0x23b, 0x40 }, { 0x23c, 0x44 }, { 0x23d, 0x48 }, { 0x23e, 0x4c },
	{ 0x290, 0x5c }, { 0x291, 0x60 }, { 0x28e, 0x54 }, { 0x28d, 0x50 },
	{ 0x28f, 0x58 },
};

static const struct { u16 ram; u8 off; } si_zsynth_map2[] = {
	{ 0x220, 0x68 }, { 0x38a, 0x6c }, { 0x221, 0x6c }, { 0x292, 0x70 },
	{ 0x293, 0x74 }, { 0x294, 0x78 },
};

static int si_zsynth_setup(struct si3226x *si, unsigned int ch)
{
	const u32 *imp = si3226x_imp_preset;
	unsigned int i;
	u8 lf, v;
	int ret;

	ret = si_rreg(si, ch, SI_REG_LINEFEED, &lf);
	ret = ret ?: si_wreg(si, ch, SI_REG_LINEFEED, SI_LF_OPEN);
	for (i = 0; !ret && i < ARRAY_SIZE(si_zsynth_map); i++)
		ret = si_wram(si, ch, si_zsynth_map[i].ram,
			      tbl_w(imp, si_zsynth_map[i].off));
	ret = ret ?: si_wreg(si, ch, SI_REG_RA, tbl_b(imp, 0x64));
	for (i = 0; !ret && i < ARRAY_SIZE(si_zsynth_map2); i++)
		ret = si_wram(si, ch, si_zsynth_map2[i].ram,
			      tbl_w(imp, si_zsynth_map2[i].off));
	if (ret)
		return ret;
	/* stock ignores the gain helper's return value here */
	si_set_gain(si, tbl_s16(imp, 0x7c), 0);
	si_set_gain(si, tbl_s16(imp, 0x7e), 1);
	ret = si_tx_audio_gain_setup(si, ch);
	ret = ret ?: si_rx_audio_gain_setup(si, ch);
	/* impedance calibration */
	ret = ret ?: si_wreg(si, ch, SI_REG_CAL0, 0x00);
	ret = ret ?: si_wreg(si, ch, SI_REG_CAL1, 0x40);
	ret = ret ?: si_wreg(si, ch, SI_REG_CAL2, 0x00);
	ret = ret ?: si_wreg(si, ch, SI_REG_CAL3, 0x80);
	if (ret)
		return ret;
	for (i = 0; i < 500; i++) {
		ret = si_rreg(si, ch, SI_REG_CAL3, &v);
		if (ret)
			return ret;
		msleep(1);
		if (!(v & 0x80))
			break;
	}
	ret = si_wreg(si, ch, SI_REG_LINEFEED, lf);
	if (!ret && i == 500) {
		dev_err(si->dev, "ch%u: zsynth calibration timed out (err %#x)\n",
			ch, SI_ERR_CALFAIL);
		ret = -ETIMEDOUT;
	}
	return ret;
}

/* ProSLIC_AudioGainSetup(chan, rxgain, txgain, preset) */
static int si_audio_gain_setup(struct si3226x *si, unsigned int ch,
			       s32 rxgain, s32 txgain)
{
	int ret;

	if (si_set_gain(si, txgain, 0))
		return 0;	/* stock returns silently on a gain error */
	ret = si_tx_audio_gain_setup(si, ch);
	if (ret)
		return ret;
	if (si_set_gain(si, rxgain, 1))
		return 0;
	return si_rx_audio_gain_setup(si, ch);
}

static const struct { u16 ram; u8 off; } si_ring_map[] = {
	{ 0x2f3, 0x00 }, { 0x34c, 0x04 }, { 0x34d, 0x08 }, { 0x34e, 0x0c },
	{ 0x34b, 0x10 }, { 0x27d, 0x14 }, { 0x35c, 0x18 }, { 0x350, 0x1c },
	{ 0x34f, 0x20 }, { 0x352, 0x24 }, { 0x351, 0x28 }, { 0x2f1, 0x2c },
	{ 0x380, 0x30 },
};

static int si_ring_setup(struct si3226x *si, unsigned int ch)
{
	const u32 *rp = si3226x_ring_preset;
	unsigned int i;
	u32 vbatr;
	int ret = 0;

	for (i = 0; !ret && i < ARRAY_SIZE(si_ring_map); i++)
		ret = si_wram(si, ch, si_ring_map[i].ram,
			      tbl_w(rp, si_ring_map[i].off));
	/* VBATR_EXPECT = min(general vbatr_expect, preset vbatr_expect) */
	vbatr = min(GC_W(GC_VBATR_EXPECT), tbl_w(rp, 0x34));
	ret = ret ?: si_wram(si, ch, SI_RAM_VBATR_EXPECT, vbatr);
	ret = ret ?: si_wreg(si, ch, SI_REG_RINGTALO, tbl_b(rp, 0x38));
	ret = ret ?: si_wreg(si, ch, SI_REG_RINGTAHI, tbl_b(rp, 0x39));
	ret = ret ?: si_wreg(si, ch, SI_REG_RINGTILO, tbl_b(rp, 0x3a));
	ret = ret ?: si_wreg(si, ch, SI_REG_RINGTIHI, tbl_b(rp, 0x3b));
	ret = ret ?: si_wram(si, ch, 0x398, tbl_w(rp, 0x60));
	ret = ret ?: si_wreg(si, ch, SI_REG_RINGCON, tbl_b(rp, 0x64));
	ret = ret ?: si_wreg(si, ch, SI_REG_USERSTAT, tbl_b(rp, 0x65));
	ret = ret ?: si_wram(si, ch, 0x2ed, tbl_w(rp, 0x68));
	ret = ret ?: si_wram(si, ch, 0x1e2, tbl_w(rp, 0x6c));
	ret = ret ?: si_wram(si, ch, 0x1e3, tbl_w(rp, 0x70));
	/* batType 4 extra (0x35c) not taken */
	ret = ret ?: si_user_mode_on(si, ch);
	ret = ret ?: si_wram(si, ch, 0x618, tbl_w(rp, 0x74));
	return ret;
}

/* narrowband filter set written by stock Si3226x_PCMSetup (wb == 0) */
static const struct { u16 ram; u32 val; } si_pcm_nb[] = {
	{ 0x206, 0x03538e80 }, { 0x207, 0x03538e80 }, { 0x208, 0x01aa9100 },
	{ 0x209, 0x0216d100 }, { 0x20a, 0x02505400 }, { 0x20b, 0x0216d100 },
	{ 0x20c, 0x02cb8100 }, { 0x20d, 0x1d7fa500 }, { 0x20e, 0x02cd9b00 },
	{ 0x20f, 0x01276d00 }, { 0x210, 0x02cd9b00 }, { 0x211, 0x02335300 },
	{ 0x212, 0x19d5f700 }, { 0x226, 0x06a71d00 }, { 0x227, 0x06a71d00 },
	{ 0x228, 0x01aa9100 }, { 0x229, 0x0216d100 }, { 0x22a, 0x02505400 },
	{ 0x22b, 0x0216d100 }, { 0x22c, 0x02cb8100 }, { 0x22d, 0x1d7fa500 },
	{ 0x22e, 0x02cd9b00 }, { 0x22f, 0x01276d00 }, { 0x230, 0x02cd9b00 },
	{ 0x231, 0x02335300 }, { 0x232, 0x19d5f700 },
};

static int si_pcm_setup(struct si3226x *si, unsigned int ch)
{
	unsigned int i;
	u16 cnt = 16 * si->ts[ch] + 1;	/* 16*TS+1 PCLK, stock glue */
	u8 v;
	int ret;

	/* ProSLIC_PCMTimeSlotSetup(rx, tx): 12/13 = tx, 14/15 = rx */
	ret = si_wreg(si, ch, SI_REG_PCMTXLO, cnt & 0xff);
	ret = ret ?: si_wreg(si, ch, SI_REG_PCMTXHI, cnt >> 8);
	ret = ret ?: si_wreg(si, ch, SI_REG_PCMRXLO, cnt & 0xff);
	ret = ret ?: si_wreg(si, ch, SI_REG_PCMRXHI, cnt >> 8);
	/* ProSLIC_PCMSetup(2): linear 16, narrowband */
	ret = ret ?: si_rreg(si, ch, SI_REG_DIGCON, &v);
	ret = ret ?: si_wreg(si, ch, SI_REG_DIGCON, v & 0xf3);
	for (i = 0; !ret && i < ARRAY_SIZE(si_pcm_nb); i++)
		ret = si_wram(si, ch, si_pcm_nb[i].ram, si_pcm_nb[i].val);
	ret = ret ?: si_rreg(si, ch, SI_REG_ENHANCE, &v);
	ret = ret ?: si_wreg(si, ch, SI_REG_ENHANCE, v & 0xfe);
	ret = ret ?: si_wreg(si, ch, SI_REG_PCMMODE,
			     (SI3226X_PCM_TRI << 5) | (SI3226X_PCM_ALAWINV << 2) |
			     SI3226X_PCM_FORMAT);
	ret = ret ?: si_rreg(si, ch, SI_REG_PCMTXHI, &v);
	ret = ret ?: si_wreg(si, ch, SI_REG_PCMTXHI,
			     ((v & 3) | (SI3226X_PCM_TXEDGE << 4)) & 0xf3);
	/* ProSLIC_PCMStart */
	ret = ret ?: si_rreg(si, ch, SI_REG_PCMMODE, &v);
	ret = ret ?: si_wreg(si, ch, SI_REG_PCMMODE, v | 0x10);
	return ret;
}

/* Si3226x_SetLinefeedStatus */
static int si_set_linefeed(struct si3226x *si, unsigned int ch, u8 lf)
{
	u8 v;
	int ret;

	ret = si_wreg(si, ch, SI_REG_LINEFEED, lf);
	if (ret)
		return ret;
	si->lf[ch] = lf;
	if ((lf & 0xf) == SI_LF_RINGING) {
		ret = si_rreg(si, ch, SI_REG_IRQEN1, &v);
		ret = ret ?: si_wreg(si, ch, SI_REG_IRQEN1, v & 0x7f);
	} else if (si->chip_id[ch] & 7) {
		ret = si_rreg(si, ch, SI_REG_IRQEN1, &v);
		if (!ret && v)
			ret = si_wreg(si, ch, SI_REG_IRQEN1, (v & 0x7f) | 0x80);
	}
	return ret;
}

/* ------------------------------------------------------------------ */

static int si_reset_sequence(struct si3226x *si)
{
	/* deviceSiLabsReset(): inactive 5 ms, active 250 ms, inactive 250 ms */
	gpiod_set_value_cansleep(si->reset, 0);
	msleep(5);
	gpiod_set_value_cansleep(si->reset, 1);
	msleep(250);
	gpiod_set_value_cansleep(si->reset, 0);
	msleep(250);
	return 0;
}

static int si_init(struct si3226x *si)
{
	static const u8 cal1[4] = { 0x00, 0x00, 0x01, 0x80 };
	static const u8 cal2[4] = { 0x00, 0xc0, 0x18, 0x80 };
	unsigned int ch;
	int ret;

	si_reset_sequence(si);

	ret = si_identify(si);
	if (ret)
		return ret;

	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_load_patch(si, ch);
		if (ret) {
			dev_err(si->dev, "ch%u: patch load failed\n", ch);
			return ret;
		}
	}
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_verify_patch(si, ch);
		if (ret)
			return ret;
	}

	/* device_key range check (stock err 0x1b) */
	if (GC_B(GC_DEVICE_KEY) < 0x64 || GC_B(GC_DEVICE_KEY) > 0x6d) {
		dev_err(si->dev, "general config device_key 0x%02x out of range\n",
			GC_B(GC_DEVICE_KEY));
		return -EINVAL;
	}
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_load_general(si, ch);
		if (ret) {
			dev_err(si->dev, "ch%u: general config load failed\n", ch);
			return ret;
		}
	}

	ret = si_calibrate(si, cal1, 100);
	if (ret)
		return ret;

	dev_info(si->dev, "patch 0x%08x + general config MultiBOM[%u] loaded and verified\n",
		 SI3226X_PATCH_SERIAL, si3226x_gc_index);

	if (!enable_dcdc) {
		dev_warn(si->dev,
			 "DC-DC converter left OFF (enable_dcdc=0): lines unusable, compare debugfs dump with stock first\n");
		return 0;
	}

	/* --- the only place VBAT can come up --- */
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_power_up_converter(si, ch);
		if (ret)
			return ret;
	}

	ret = si_calibrate(si, cal2, 300);
	if (ret)
		return ret;

	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_user_mode_on(si, ch);
		ret = ret ?: si_wreg(si, ch, SI_REG_ENHANCE, GC_B(GC_ENHANCE));
		ret = ret ?: si_wreg(si, ch, SI_REG_AUTO, GC_B(GC_AUTOREGISTER));
		ret = ret ?: si_wreg(si, ch, SI_REG_ZCAL_EN, GC_B(GC_ZCAL_EN));
		ret = ret ?: si_wram(si, ch, SI_RAM_ACTRL_370, GC_W(GC_AC_ADC_GAIN));
		if (ret)
			return ret;
	}

	/* initSiLabsLines, per line */
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		ret = si_dcfeed_setup(si, ch);
		ret = ret ?: si_zsynth_setup(si, ch);
		ret = ret ?: si_audio_gain_setup(si, ch, SI3226X_ETSI_RX_GAIN_DB,
						 SI3226X_ETSI_TX_GAIN_DB);
		ret = ret ?: si_ring_setup(si, ch);
		ret = ret ?: si_pcm_setup(si, ch);
		ret = ret ?: si_set_linefeed(si, ch, SI_LF_OPEN);
		if (ret) {
			dev_err(si->dev, "ch%u: line setup failed\n", ch);
			return ret;
		}
	}
	si->ready = true;
	dev_info(si->dev, "FXS lines ready (preset %d, ts %u/%u)\n",
		 SI3226X_TBL_PRESET, si->ts[0], si->ts[1]);
	return 0;
}

static void si_shutdown_hw(struct si3226x *si)
{
	unsigned int ch;

	mutex_lock(&si->lock);
	if (!si->failed) {
		for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
			si_set_linefeed(si, ch, SI_LF_OPEN);
			si_power_down_converter(si, ch);
		}
	}
	si_hold_reset(si);	/* slicSi32261Shutdown: reset asserted */
	mutex_unlock(&si->lock);
}

/* ------------------------------------------------------------------ */
/* hook polling                                                         */

static void si_poll_work(struct work_struct *w)
{
	struct si3226x *si = container_of(to_delayed_work(w), struct si3226x, poll);
	enum si3226x_event ev[SI3226X_NUM_CHANS] = { SI3226X_EV_ONHOOK };
	bool changed[SI3226X_NUM_CHANS] = { false };
	si3226x_event_cb cb;
	void *ctx;
	unsigned int ch;
	u8 v;

	mutex_lock(&si->lock);
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		bool off;

		if (si_rreg(si, ch, SI_REG_LCRRTP, &v))
			continue;
		/* LCR = loop closure; RTP = ring trip while ringing */
		off = (v & 2) || (si->ringing[ch] && (v & 1));
		if (off != si->offhook[ch]) {
			si->offhook[ch] = off;
			if (off && si->ringing[ch])
				si->ringing[ch] = false; /* AUTO did ring trip */
			changed[ch] = true;
			ev[ch] = off ? SI3226X_EV_OFFHOOK : SI3226X_EV_ONHOOK;
		}
	}
	cb = si->cb;
	ctx = si->cb_ctx;
	mutex_unlock(&si->lock);

	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++)
		if (changed[ch] && cb)
			cb(ctx, ch, ev[ch]);

	schedule_delayed_work(&si->poll, msecs_to_jiffies(10));
}

/* ------------------------------------------------------------------ */
/* exported API                                                         */

struct si3226x *si3226x_get(struct device_node *np)
{
	struct si3226x *si, *found = ERR_PTR(-EPROBE_DEFER);

	mutex_lock(&si3226x_list_lock);
	list_for_each_entry(si, &si3226x_list, node) {
		if (si->dev->of_node == np) {
			found = si->failed ? ERR_PTR(-ENODEV) : si;
			break;
		}
	}
	if (!IS_ERR(found))
		get_device(found->dev);
	mutex_unlock(&si3226x_list_lock);
	return found;
}
EXPORT_SYMBOL_GPL(si3226x_get);

void si3226x_put(struct si3226x *si)
{
	if (!IS_ERR_OR_NULL(si))
		put_device(si->dev);
}
EXPORT_SYMBOL_GPL(si3226x_put);

struct device *si3226x_dev(struct si3226x *si)
{
	return si->dev;
}
EXPORT_SYMBOL_GPL(si3226x_dev);

bool si3226x_lines_ready(struct si3226x *si)
{
	return si->ready;
}
EXPORT_SYMBOL_GPL(si3226x_lines_ready);

int si3226x_set_event_cb(struct si3226x *si, si3226x_event_cb cb, void *ctx)
{
	mutex_lock(&si->lock);
	si->cb = cb;
	si->cb_ctx = ctx;
	mutex_unlock(&si->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(si3226x_set_event_cb);

/*
 * slicSiLabsModeControl: wait (max 10 x 10 ms) for the actual linefeed
 * state to follow the commanded one before changing it again.
 */
static int si_mode(struct si3226x *si, unsigned int ch, u8 lf, bool ring)
{
	unsigned int i;
	u8 v;
	int ret;

	if (ch >= SI3226X_NUM_CHANS)
		return -EINVAL;
	mutex_lock(&si->lock);
	if (!si->ready) {
		ret = -EPERM;
		goto out;
	}
	for (i = 0; i < 10; i++) {
		ret = si_rreg(si, ch, SI_REG_LINEFEED, &v);
		if (ret)
			goto out;
		if (!(((v >> 4) ^ v) & 7))
			break;
		msleep(10);
	}
	ret = si_set_linefeed(si, ch, lf);
	if (!ret)
		si->ringing[ch] = ring;
out:
	mutex_unlock(&si->lock);
	return ret;
}

int si3226x_line_open(struct si3226x *si, unsigned int ch)
{
	return si_mode(si, ch, SI_LF_OPEN, false);
}
EXPORT_SYMBOL_GPL(si3226x_line_open);

int si3226x_line_idle(struct si3226x *si, unsigned int ch)
{
	return si_mode(si, ch, SI_LF_FWD_ACTIVE, false);
}
EXPORT_SYMBOL_GPL(si3226x_line_idle);

int si3226x_line_oht(struct si3226x *si, unsigned int ch)
{
	return si_mode(si, ch, SI_LF_FWD_OHT, false);
}
EXPORT_SYMBOL_GPL(si3226x_line_oht);

int si3226x_line_reverse(struct si3226x *si, unsigned int ch)
{
	return si_mode(si, ch, SI_LF_REV_ACTIVE, false);
}
EXPORT_SYMBOL_GPL(si3226x_line_reverse);

/* Si3226x_RingStart / RingStop */
int si3226x_ring_start(struct si3226x *si, unsigned int ch)
{
	return si_mode(si, ch, SI_LF_RINGING, true);
}
EXPORT_SYMBOL_GPL(si3226x_ring_start);

int si3226x_ring_stop(struct si3226x *si, unsigned int ch)
{
	return si_mode(si, ch, SI_LF_FWD_ACTIVE, false);
}
EXPORT_SYMBOL_GPL(si3226x_ring_stop);

int si3226x_get_hook(struct si3226x *si, unsigned int ch, bool *offhook)
{
	if (ch >= SI3226X_NUM_CHANS)
		return -EINVAL;
	mutex_lock(&si->lock);
	*offhook = si->offhook[ch];
	mutex_unlock(&si->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(si3226x_get_hook);

/* ------------------------------------------------------------------ */
/* debugfs: state dump for comparison against a stock capture           */

static int si_dbg_regs_show(struct seq_file *s, void *unused)
{
	struct si3226x *si = s->private;
	unsigned int ch, r;
	u8 v;

	mutex_lock(&si->lock);
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		seq_printf(s, "ch%u:", ch);
		for (r = 0; r < 128; r++) {
			if (si_rreg(si, ch, r, &v))
				break;
			seq_printf(s, "%s%02x", (r % 16) ? " " : "\n  ", v);
		}
		seq_puts(s, "\n");
	}
	mutex_unlock(&si->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(si_dbg_regs);

static void si_dbg_ram_one(struct seq_file *s, struct si3226x *si, u16 a)
{
	u32 v0 = 0, v1 = 0;

	si_rram(si, 0, a, &v0);
	si_rram(si, 1, a, &v1);
	seq_printf(s, "%4u 0x%03x  %08x %08x\n", a, a, v0, v1);
}

/* every RAM address the init touches, ch0 / ch1 */
static int si_dbg_ram_show(struct seq_file *s, void *unused)
{
	struct si3226x *si = s->private;
	unsigned int i;

	mutex_lock(&si->lock);
	seq_puts(s, "addr  hex    ch0      ch1\n");
	for (i = 0; i < ARRAY_SIZE(si_gc_ram_map); i++)
		si_dbg_ram_one(s, si, si_gc_ram_map[i].ram);
	for (i = 0; i < ARRAY_SIZE(si_gc_fixed); i++)
		si_dbg_ram_one(s, si, si_gc_fixed[i].ram);
	for (i = 0; i < ARRAY_SIZE(si3226x_patch_psram_addr); i++)
		si_dbg_ram_one(s, si, si3226x_patch_psram_addr[i]);
	for (i = 0; i < ARRAY_SIZE(si_dcfeed_ram); i++)
		si_dbg_ram_one(s, si, si_dcfeed_ram[i]);
	for (i = 0; i < ARRAY_SIZE(si_zsynth_map); i++)
		si_dbg_ram_one(s, si, si_zsynth_map[i].ram);
	for (i = 0; i < ARRAY_SIZE(si_ring_map); i++)
		si_dbg_ram_one(s, si, si_ring_map[i].ram);
	si_dbg_ram_one(s, si, SI_RAM_PATCH_ID);
	si_dbg_ram_one(s, si, SI_RAM_PD_DCDC);
	si_dbg_ram_one(s, si, SI_RAM_DCDC_CPUMP);
	si_dbg_ram_one(s, si, SI_RAM_DCDC_SWDRV_POL);
	si_dbg_ram_one(s, si, SI_RAM_MADC_VBAT);
	mutex_unlock(&si->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(si_dbg_ram);

/*
 * Monitor ADC (RAM 1..10), ProSLIC MADC scale: voltages 1000 V / 2^30
 * (931.32 nV) per LSB, currents 1.8 A / 2^30 (1.676 nA) per LSB.
 */
static const struct {
	u16 ram;
	const char *name;
	bool cur;
} si_madc[] = {
	{ SI_RAM_MADC_VBAT, "vbat", false },
	{ SI_RAM_MADC_VTIPC, "vtip", false },
	{ SI_RAM_MADC_VRINGC, "vring", false },
	{ SI_RAM_MADC_VLONG, "vlong", false },
	{ SI_RAM_MADC_VDC, "vdc", false },
	{ SI_RAM_MADC_ILOOP, "iloop", true },
	{ SI_RAM_MADC_ILONG, "ilong", true },
};

static int si_dbg_madc_show(struct seq_file *s, void *unused)
{
	struct si3226x *si = s->private;
	unsigned int ch, i;
	u8 lf, lcr;
	u32 v;

	mutex_lock(&si->lock);
	for (ch = 0; ch < SI3226X_NUM_CHANS; ch++) {
		if (si_rreg(si, ch, SI_REG_LINEFEED, &lf) ||
		    si_rreg(si, ch, SI_REG_LCRRTP, &lcr)) {
			seq_printf(s, "ch%u: read error\n", ch);
			continue;
		}
		seq_printf(s, "ch%u: linefeed 0x%02x lcrrtp 0x%02x", ch, lf, lcr);
		for (i = 0; i < ARRAY_SIZE(si_madc); i++) {
			s32 raw;
			u64 a;
			u32 rem;

			if (si_rram(si, ch, si_madc[i].ram, &v))
				break;
			raw = si_sext29(v);
			a = (u64)(raw < 0 ? -(s64)raw : raw) *
			    (si_madc[i].cur ? 1800000 : 1000000);
			a >>= 30;	/* mV or uA */
			a = div_u64_rem(a, 1000, &rem);
			seq_printf(s, " %s %s%llu.%03u%s", si_madc[i].name,
				   raw < 0 ? "-" : "", a, rem,
				   si_madc[i].cur ? "mA" : "V");
		}
		seq_putc(s, '\n');
	}
	mutex_unlock(&si->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(si_dbg_madc);

/*
 * "<ch> <state>": set a line's LINEFEED for bring-up checks. Only open,
 * forward/reverse active and on-hook transmission are accepted; ringing
 * and tip-open are not reachable from here.
 */
static ssize_t si_dbg_linefeed_write(struct file *f, const char __user *ubuf,
				     size_t len, loff_t *ppos)
{
	struct si3226x *si = f->private_data;
	unsigned int ch, lf;
	char buf[16];
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "%u %u", &ch, &lf) != 2 || ch >= SI3226X_NUM_CHANS)
		return -EINVAL;
	if (lf != SI_LF_OPEN && lf != SI_LF_FWD_ACTIVE && lf != SI_LF_FWD_OHT &&
	    lf != SI_LF_REV_ACTIVE && lf != SI_LF_REV_OHT)
		return -EINVAL;

	mutex_lock(&si->lock);
	ret = si->ready ? si_set_linefeed(si, ch, lf) : -ENODEV;
	mutex_unlock(&si->lock);
	if (!ret)
		dev_info(si->dev, "ch%u: linefeed %u (debugfs)\n", ch, lf);
	return ret ?: len;
}

static const struct file_operations si_dbg_linefeed_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = si_dbg_linefeed_write,
	.llseek = noop_llseek,
};

/*
 * "<ch> <mode>": PCM loopback for bring-up (ProSLIC SetLoopbackMode):
 * 0 off, 1 digital (PCM in -> codec -> PCM out, no line involved),
 * 2 analog.
 */
static ssize_t si_dbg_loopback_write(struct file *f, const char __user *ubuf,
				     size_t len, loff_t *ppos)
{
	struct si3226x *si = f->private_data;
	unsigned int ch, mode;
	char buf[16];
	u8 v;
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "%u %u", &ch, &mode) != 2 || ch >= SI3226X_NUM_CHANS || mode > 2)
		return -EINVAL;

	mutex_lock(&si->lock);
	ret = si->ready ? si_rreg(si, ch, SI_REG_LOOPBACK, &v) : -ENODEV;
	if (!ret) {
		v &= ~0x11;
		v |= mode == 1 ? 0x01 : mode == 2 ? 0x10 : 0;
		ret = si_wreg(si, ch, SI_REG_LOOPBACK, v);
	}
	mutex_unlock(&si->lock);
	if (!ret)
		dev_info(si->dev, "ch%u: loopback %s (debugfs)\n", ch,
			 mode == 1 ? "digital" : mode == 2 ? "analog" : "off");
	return ret ?: len;
}

static const struct file_operations si_dbg_loopback_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = si_dbg_loopback_write,
	.llseek = noop_llseek,
};

/* ------------------------------------------------------------------ */

static int si3226x_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct si3226x *si;
	u32 ts[SI3226X_NUM_CHANS] = { 0, 1 };	/* boardparms rxTS/txTS */
	int ret;

	si = devm_kzalloc(dev, sizeof(*si), GFP_KERNEL);
	if (!si)
		return -ENOMEM;
	si->spi = spi;
	si->dev = dev;
	mutex_init(&si->lock);
	INIT_DELAYED_WORK(&si->poll, si_poll_work);
	spi_set_drvdata(spi, si);

	/* request asserted: SLIC held in reset from the first moment */
	si->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(si->reset))
		return dev_err_probe(dev, PTR_ERR(si->reset), "reset-gpios\n");

	/*
	 * The SLIC runs off PCLK: stock brings the PCM block up
	 * (pcm63268_init) before the SLIC init.  Enabling this clock does
	 * exactly that in bcm63268-pcm and fails if its PLL does not lock.
	 */
	si->pclk = devm_clk_get_optional_enabled(dev, "pclk");
	if (IS_ERR(si->pclk))
		return dev_err_probe(dev, PTR_ERR(si->pclk), "pclk\n");
	if (!si->pclk)
		dev_warn(dev, "no pclk in DT: PCM clock must already be running\n");

	of_property_read_u32_array(dev->of_node, "silabs,pcm-timeslots", ts,
				   SI3226X_NUM_CHANS);

	if (!of_property_read_u32(dev->of_node, "silabs,general-config", &si3226x_gc_index)) {
		if (si3226x_gc_index == 4)
			si3226x_gc = si3226x_gencfg_bom4;
		else if (si3226x_gc_index == SI3226X_GENCFG_INDEX)
			si3226x_gc = si3226x_gencfg;
		else
			return dev_err_probe(dev, -EINVAL, "unsupported general-config %u\n",
					     si3226x_gc_index);
	}
	dev_info(dev, "general config MultiBOM[%u] (bomOpt %u, batType %u)\n",
		 si3226x_gc_index, GC_W(GC_BOMOPT), GC_W(GC_BATTYPE));
	si->ts[0] = ts[0];
	si->ts[1] = ts[1];

	/* stock BcmSpiReserveSlave2(.., 6250000, mode 3, ..) */
	if (!spi->max_speed_hz || spi->max_speed_hz > 6250000)
		spi->max_speed_hz = 6250000;
	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "spi_setup\n");

	mutex_lock(&si->lock);
	ret = si_init(si);
	if (ret) {
		si->failed = true;
		si_hold_reset(si);
		dev_err(dev, "init aborted (%d): SLIC held in reset\n", ret);
	}
	mutex_unlock(&si->lock);

	si->dbg = debugfs_create_dir(dev_name(dev), NULL);
	debugfs_create_file("regs", 0400, si->dbg, si, &si_dbg_regs_fops);
	debugfs_create_file("ram", 0400, si->dbg, si, &si_dbg_ram_fops);
	debugfs_create_file("madc", 0400, si->dbg, si, &si_dbg_madc_fops);
	debugfs_create_file("linefeed", 0200, si->dbg, si, &si_dbg_linefeed_fops);
	debugfs_create_file("loopback", 0200, si->dbg, si, &si_dbg_loopback_fops);

	mutex_lock(&si3226x_list_lock);
	list_add_tail(&si->node, &si3226x_list);
	mutex_unlock(&si3226x_list_lock);

	if (si->ready)
		schedule_delayed_work(&si->poll, msecs_to_jiffies(10));

	/* stay bound even on failure so the reset line stays asserted */
	return 0;
}

static void si3226x_remove(struct spi_device *spi)
{
	struct si3226x *si = spi_get_drvdata(spi);

	mutex_lock(&si3226x_list_lock);
	list_del(&si->node);
	mutex_unlock(&si3226x_list_lock);
	cancel_delayed_work_sync(&si->poll);
	debugfs_remove_recursive(si->dbg);
	si_shutdown_hw(si);
}

static void si3226x_shutdown(struct spi_device *spi)
{
	struct si3226x *si = spi_get_drvdata(spi);

	cancel_delayed_work_sync(&si->poll);
	si_shutdown_hw(si);
}

static const struct of_device_id si3226x_of_match[] = {
	{ .compatible = "silabs,si32260" },	/* TG788vac v3 (ID part 0) */
	{ .compatible = "silabs,si32261" },
	{ }
};
MODULE_DEVICE_TABLE(of, si3226x_of_match);

static const struct spi_device_id si3226x_spi_ids[] = {
	{ "si32260" },
	{ "si32261" },
	{ }
};
MODULE_DEVICE_TABLE(spi, si3226x_spi_ids);

static struct spi_driver si3226x_driver = {
	.driver = {
		.name = "si3226x",
		.of_match_table = si3226x_of_match,
	},
	.probe = si3226x_probe,
	.remove = si3226x_remove,
	.shutdown = si3226x_shutdown,
	.id_table = si3226x_spi_ids,
};
module_spi_driver(si3226x_driver);

MODULE_DESCRIPTION("Si3226x dual FXS SLIC driver (TG789vac v2 stock-equivalent init)");
MODULE_LICENSE("GPL");
