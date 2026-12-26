/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_KUNIT_H
#define _LINUX_BLOOD_KUNIT_H

#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/blood/abi.h>
#include <linux/slab.h>

struct bkt_case {
	const char *location;
	u64 (*step)(u64 event, u64 reply);
	u16 input;
	u8 channel;
};

/* Optional observer belongs to the trusted controls and outlives cleanup. */
struct bkt_trace {
	unsigned int calls;
	unsigned int released;
	char message[192];
};

struct bkt_state {
	struct bk_call call;
	struct bkt_trace *trace;
};

static inline void bkt_release(void *data)
{
	struct bkt_state *state = data;

	if (state->trace)
		state->trace->released++;
	kfree(state);
}

static inline void bkt_run(struct kunit *test, const struct bkt_case *spec,
			   struct bkt_trace *trace)
{
	struct bkt_state *state;
	struct bk_request req;
	char message[192];
	s32 actual, expected;
	u64 word;

	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		goto init_error;
	state->trace = trace;
	if (kunit_add_action_or_reset(test, bkt_release, state))
		goto init_error;
	if (!spec->channel || spec->channel > 8 || !spec->step)
		goto init_error;

	state->call = (struct bk_call) {
		.entry = 0x90, .bus = 0x90, .channel = spec->channel,
		.saved = spec->input,
	};
	if (trace)
		trace->calls++;
	word = spec->step(bk_event(&state->call), 0);
	if (bk_decode(word, &req) || req.op != 0xf0 ||
	    req.role != 16 || req.resume != 1)
		goto invalid;
	actual = bk_value(&req);
	expected = sign_extend32(req.saved, 15);
	if (actual != expected) {
		scnprintf(message, sizeof(message), "%s: assert_eq: got %d, expected %d",
			  spec->location, actual, expected);
		goto fail;
	}

	bk_resume(&state->call, &req, 0);
	if (trace)
		trace->calls++;
	word = spec->step(bk_event(&state->call), state->call.reply);
	if (!bk_decode(word, &req) && req.op == BK_OP_FINISH && !req.arg)
		return;
invalid:
	scnprintf(message, sizeof(message), "%s: invalid return pc=%u word=%#llx",
		  spec->location, state->call.pc, word);
	goto fail;
init_error:
	scnprintf(message, sizeof(message), "%s: fixture initialization failed",
		  spec->location);
fail:
	kunit_set_failure(test);
	if (trace)
		strscpy(trace->message, message, sizeof(trace->message));
	else
		kunit_err(test, "%s\n", message);
}
#endif
