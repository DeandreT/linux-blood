// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/blood/tcg_guest.h>

extern u64 bk_file_replace_v1(u64 event, u64 reply);
static u64 replace_step(u64 event, u64 reply);

#include "replace.h"

struct fixture {
	struct replace_open first, peer;
	struct kiocb io;
	u8 input[REPLACE_MAX + 1];
	u64 request, finish;
	unsigned int calls;
};

/* Always call the linked leaf. Only the negative cases substitute words. */
static u64 replace_step(u64 event, u64 reply)
{
	struct kunit *test = kunit_get_current_test();
	struct fixture *f = test ? test->priv : NULL;
	u64 word = bk_file_replace_v1(event, reply);

	if (!f)
		return word;
	f->calls++;
	if (!reply && f->request)
		return f->request;
	if (reply && f->finish)
		return f->finish;
	return word;
}

static void cleanup_opens(void *data)
{
	struct fixture *f = data;

	replace_close(&f->first);
	replace_close(&f->peer);
}

static int replace_init(struct kunit *test)
{
	struct fixture *f;
	size_t i;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	test->priv = f;
	replace_init_open(&f->first);
	replace_init_open(&f->peer);
	init_sync_kiocb(&f->io, &f->first.file);
	for (i = 0; i < sizeof(f->input); i++)
		f->input[i] = i ^ 0x5a;
	f->input[3] = 0;
	return kunit_add_action_or_reset(test, cleanup_opens, f);
}

/* Distinct segments split the record immediately before the embedded NUL. */
static void source(struct iov_iter *it, struct kvec v[2], u8 *data, size_t n)
{
	size_t first = min_t(size_t, n, 3);

	v[0] = (struct kvec){ data, first };
	v[1] = (struct kvec){ data + first, n - first };
	iov_iter_kvec(it, ITER_SOURCE, v, 2, n);
}

static ssize_t put_record(struct replace_open *o, struct kiocb *io, u8 *data, size_t n)
{
	struct kvec v[2];
	struct iov_iter it;

	source(&it, v, data, n);
	return replace_write(o, io, &it, SIZE_MAX, false);
}

/* Read through the owner, with space past EOF. Check every unused byte. */
static void check_record(struct kunit *test, struct replace_open *o, const u8 *data, size_t n)
{
	u8 out[REPLACE_MAX + 1];
	struct kvec v[] = { { out, 2 }, { out + 2, sizeof(out) - 2 } };
	struct kiocb io;
	struct iov_iter it;

	memset(out, 0xa5, sizeof(out));
	init_sync_kiocb(&io, &o->file);
	iov_iter_kvec(&it, ITER_DEST, v, ARRAY_SIZE(v), sizeof(out));
	KUNIT_ASSERT_EQ(test, o->len, n);
	KUNIT_ASSERT_EQ(test, replace_read(o, &io, &it), (ssize_t)n);
	KUNIT_EXPECT_EQ(test, io.ki_pos, (loff_t)n);
	KUNIT_EXPECT_EQ(test, replace_read(o, &io, &it), 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), sizeof(out) - n);
	if (n)
		KUNIT_EXPECT_MEMEQ(test, out, data, n);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(out + n, 0xa5, sizeof(out) - n), NULL);
}

static void replace_grow(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct replace_open *o = &f->first;
	struct iov_iter it;
	struct kvec v[2];
	u8 window[5];
	struct kvec dest = { window, sizeof(window) };

	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input + 8, 8), 8);
	f->io.ki_pos = 5;
	source(&it, v, f->input, 193);
	KUNIT_ASSERT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false), 193);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 0);
	KUNIT_EXPECT_EQ(test, o->capacity, 193);
	KUNIT_EXPECT_EQ(test, o->allocations, 2);
	KUNIT_EXPECT_EQ(test, o->frees, 1);
	check_record(test, o, f->input, 193);
	iov_iter_kvec(&it, ITER_DEST, &dest, 1, sizeof(window));
	f->io.ki_pos = 2;
	KUNIT_ASSERT_EQ(test, replace_read(o, &f->io, &it), 5);
	KUNIT_EXPECT_MEMEQ(test, window, f->input + 2, sizeof(window));
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 7);
	source(&it, v, f->input + 12, 7);
	KUNIT_ASSERT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, true), 7);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, o->allocations, 2);
	KUNIT_EXPECT_EQ(test, f->calls, 6);
	check_record(test, o, f->input + 12, 7);

	/* The grant stays at 256 even when the reservation grows past it. */
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input, 256), 256);
	KUNIT_EXPECT_EQ(test, o->capacity, 386);
	KUNIT_EXPECT_EQ(test, put_record(o, &f->io, f->input, 257), -EMSGSIZE);
	check_record(test, o, f->input, 256);
	replace_close(o);
	KUNIT_EXPECT_EQ(test, o->allocations, 3);
	KUNIT_EXPECT_EQ(test, o->frees, 3);

	o = &f->peer;
	init_sync_kiocb(&f->io, &o->file);
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input, 8), 8);
	KUNIT_ASSERT_EQ(test, o->capacity, 8);
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input + 16, 9), 9);
	KUNIT_ASSERT_EQ(test, o->capacity, 16);
	KUNIT_EXPECT_EQ(test, o->allocations, 2);
	KUNIT_EXPECT_EQ(test, o->frees, 1);
	check_record(test, o, f->input + 16, 9);
	source(&it, v, f->input + 32, 10);
	f->io.ki_pos = 4;
	KUNIT_ASSERT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, true), 10);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 0);
	KUNIT_EXPECT_EQ(test, o->capacity, 16);
	KUNIT_EXPECT_EQ(test, o->allocations, 2);
	KUNIT_EXPECT_EQ(test, o->frees, 1);
	check_record(test, o, f->input + 32, 10);
	replace_close(o);
	KUNIT_EXPECT_EQ(test, o->frees, 2);
}

static void replace_empty(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct replace_open *o = &f->first;

	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input, 0), 0);
	KUNIT_EXPECT_EQ(test, o->allocations, 0);
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input, 11), 11);
	f->io.ki_pos = 7;
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input, 0), 0);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, o->capacity, 11);
	KUNIT_EXPECT_EQ(test, f->calls, 6);
	check_record(test, o, NULL, 0);
}

static void replace_short(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct replace_open *o = &f->first;
	struct iov_iter it;
	struct kvec v[2];
	u8 next;

	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input + 20, 9), 9);
	source(&it, v, f->input, 19);
	f->io.ki_pos = 2;
	KUNIT_ASSERT_EQ(test, replace_write(o, &f->io, &it, 5, false), 5);
	KUNIT_EXPECT_EQ(test, o->capacity, 19);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 14);
	check_record(test, o, f->input, 5);
	f->io.ki_pos = 4;
	KUNIT_ASSERT_EQ(test, replace_write(o, &f->io, &it, 0, false), 0);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 14);
	KUNIT_ASSERT_EQ(test, copy_from_iter(&next, 1, &it), 1);
	KUNIT_EXPECT_EQ(test, next, f->input[5]);
	check_record(test, o, NULL, 0);
}

static void replace_reserve_fail(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct replace_open *o = &f->first;
	struct iov_iter it;
	struct kvec v[2];

	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input + 30, 6), 6);
	source(&it, v, f->input, REPLACE_MAX);
	f->io.ki_pos = 3;
	KUNIT_ASSERT_EQ(test, replace_write(o, &f->io, &it, 1, true), -ENOMEM);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 3);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), REPLACE_MAX);
	KUNIT_EXPECT_EQ(test, o->capacity, 6);
	KUNIT_EXPECT_EQ(test, o->allocations, 1);
	KUNIT_EXPECT_EQ(test, o->frees, 0);
	check_record(test, o, NULL, 0);
	KUNIT_ASSERT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false), REPLACE_MAX);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 0);
	KUNIT_EXPECT_EQ(test, o->frees, 1);
	check_record(test, o, f->input, REPLACE_MAX);
}

static void replace_guards(struct kunit *test)
{
	static const struct {
		u64 request, finish;
		int error;
	} bad[] = {
		{ 0xf911010000000000ULL, 0, -ERANGE },
		{ 0xf911010000000101ULL, 0, -ERANGE },
		{ 0xf811010000000008ULL, 0, -EPROTO },
		{ 0xf910010000000008ULL, 0, -EPROTO },
		{ 0xf911020000000008ULL, 0, -EPROTO },
		{ 0xf911010001000008ULL, 0, -EPROTO },
		{ 0x0100000000000000ULL, 0, -EPROTO },
		{ 0, 0x0100000000000001ULL, -EPROTO },
		{ 0, 0x020000000000000dULL, -EACCES },
		{ 0xf911010000000007ULL, 0, -EMSGSIZE },
	};
	struct fixture *f = test->priv;
	struct replace_open *o = &f->first;
	struct iov_iter it;
	struct kvec v[2];
	size_t i;

	KUNIT_EXPECT_EQ(test, bk_file_replace_v1(0x0191910900000000ULL, 0),
			0xf911010000000100ULL);
	KUNIT_EXPECT_EQ(test, bk_file_replace_v1(0x0191910800000000ULL, 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_file_replace_v1(0x0191910901000000ULL,
						0xf811000000000000ULL), 0ULL);
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input + 20, 6), 6);
	f->io.ki_pos = 3;
	source(&it, v, f->input, 8);
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		f->request = bad[i].request;
		f->finish = bad[i].finish;
		KUNIT_EXPECT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false),
				bad[i].error);
		KUNIT_ASSERT_EQ(test, iov_iter_count(&it), 8);
		KUNIT_ASSERT_EQ(test, f->io.ki_pos, 3);
		check_record(test, o, f->input + 20, 6);
	}
	f->request = 0;
	f->finish = 0;
	source(&it, v, f->input, sizeof(f->input));
	KUNIT_EXPECT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false), -EMSGSIZE);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), sizeof(f->input));
	f->calls = 0;
	iov_iter_discard(&it, ITER_DEST, 8);
	KUNIT_EXPECT_EQ(test, replace_read(o, &f->io, &it), -EINVAL);
	iov_iter_kvec(&it, ITER_DEST, v, 2, sizeof(f->input));
	KUNIT_EXPECT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false), -EINVAL);
	source(&it, v, f->input, 8);
	KUNIT_EXPECT_EQ(test, replace_read(o, &f->io, &it), -EINVAL);
	f->io.ki_pos = -1;
	KUNIT_EXPECT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false), -EINVAL);
	f->io.ki_pos = 3;
	o->file.f_mode &= ~FMODE_WRITE;
	KUNIT_EXPECT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false), -EBADF);
	o->file.f_mode |= FMODE_WRITE;
	f->io.ki_flags |= IOCB_NOWAIT;
	KUNIT_EXPECT_EQ(test, replace_write(o, &f->io, &it, SIZE_MAX, false), -EAGAIN);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 8);
	KUNIT_EXPECT_EQ(test, f->io.ki_pos, 3);
	KUNIT_EXPECT_EQ(test, f->calls, 0);
	KUNIT_EXPECT_EQ(test, o->allocations, 1);
	KUNIT_EXPECT_EQ(test, o->frees, 0);
	check_record(test, o, f->input + 20, 6);
}

static void replace_lifetime(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct replace_open *o = &f->first;
	struct kiocb other;

	init_sync_kiocb(&other, &f->peer.file);
	KUNIT_ASSERT_EQ(test, put_record(&f->peer, &other, f->input + 16, 9), 9);
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input, 7), 7);
	KUNIT_ASSERT_EQ(test, put_record(o, &f->io, f->input, 193), 193);
	KUNIT_EXPECT_PTR_NE(test, o->bytes, f->peer.bytes);
	KUNIT_EXPECT_EQ(test, put_record(o, &other, f->input, 4), -EBADF);
	check_record(test, &f->peer, f->input + 16, 9);
	replace_close(o);
	replace_close(o);
	KUNIT_EXPECT_EQ(test, put_record(o, &f->io, f->input, 4), -EBADF);
	KUNIT_EXPECT_PTR_EQ(test, o->bytes, NULL);
	KUNIT_EXPECT_EQ(test, o->capacity, 0);
	KUNIT_EXPECT_EQ(test, o->allocations, 2);
	KUNIT_EXPECT_EQ(test, o->frees, 2);
	check_record(test, &f->peer, f->input + 16, 9);
	replace_close(&f->peer);
	KUNIT_EXPECT_EQ(test, f->peer.allocations, 1);
	KUNIT_EXPECT_EQ(test, f->peer.frees, 1);
}

static struct kunit_case replace_cases[] = {
	KUNIT_CASE(replace_grow),
	KUNIT_CASE(replace_empty),
	KUNIT_CASE(replace_short),
	KUNIT_CASE(replace_reserve_fail),
	KUNIT_CASE(replace_guards),
	KUNIT_CASE(replace_lifetime),
	{}
};

static struct kunit_suite replace_suite = {
	.name = "blood-file-replace",
	.init = replace_init,
	.test_cases = replace_cases,
};
kunit_test_suite(replace_suite);
