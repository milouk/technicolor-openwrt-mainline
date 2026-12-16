// SPDX-License-Identifier: GPL-2.0
/*
 * BCM63381 PMC hwmon: on-die temperature from the PMC's PVT monitor.
 *
 * The 63381 Power Management Controller runs a boot ROM that the
 * bootloader leaves in the "AVS complete" state. It keeps answering
 * host commands on its DQM mailbox: a request token (4 words) written to
 * DQM queue 0, the reply (4 words) read from queue 1 once queue 1's bit in
 * notEmptySts is set. cmdGetPVT (new command numbering, 21) with select 0
 * returns the 10-bit temperature code of the PVT monitor; the PMC owns the
 * monitor (AVS), so this is the only safe way to read it.
 *
 * Temperature = 418 - 0.5556 * code [degC], the Broadcom PVTMON transfer
 * function also used by the Northstar ns-thermal driver. Verified on a
 * TG788vac v3: idle 56.3 degC (code 651), rising to 62.4 degC (code 640)
 * under load on both CPU threads and falling back when idle.
 *
 * Only read-only PMC commands are ever sent (cmdRevision at probe,
 * cmdGetPVT on read). Register layout: Broadcom GPL 63381_map_part.h
 * (struct Pmc), command words: pmc/command.h, protocol: pmc_drv.c
 * SendAndWait().
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>

/* offsets from the start of struct Pmc's ctrl block (PMC_BASE + 0x1000) */
#define PMC_CTRL_HOST_MBOX_IN	0x028	/* bits 26:24: PMC run state */
#define PMC_CTRL_REV_ID		0x0b0
#define PMC_DQM_NOT_EMPTY_STS	0x820	/* struct PmcDQMReg @ +0x800 */
#define PMC_DQM_QDATA(q, w)	(0xc00 + (q) * 0x10 + (w) * 4)

#define PMC_REQ_Q		0	/* pmc_drv.h PMC_DQM_REQ_NUM (non-6838) */
#define PMC_RPL_Q		1
#define PMC_RPL_STS		BIT(PMC_RPL_Q)

/* pmc/command.h, non-6838 numbering (the 63381 PMC ROM answers these) */
#define PMC_CMD_GET_PVT		21
#define PMC_CMD_REVISION	28
#define PMC_PVT_SEL_TEMP	0

/* TCommandWord0 (big-endian bitfields): srcPort|msgID|error|cmdID */
#define W0_CMD(w)		((w) & 0xff)
#define W0_ERR(w)		(((w) >> 8) & 0xff)
#define W0_MSGID(w)		(((w) >> 16) & 0xff)

#define PVT_CODE_MASK		0x3ff

struct bcm63381_pmc {
	struct device *dev;
	void __iomem *base;
	struct mutex lock;	/* one mailbox transaction at a time */
	u8 msgid;
	unsigned long last;	/* jiffies of the cached reading */
	long temp_mc;
};

static u32 pmc_rd(struct bcm63381_pmc *p, u32 off)
{
	return __raw_readl(p->base + off);
}

static void pmc_wr(struct bcm63381_pmc *p, u32 off, u32 val)
{
	__raw_writel(val, p->base + off);
}

/* caller holds p->lock */
static int pmc_cmd(struct bcm63381_pmc *p, u8 cmd, u32 w1, u32 param0,
		   u32 *word2, u32 *word3)
{
	u32 r[4];
	int i, w;

	/* drop a reply nobody collected (bounded) */
	for (i = 0; i < 4 && (pmc_rd(p, PMC_DQM_NOT_EMPTY_STS) & PMC_RPL_STS); i++)
		for (w = 0; w < 4; w++)
			pmc_rd(p, PMC_DQM_QDATA(PMC_RPL_Q, w));

	p->msgid = p->msgid == 0xff ? 1 : p->msgid + 1;
	pmc_wr(p, PMC_DQM_QDATA(PMC_REQ_Q, 0), (p->msgid << 16) | cmd);
	pmc_wr(p, PMC_DQM_QDATA(PMC_REQ_Q, 1), w1);
	pmc_wr(p, PMC_DQM_QDATA(PMC_REQ_Q, 2), param0);
	pmc_wr(p, PMC_DQM_QDATA(PMC_REQ_Q, 3), 0);	/* last word pushes */

	for (i = 0; i < 200; i++) {		/* stock waits up to 5 ms */
		if (pmc_rd(p, PMC_DQM_NOT_EMPTY_STS) & PMC_RPL_STS)
			break;
		usleep_range(50, 100);
	}
	if (!(pmc_rd(p, PMC_DQM_NOT_EMPTY_STS) & PMC_RPL_STS))
		return -ETIMEDOUT;

	for (w = 0; w < 4; w++)
		r[w] = pmc_rd(p, PMC_DQM_QDATA(PMC_RPL_Q, w));	/* last read pops */
	if (W0_MSGID(r[0]) != p->msgid || W0_CMD(r[0]) != cmd)
		return -EBADMSG;
	if (W0_ERR(r[0]))
		return -EIO;
	if (word2)
		*word2 = r[2];
	if (word3)
		*word3 = r[3];
	return 0;
}

static int bcm63381_pmc_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	struct bcm63381_pmc *p = dev_get_drvdata(dev);
	u32 code;
	int ret = 0;

	if (type != hwmon_temp || attr != hwmon_temp_input)
		return -EOPNOTSUPP;

	mutex_lock(&p->lock);
	/* the PVT monitor samples slowly: one mailbox round per second */
	if (!p->last || time_after(jiffies, p->last + HZ)) {
		ret = pmc_cmd(p, PMC_CMD_GET_PVT, 0, PMC_PVT_SEL_TEMP, &code, NULL);
		if (!ret) {
			code &= PVT_CODE_MASK;
			p->temp_mc = 418000 - (long)code * 5556 / 10;
			p->last = jiffies;
		}
	}
	*val = p->temp_mc;
	mutex_unlock(&p->lock);
	return ret;
}

static umode_t bcm63381_pmc_is_visible(const void *data,
				       enum hwmon_sensor_types type,
				       u32 attr, int channel)
{
	return type == hwmon_temp && attr == hwmon_temp_input ? 0444 : 0;
}

static const struct hwmon_channel_info * const bcm63381_pmc_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_ops bcm63381_pmc_ops = {
	.is_visible = bcm63381_pmc_is_visible,
	.read = bcm63381_pmc_read,
};

static const struct hwmon_chip_info bcm63381_pmc_chip = {
	.ops = &bcm63381_pmc_ops,
	.info = bcm63381_pmc_info,
};

static int bcm63381_pmc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bcm63381_pmc *p;
	struct device *hwmon;
	u32 chip, rev;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	mutex_init(&p->lock);

	p->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);

	mutex_lock(&p->lock);
	ret = pmc_cmd(p, PMC_CMD_REVISION, 0, 0, &chip, &rev);
	mutex_unlock(&p->lock);
	if (ret)
		return dev_err_probe(dev, -ENODEV,
				     "PMC does not answer the mailbox (%d, state %u)\n",
				     ret, (pmc_rd(p, PMC_CTRL_HOST_MBOX_IN) >> 24) & 7);

	platform_set_drvdata(pdev, p);
	hwmon = devm_hwmon_device_register_with_info(dev, "bcm63381_pmc", p,
						     &bcm63381_pmc_chip, NULL);
	if (IS_ERR(hwmon))
		return PTR_ERR(hwmon);

	dev_info(dev, "PMC %05x rev 0x%x (state %u, hw rev %u): PVT temperature sensor\n",
		 chip & 0xfffff, rev, (pmc_rd(p, PMC_CTRL_HOST_MBOX_IN) >> 24) & 7,
		 pmc_rd(p, PMC_CTRL_REV_ID));
	return 0;
}

static const struct of_device_id bcm63381_pmc_of_match[] = {
	{ .compatible = "brcm,bcm63381-pmc" },
	{ }
};
MODULE_DEVICE_TABLE(of, bcm63381_pmc_of_match);

static struct platform_driver bcm63381_pmc_driver = {
	.driver = {
		.name = "bcm63381-pmc-hwmon",
		.of_match_table = bcm63381_pmc_of_match,
	},
	.probe = bcm63381_pmc_probe,
};
module_platform_driver(bcm63381_pmc_driver);

MODULE_DESCRIPTION("BCM63381 PMC on-die temperature (PVT monitor via the PMC mailbox)");
MODULE_LICENSE("GPL");
