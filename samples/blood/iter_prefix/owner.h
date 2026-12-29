/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_ITER_PREFIX_OWNER_H
#define BLOOD_ITER_PREFIX_OWNER_H

#include <linux/blood/abi.h>
#include <linux/string.h>
#include <linux/uio.h>

#define PREFIX_SERVICE	0xcc
#define PREFIX_ROLE	76
#define PREFIX_READ	0xf0
#define PREFIX_ACCEPT	0xf1
#define PREFIX_MAX	6

/* One synchronous invocation with exclusive access to a private source.
 * The immutable kvec array and its bytes outlive the transaction.
 */
struct prefix_tx {
	struct iov_iter *source;
	struct iov_iter cursor;
	struct bk_call expected;
	u8 bytes[PREFIX_MAX];
	u8 copied, choice;
	bool more, finished;
};

struct prefix_progress {
	size_t copied, reverted, remaining;
};

static int prefix_begin(struct prefix_tx *tx, struct iov_iter *source)
{
	if (tx->source)
		return -EBUSY;
	if (!iov_iter_is_kvec(source) || iov_iter_rw(source) != ITER_SOURCE)
		return -EINVAL;
	tx->source = source;
	tx->cursor = *source;
	tx->expected = (struct bk_call) { .entry = PREFIX_SERVICE, .bus = PREFIX_SERVICE };
	tx->copied = copy_from_iter(tx->bytes, sizeof(tx->bytes), &tx->cursor);
	tx->more = iov_iter_count(&tx->cursor) != 0;
	return 0;
}

static int prefix_dispatch(struct prefix_tx *tx, const struct bk_call *call,
			   const struct bk_request *req)
{
	struct bk_call *want = &tx->expected;
	int value;

	if (!tx->source)
		return -ESTALE;
	if (tx->finished)
		return -EALREADY;
	if (bk_event(call) != bk_event(want) || call->reply != want->reply)
		return -EPROTO;
	if (tx->choice) {
		if (req->op == PREFIX_ACCEPT)
			return -EALREADY;
		if (!bk_match(req, BK_OP_FINISH, 0, 0, tx->choice))
			return -EPROTO;
		tx->finished = true;
		return 0;
	}
	if (req->op == PREFIX_READ) {
		if (!bk_match(req, PREFIX_READ, PREFIX_ROLE, call->pc + 1, call->pc))
			return -EPROTO;
		/* The first read can report an empty view without indexing it. */
		if (call->pc && call->pc >= tx->copied)
			return -ERANGE;
		value = tx->copied ? tx->bytes[call->pc] : 0;
		value |= tx->copied << 8 | tx->more << 11;
	} else if (req->op == PREFIX_ACCEPT) {
		if (!call->pc || req->role != PREFIX_ROLE || req->resume != 7 || req->saved)
			return -EPROTO;
		if (!req->arg || req->arg > tx->copied)
			return -ERANGE;
		tx->choice = req->arg;
		value = tx->choice;
	} else {
		return -EPROTO;
	}
	bk_resume(want, req, value);
	return value;
}

/* The only publication point. A failed pump also comes here, including
 * after ACCEPT. Never derive an unroll distance from an unchecked request.
 */
static int prefix_end(struct prefix_tx *tx, int status, s32 *accepted,
		      struct prefix_progress *progress)
{
	size_t keep, undo;

	if (!tx->source)
		return -ESTALE;
	if (!status && !tx->finished)
		status = -EPROTO;
	keep = status ? 0 : tx->choice;
	undo = tx->copied - keep;
	if (undo)
		iov_iter_revert(&tx->cursor, undo);
	progress->copied = tx->copied;
	progress->reverted = undo;
	progress->remaining = iov_iter_count(&tx->cursor);
	if (!status) {
		*tx->source = tx->cursor;
		*accepted = keep;
	}
	memzero_explicit(tx, sizeof(*tx));
	return status;
}

extern u64 bk_iter_delimiter_v1(u64 event, u64 reply);
extern u64 bk_iter_length_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(delimiter_pump, bk_iter_delimiter_v1, prefix_dispatch, struct prefix_tx)
BK_DEFINE_RUNNER(length_pump, bk_iter_length_v1, prefix_dispatch, struct prefix_tx)

static int select_prefix(struct iov_iter *source, bool framed, s32 *accepted,
			 struct prefix_progress *progress)
{
	struct prefix_tx tx = {};
	s32 result;
	int ret;

	ret = prefix_begin(&tx, source);
	if (ret)
		return ret;
	if (framed)
		ret = length_pump(&tx, PREFIX_SERVICE, PREFIX_SERVICE, 0, &result);
	else
		ret = delimiter_pump(&tx, PREFIX_SERVICE, PREFIX_SERVICE, 0, &result);
	return prefix_end(&tx, ret, accepted, progress);
}

#endif
