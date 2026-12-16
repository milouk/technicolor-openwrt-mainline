/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Si3226x dual-FXS SLIC driver: interface for the telephony glue
 * (bcm63xx-voice-dahdi.c).  All calls may sleep (SPI).
 */
#ifndef SI3226X_H
#define SI3226X_H

#include <linux/types.h>

struct device;
struct device_node;
struct si3226x;

#define SI3226X_NUM_CHANS	2

/* hook/ring events reported by the poll worker */
enum si3226x_event {
	SI3226X_EV_ONHOOK,
	SI3226X_EV_OFFHOOK,
};

typedef void (*si3226x_event_cb)(void *ctx, unsigned int chan,
				 enum si3226x_event ev);

/* Look up the probed SLIC behind a DT node; ERR_PTR(-EPROBE_DEFER) if not
 * (yet) bound, ERR_PTR(-ENODEV) if it failed its safety checks. */
struct si3226x *si3226x_get(struct device_node *np);
void si3226x_put(struct si3226x *si);
struct device *si3226x_dev(struct si3226x *si);

/* true once init reached the converter-on state (enable_dcdc=1 and every
 * check passed).  Line operations below return -EPERM otherwise. */
bool si3226x_lines_ready(struct si3226x *si);

int si3226x_set_event_cb(struct si3226x *si, si3226x_event_cb cb, void *ctx);

/* Line control (stock slicSiLabsModeControl semantics) */
int si3226x_line_open(struct si3226x *si, unsigned int chan);	/* LF OPEN */
int si3226x_line_idle(struct si3226x *si, unsigned int chan);	/* FWD ACTIVE */
int si3226x_line_oht(struct si3226x *si, unsigned int chan);	/* FWD OHT (CID) */
int si3226x_line_reverse(struct si3226x *si, unsigned int chan);/* REV ACTIVE */
int si3226x_ring_start(struct si3226x *si, unsigned int chan);
int si3226x_ring_stop(struct si3226x *si, unsigned int chan);
int si3226x_get_hook(struct si3226x *si, unsigned int chan, bool *offhook);

#endif /* SI3226X_H */
