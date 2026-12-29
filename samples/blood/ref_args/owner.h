/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_REF_ARGS_OWNER_H
#define BLOOD_REF_ARGS_OWNER_H

#include <linux/blood/abi.h>
#include <linux/limits.h>
#include <linux/property.h>
#include <linux/string.h>

/* Single synchronous caller. No pointer survives acquisition. */
struct ref_snapshot {
	u16 cell[2];
	u8 count;
	bool present, live;
};

struct ref_stats {
	unsigned int created, removed, lookups, gets, puts;
	unsigned int counts, reads;
};

/* The owner supplies two fresh, unattached nodes, each with one property. */
static int snapshot_link(struct ref_snapshot *out, struct fwnode_handle *source,
			 struct fwnode_handle *target, struct ref_stats *stats)
{
	const struct software_node *root = to_software_node(source);
	const struct software_node *peer = to_software_node(target);
	const struct software_node_ref_args *ref;
	const struct property_entry *p;
	struct fwnode_reference_args args = {};
	struct ref_snapshot copy = {};
	u32 count, i;
	int ret;

	if (!root || !peer || root == peer || source->secondary || target->secondary)
		return -EINVAL;
	p = root->properties;
	if (!p || !p->name) {
		*out = (struct ref_snapshot) { .live = true };
		return 0;
	}
	if (strcmp(p->name, "sample-link"))
		return -ENOENT;
	if (p->type != DEV_PROP_REF || p->is_inline || !p->pointer ||
	    p->length != sizeof(*ref) || p[1].name)
		return -EINVAL;
	ref = p->pointer;
	if (ref->swnode || ref->fwnode != target)
		return -EINVAL;

	/* The backend copies the requested number, irrespective of ref->nargs. */
	p = peer->properties;
	if (!p || !p->name || strcmp(p->name, "#sample-cells"))
		return -ENOENT;
	if (p->type != DEV_PROP_U32 || !p->is_inline || p->length != sizeof(u32) ||
	    p[1].name)
		return -EINVAL;
	count = p->value.u32_data[0];
	if (count > ARRAY_SIZE(copy.cell) || ref->nargs > ARRAY_SIZE(copy.cell))
		return -EOVERFLOW;
	if (count != ref->nargs)
		return -EINVAL;

	stats->lookups++;
	ret = fwnode_property_get_reference_args(source, "sample-link", "#sample-cells",
						 0, 0, &args);
	if (ret)
		return ret;
	if (!args.fwnode)
		return -EINVAL;
	stats->gets++;
	if (args.fwnode != target || args.nargs != count) {
		ret = -EINVAL;
		goto put;
	}
	for (i = 0; i < count; i++) {
		if (args.args[i] > U16_MAX) {
			ret = -ERANGE;
			goto put;
		}
		copy.cell[i] = args.args[i];
	}
	copy.count = count;
	copy.present = true;
	copy.live = true;
	*out = copy;
put:
	fwnode_handle_put(args.fwnode);
	stats->puts++;
	return ret;
}

static void close_snapshot(struct ref_snapshot *s)
{
	*s = (struct ref_snapshot) {};
}

struct ref_call {
	const struct ref_snapshot *snapshot;
	struct ref_stats *stats;
	struct bk_call expected;
};

#define REF_SERVICE 0xcb
#define REF_ROLE 75
#define REF_COUNT 0xf0
#define REF_CELL 0xf1

static int ref_dispatch(struct ref_call *ctx, const struct bk_call *call,
			const struct bk_request *req)
{
	const struct ref_snapshot *s = ctx->snapshot;
	struct bk_call *want = &ctx->expected;
	int value;

	if (!s->live)
		return -ENODEV;
	if (bk_event(call) != bk_event(want) || call->reply != want->reply)
		return -EPROTO;
	if (req->op == BK_OP_FINISH) {
		if (!s->count || call->pc != s->count + 1)
			return -EPROTO;
		return bk_match(req, BK_OP_FINISH, 0, 0, s->cell[s->count - 1]) ?
			0 : -EPROTO;
	}
	if (!call->pc) {
		if (!bk_match(req, REF_COUNT, REF_ROLE, 1, 0))
			return -EPROTO;
		ctx->stats->counts++;
		if (!s->present)
			return -ENOENT;
		value = s->count;
	} else {
		if (req->op != REF_CELL || req->role != REF_ROLE)
			return -EPROTO;
		if (req->arg >= s->count)
			return -ERANGE;
		if (req->arg != call->pc - 1 || req->resume != call->pc + 1 ||
		    req->saved != (req->arg ? s->cell[0] : 0))
			return -EPROTO;
		value = s->cell[req->arg];
		ctx->stats->reads++;
	}
	bk_resume(want, req, value);
	return value;
}

extern u64 bk_ref_channel_v1(u64 event, u64 reply);
extern u64 bk_ref_interval_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(channel_pump, bk_ref_channel_v1, ref_dispatch, struct ref_call)
BK_DEFINE_RUNNER(interval_pump, bk_ref_interval_v1, ref_dispatch, struct ref_call)

static int read_snapshot(const struct ref_snapshot *s, struct ref_stats *stats,
			 bool interval, s32 *out)
{
	struct ref_call ctx = {
		.snapshot = s, .stats = stats,
		.expected = { .entry = REF_SERVICE, .bus = REF_SERVICE },
	};

	if (!s->live)
		return -ENODEV;
	if (interval)
		return interval_pump(&ctx, REF_SERVICE, REF_SERVICE, 0, out);
	return channel_pump(&ctx, REF_SERVICE, REF_SERVICE, 0, out);
}

#endif
