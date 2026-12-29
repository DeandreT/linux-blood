/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_IRQ_HANDOFF_H
#define BLOOD_IRQ_HANDOFF_H

#include <linux/types.h>

struct handoff;

/* One rendezvous at most, fixed before the first simulated edge. */
enum handoff_pause {
	HANDOFF_RUN,
	HANDOFF_BEFORE_PUBLISH,
	HANDOFF_BEFORE_ADMISSION,
};

enum handoff_policy {
	HANDOFF_LANES,
	HANDOFF_BUCKET,
	/* Trusted negative fixtures only. */
	HANDOFF_BAD_SLEEP,
	HANDOFF_BAD_VALUE,
	HANDOFF_BAD_FINISH,
	HANDOFF_BAD_WORK,
};

struct handoff_stats {
	unsigned int acquired, released, hard, queued, started, dropped;
	unsigned int sleeps, delay_ms, published, suppressed;
	u8 value, pending;
	int worker_error;
};

/* One sleepable owner serializes these calls. One successful capture per bind. */
struct handoff *handoff_bind(enum handoff_policy policy, enum handoff_pause pause);
int handoff_fire(struct handoff *h, unsigned int sample);
int handoff_unbind(struct handoff *h);
void handoff_destroy(struct handoff *h);

/* Fixture observations and the revoke linearization point. */
int handoff_wait(struct handoff *h, bool paused);
void handoff_resume(struct handoff *h);
void handoff_revoke(struct handoff *h);
void handoff_stats(struct handoff *h, struct handoff_stats *out);

#endif
