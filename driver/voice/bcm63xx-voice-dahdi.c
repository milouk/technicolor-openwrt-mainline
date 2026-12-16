// SPDX-License-Identifier: GPL-2.0
/*
 * DAHDI glue for the BCM63268/BCM63381 Si3226x FXS ports (TG789vac v2,
 * TG788vac v3): one analog FXS span with the
 * two Si3226x lines, audio through the BCM63268 PCM block.
 *
 *   DT:  fxs { compatible = "brcm,bcm63xx-fxs-dahdi";
 *              brcm,slic = <&slic>; brcm,pcm = <&pcm>; };
 *
 * Signalling: DAHDI hooksig() runs in atomic context, the SLIC is on SPI,
 * so line changes are queued to a work item.  Hook state comes from the
 * SLIC poll worker (process context) through dahdi_hooksig().
 * Audio: the PCM IRQ calls back once per DAHDI chunk (1 ms); samples are
 * 16-bit linear and converted with the channel's law tables.
 */

#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <dahdi/kernel.h>

#include "bcm63268-pcm.h"
#include "si3226x.h"

#define NCHANS	SI3226X_NUM_CHANS

#if DAHDI_CHUNKSIZE != BCM63268_PCM_FRAMES_PER_CB
#error "PCM callback granularity must equal DAHDI_CHUNKSIZE"
#endif

enum fxs_line_req {
	REQ_NONE,
	REQ_IDLE,	/* forward active (stock mode 1) */
	REQ_OHT,	/* on-hook transmission (stock mode 2, caller ID) */
	REQ_REVERSE,	/* reverse active (stock mode 7) */
	REQ_RING,	/* stock mode 5 */
	REQ_OPEN,	/* battery off (stock mode 0) */
};

struct fxs_dahdi {
	struct device *dev;
	struct si3226x *si;
	struct bcm63268_pcm *pcm;

	struct dahdi_device *ddev;
	struct dahdi_span span;
	struct dahdi_chan _chans[NCHANS];
	struct dahdi_chan *chans[NCHANS];

	spinlock_t req_lock;
	enum fxs_line_req req[NCHANS];
	bool reversed[NCHANS];
	unsigned long oht_until[NCHANS];	/* jiffies, 0 = off */
	struct work_struct line_work;
	struct delayed_work oht_work;

	u8 lasttx[NCHANS][DAHDI_CHUNKSIZE];
	bool registered;
};

static void fxs_queue(struct fxs_dahdi *fx, unsigned int ch,
		      enum fxs_line_req r)
{
	unsigned long flags;

	spin_lock_irqsave(&fx->req_lock, flags);
	fx->req[ch] = r;
	spin_unlock_irqrestore(&fx->req_lock, flags);
	schedule_work(&fx->line_work);
}

static enum fxs_line_req fxs_idle_req(struct fxs_dahdi *fx, unsigned int ch)
{
	if (fx->oht_until[ch] && time_before(jiffies, fx->oht_until[ch]))
		return REQ_OHT;
	return fx->reversed[ch] ? REQ_REVERSE : REQ_IDLE;
}

static void fxs_line_work(struct work_struct *w)
{
	struct fxs_dahdi *fx = container_of(w, struct fxs_dahdi, line_work);
	enum fxs_line_req r[NCHANS];
	unsigned long flags;
	unsigned int ch;
	int ret = 0;

	spin_lock_irqsave(&fx->req_lock, flags);
	for (ch = 0; ch < NCHANS; ch++) {
		r[ch] = fx->req[ch];
		fx->req[ch] = REQ_NONE;
	}
	spin_unlock_irqrestore(&fx->req_lock, flags);

	for (ch = 0; ch < NCHANS; ch++) {
		switch (r[ch]) {
		case REQ_IDLE:
			ret = si3226x_line_idle(fx->si, ch);
			break;
		case REQ_OHT:
			ret = si3226x_line_oht(fx->si, ch);
			break;
		case REQ_REVERSE:
			ret = si3226x_line_reverse(fx->si, ch);
			break;
		case REQ_RING:
			ret = si3226x_ring_start(fx->si, ch);
			break;
		case REQ_OPEN:
			ret = si3226x_line_open(fx->si, ch);
			break;
		case REQ_NONE:
			continue;
		}
		if (ret)
			dev_warn(fx->dev, "line %u: request %d failed: %d\n",
				 ch, r[ch], ret);
	}
}

static void fxs_oht_work(struct work_struct *w)
{
	struct fxs_dahdi *fx = container_of(to_delayed_work(w), struct fxs_dahdi,
					    oht_work);
	unsigned int ch;
	bool pending = false;

	for (ch = 0; ch < NCHANS; ch++) {
		if (!fx->oht_until[ch])
			continue;
		if (time_after_eq(jiffies, fx->oht_until[ch])) {
			fx->oht_until[ch] = 0;
			fxs_queue(fx, ch, fxs_idle_req(fx, ch));
		} else {
			pending = true;
		}
	}
	if (pending)
		schedule_delayed_work(&fx->oht_work, msecs_to_jiffies(10));
}

/* --- DAHDI span ops --- */

static int fxs_hooksig(struct dahdi_chan *chan, enum dahdi_txsig txsig)
{
	struct fxs_dahdi *fx = chan->pvt;
	unsigned int ch = chan->chanpos - 1;

	switch (txsig) {
	case DAHDI_TXSIG_ONHOOK:
	case DAHDI_TXSIG_OFFHOOK:
		fxs_queue(fx, ch, fxs_idle_req(fx, ch));
		break;
	case DAHDI_TXSIG_START:
		fxs_queue(fx, ch, REQ_RING);
		break;
	case DAHDI_TXSIG_KEWL:
		fxs_queue(fx, ch, REQ_OPEN);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int fxs_ioctl(struct dahdi_chan *chan, unsigned int cmd,
		     unsigned long data)
{
	struct fxs_dahdi *fx = chan->pvt;
	unsigned int ch = chan->chanpos - 1;
	int x;

	switch (cmd) {
	case DAHDI_ONHOOKTRANSFER:
		if (get_user(x, (__user int *)data))
			return -EFAULT;
		fx->oht_until[ch] = jiffies + msecs_to_jiffies(x) + 1;
		fxs_queue(fx, ch, REQ_OHT);
		schedule_delayed_work(&fx->oht_work, msecs_to_jiffies(10));
		return 0;
	case DAHDI_SETPOLARITY:
		if (get_user(x, (__user int *)data))
			return -EFAULT;
		fx->reversed[ch] = !!x;
		fxs_queue(fx, ch, fxs_idle_req(fx, ch));
		return 0;
	default:
		return -ENOTTY;
	}
}

static int fxs_open(struct dahdi_chan *chan)
{
	return 0;
}

static int fxs_close(struct dahdi_chan *chan)
{
	return 0;
}

static const struct dahdi_span_ops fxs_span_ops = {
	.owner = THIS_MODULE,
	.hooksig = fxs_hooksig,
	.ioctl = fxs_ioctl,
	.open = fxs_open,
	.close = fxs_close,
};

/* --- events and audio --- */

static void fxs_event(void *ctx, unsigned int ch, enum si3226x_event ev)
{
	struct fxs_dahdi *fx = ctx;

	if (!fx->registered || ch >= NCHANS)
		return;
	dahdi_hooksig(fx->chans[ch], ev == SI3226X_EV_OFFHOOK ?
				     DAHDI_RXSIG_OFFHOOK : DAHDI_RXSIG_ONHOOK);
}

/* hard-IRQ context, once per DAHDI_CHUNKSIZE frames */
static void fxs_audio(void *ctx, const s16 *rx, s16 *tx, unsigned int nframes)
{
	struct fxs_dahdi *fx = ctx;
	unsigned int ch, i;

	if (!fx->registered)
		return;

	dahdi_transmit(&fx->span);
	for (ch = 0; ch < NCHANS; ch++) {
		struct dahdi_chan *c = fx->chans[ch];

		for (i = 0; i < nframes; i++) {
			tx[i * NCHANS + ch] = DAHDI_XLAW(c->writechunk[i], c);
			c->readchunk[i] = DAHDI_LIN2X(rx[i * NCHANS + ch], c);
		}
		dahdi_ec_chunk(c, c->readchunk, fx->lasttx[ch]);
		memcpy(fx->lasttx[ch], c->writechunk, DAHDI_CHUNKSIZE);
	}
	dahdi_receive(&fx->span);
}

/* --- platform driver --- */

static int fxs_get_suppliers(struct fxs_dahdi *fx)
{
	struct device_node *np = fx->dev->of_node, *sn, *pn;
	struct si3226x *si;
	struct bcm63268_pcm *pcm;

	sn = of_parse_phandle(np, "brcm,slic", 0);
	pn = of_parse_phandle(np, "brcm,pcm", 0);
	if (!sn || !pn) {
		of_node_put(sn);
		of_node_put(pn);
		return dev_err_probe(fx->dev, -EINVAL, "brcm,slic / brcm,pcm missing\n");
	}
	si = si3226x_get(sn);
	pcm = bcm63268_pcm_get(pn);
	of_node_put(sn);
	of_node_put(pn);
	if (IS_ERR(si) || IS_ERR(pcm)) {
		int err = IS_ERR(si) ? PTR_ERR(si) : PTR_ERR(pcm);

		if (!IS_ERR(si))
			si3226x_put(si);
		if (!IS_ERR(pcm))
			bcm63268_pcm_put(pcm);
		return dev_err_probe(fx->dev, err, "SLIC/PCM not available\n");
	}
	fx->si = si;
	fx->pcm = pcm;
	return 0;
}

/* the DT root "model" (e.g. "Technicolor TG788vac v3"), or a generic name */
static const char *fxs_board_model(struct device *dev)
{
	struct device_node *root = of_find_node_by_path("/");
	const char *model = NULL;
	const char *ret;

	if (root)
		of_property_read_string(root, "model", &model);
	ret = devm_kstrdup(dev, model ?: "BCM63xx", GFP_KERNEL);
	of_node_put(root);
	return ret ?: "BCM63xx";
}

static int fxs_probe(struct platform_device *pdev)
{
	const char *model;
	struct fxs_dahdi *fx;
	unsigned int ch;
	int ret;

	fx = devm_kzalloc(&pdev->dev, sizeof(*fx), GFP_KERNEL);
	if (!fx)
		return -ENOMEM;
	fx->dev = &pdev->dev;
	spin_lock_init(&fx->req_lock);
	INIT_WORK(&fx->line_work, fxs_line_work);
	INIT_DELAYED_WORK(&fx->oht_work, fxs_oht_work);

	ret = fxs_get_suppliers(fx);
	if (ret)
		return ret;
	if (!si3226x_lines_ready(fx->si)) {
		dev_err(fx->dev, "SLIC lines not ready (enable_dcdc=0 or init failed)\n");
		ret = -ENODEV;
		goto err_put;
	}
	if (bcm63268_pcm_nchans(fx->pcm) != NCHANS) {
		dev_err(fx->dev, "PCM must carry exactly %d timeslots\n", NCHANS);
		ret = -EINVAL;
		goto err_put;
	}

	fx->ddev = dahdi_create_device();
	if (!fx->ddev) {
		ret = -ENOMEM;
		goto err_put;
	}
	/* board-agnostic: describe the span with the machine model from the DT */
	model = fxs_board_model(fx->dev);
	fx->ddev->manufacturer = "Broadcom";
	fx->ddev->devicetype = devm_kasprintf(fx->dev, GFP_KERNEL, "%s FXS (Si3226x)", model);
	fx->ddev->location = "on-board";
	snprintf(fx->span.name, sizeof(fx->span.name), "BCM63xxFXS/0");
	snprintf(fx->span.desc, sizeof(fx->span.desc), "%s FXS ports", model);
	fx->span.channels = NCHANS;
	fx->span.chans = fx->chans;
	fx->span.flags = DAHDI_FLAG_RBS;
	fx->span.deflaw = DAHDI_LAW_ALAW;	/* ETSI */
	fx->span.spantype = SPANTYPE_ANALOG_FXS;
	fx->span.ops = &fxs_span_ops;
	for (ch = 0; ch < NCHANS; ch++) {
		struct dahdi_chan *c = &fx->_chans[ch];

		fx->chans[ch] = c;
		snprintf(c->name, sizeof(c->name), "BCM63xxFXS/0/%u", ch + 1);
		c->sigcap = DAHDI_SIG_FXOKS | DAHDI_SIG_FXOLS | DAHDI_SIG_FXOGS |
			    DAHDI_SIG_SF | DAHDI_SIG_CLEAR;
		c->chanpos = ch + 1;
		c->pvt = fx;
	}
	list_add_tail(&fx->span.device_node, &fx->ddev->spans);
	ret = dahdi_register_device(fx->ddev, fx->dev);
	if (ret) {
		dev_err(fx->dev, "dahdi_register_device: %d\n", ret);
		goto err_free;
	}
	fx->registered = true;

	device_link_add(fx->dev, bcm63268_pcm_dev(fx->pcm),
			DL_FLAG_AUTOREMOVE_CONSUMER);
	device_link_add(fx->dev, si3226x_dev(fx->si),
			DL_FLAG_AUTOREMOVE_CONSUMER);
	si3226x_set_event_cb(fx->si, fxs_event, fx);
	ret = bcm63268_pcm_start(fx->pcm, fxs_audio, fx);
	if (ret)
		goto err_unreg;
	/* lines idle with battery, as stock mmpbx does once a port is enabled */
	for (ch = 0; ch < NCHANS; ch++)
		fxs_queue(fx, ch, REQ_IDLE);
	platform_set_drvdata(pdev, fx);
	dev_info(fx->dev, "DAHDI span %s registered\n", fx->span.name);
	return 0;

err_unreg:
	si3226x_set_event_cb(fx->si, NULL, NULL);
	fx->registered = false;
	dahdi_unregister_device(fx->ddev);
err_free:
	dahdi_free_device(fx->ddev);
err_put:
	si3226x_put(fx->si);
	bcm63268_pcm_put(fx->pcm);
	return ret;
}

static void fxs_remove(struct platform_device *pdev)
{
	struct fxs_dahdi *fx = platform_get_drvdata(pdev);
	unsigned int ch;

	si3226x_set_event_cb(fx->si, NULL, NULL);
	bcm63268_pcm_stop(fx->pcm);
	fx->registered = false;
	cancel_delayed_work_sync(&fx->oht_work);
	cancel_work_sync(&fx->line_work);
	for (ch = 0; ch < NCHANS; ch++)
		si3226x_line_open(fx->si, ch);
	dahdi_unregister_device(fx->ddev);
	dahdi_free_device(fx->ddev);
	si3226x_put(fx->si);
	bcm63268_pcm_put(fx->pcm);
}

static const struct of_device_id fxs_of_match[] = {
	{ .compatible = "brcm,bcm63xx-fxs-dahdi" },
	{ }
};
MODULE_DEVICE_TABLE(of, fxs_of_match);

static struct platform_driver fxs_driver = {
	.driver = {
		.name = "bcm63xx-fxs-dahdi",
		.of_match_table = fxs_of_match,
	},
	.probe = fxs_probe,
	.remove = fxs_remove,
};
module_platform_driver(fxs_driver);

MODULE_DESCRIPTION("DAHDI span for BCM63268/BCM63381 Si3226x FXS ports");
MODULE_LICENSE("GPL");
