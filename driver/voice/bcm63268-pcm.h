/* SPDX-License-Identifier: GPL-2.0 */
/*
 * BCM63268 PCM + PCM-IUDMA driver: interface for the telephony glue.
 *
 * The callback runs in hard-IRQ context once per 1 ms (8 frames).  rx
 * and tx hold nframes * nchans native-endian (big-endian on BMIPS) 16-bit
 * linear samples, interleaved by channel: s[frame * nchans + chan].
 * Channel n is the n-th entry of the DT "brcm,timeslots" property.
 */
#ifndef BCM63268_PCM_H
#define BCM63268_PCM_H

#include <linux/types.h>

struct device;
struct device_node;
struct bcm63268_pcm;

#define BCM63268_PCM_FRAMES_PER_CB	8	/* 1 ms at 8 kHz */

typedef void (*bcm63268_pcm_cb)(void *ctx, const s16 *rx, s16 *tx,
				unsigned int nframes);

struct bcm63268_pcm *bcm63268_pcm_get(struct device_node *np);
void bcm63268_pcm_put(struct bcm63268_pcm *pcm);
struct device *bcm63268_pcm_dev(struct bcm63268_pcm *pcm);
unsigned int bcm63268_pcm_nchans(struct bcm63268_pcm *pcm);
int bcm63268_pcm_start(struct bcm63268_pcm *pcm, bcm63268_pcm_cb cb, void *ctx);
void bcm63268_pcm_stop(struct bcm63268_pcm *pcm);

#endif /* BCM63268_PCM_H */
