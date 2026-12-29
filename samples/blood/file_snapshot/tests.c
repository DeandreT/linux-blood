// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/blood/files.h>
#include <linux/blood/tcg_guest.h>
#include <linux/mm.h>

/* Private, serialized callers keep the open alive through capture. No file,
 * grant or device reference escapes. Only this unit sees the page owner.
 */
struct capture {
	struct page *page;
	size_t len;
	unsigned int allocated, published, puts;
};

enum capture_fault { CAP_NONE, CAP_ALLOC, CAP_COPIED };

static void discard_page(struct capture *c, struct page *page)
{
	memzero_explicit(page_address(page), PAGE_SIZE);
	put_page(page);
	c->puts++;
}

static void drop_capture(struct capture *c)
{
	struct page *page = c->page;

	c->page = NULL;
	c->len = 0;
	if (page)
		discard_page(c, page);
}

/* GFP_KERNEL supplies directly accessible RAM. Never copy a short prefix. */
static int copy_record(struct file *file, struct capture *c, u16 limit,
		       enum capture_fault fault)
{
	struct bk_file *s = file->private_data;
	struct page *page;
	size_t len = 0;
	int ret = 0;

	if (c->page)
		return -EBUSY;
	if (fault == CAP_ALLOC)
		return -ENOMEM;
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page)
		return -ENOMEM;
	c->allocated++;
	scoped_guard(mutex, &s->lock) {
		len = s->length;
		if (READ_ONCE(s->device->revoked))
			ret = -ENODEV;
		else if (!len)
			ret = -ENODATA;
		else if (len > limit || len > sizeof(s->bytes))
			ret = -EMSGSIZE;
		else
			memcpy(page_address(page), s->bytes, len);
	}
	if (!ret && fault == CAP_COPIED)
		ret = -ECANCELED;
	if (ret) {
		discard_page(c, page);
		return ret;
	}
	c->len = len;
	c->page = page;
	c->published++;
	return 0;
}

struct fixture {
	struct bk_misc *dev;
	struct file first, peer;
	struct capture old, latest;
	unsigned int calls;
	struct {
		u64 event, reply, word;
	} observed[4];
};

/* Private synchronous fixture only. Record the actual leaf returns without
 * changing them. Count excess calls even after the observation array fills.
 */
static u64 observe_policy(u64 event, u64 reply, u64 word)
{
	struct kunit *test = kunit_get_current_test();
	struct fixture *f = test ? test->priv : NULL;

	if (f && f->calls < ARRAY_SIZE(f->observed)) {
		f->observed[f->calls].event = event;
		f->observed[f->calls].reply = reply;
		f->observed[f->calls].word = word;
	}
	if (f)
		f->calls++;
	return word;
}

/* Bind to the open's own policy. No new fops entry or registration. */
#define DEFINE_CAPTURE(tag, policy)						\
	extern u64 policy(u64 event, u64 reply);					\
	static u64 tag##_observed(u64 event, u64 reply)				\
	{									\
		return observe_policy(event, reply, policy(event, reply));	\
	}									\
	BK_DEFINE_MISC(tag, tag##_observed)					\
	static int tag##_capture(struct file *file, struct capture *c,		\
				 enum capture_fault fault)			\
	{									\
		u16 read_limit, snapshot_limit;					\
		int ret;							\
										\
		if (file->f_op != &tag##_fops)					\
			return -EXDEV;						\
		ret = bk_file_admit(file, FMODE_READ);				\
		if (ret)							\
			return ret;						\
		ret = tag##_grant(BK_FILE_READ, &read_limit);			\
		if (ret)							\
			return ret;						\
		ret = tag##_grant(BK_FILE_SNAPSHOT, &snapshot_limit);		\
		if (ret)							\
			return ret;						\
		return copy_record(file, c, min(read_limit, snapshot_limit), fault); \
	}

DEFINE_CAPTURE(receipt, bk_receipt_step_v1)
DEFINE_CAPTURE(transient, bk_transient_step_v1)
DEFINE_CAPTURE(sealed_code, bk_sealed_code_step_v1)
DEFINE_CAPTURE(short_view, bk_short_view_step_v1)

static int close_files(struct fixture *f)
{
	struct bk_misc *dev = f->dev;

	if (!dev)
		return 0;
	if (f->first.private_data)
		f->first.f_op->release(NULL, &f->first);
	if (f->peer.private_data)
		f->peer.f_op->release(NULL, &f->peer);
	f->dev = NULL;
	return kref_put(&dev->refs, bk_misc_free);
}

static void cleanup_capture(void *data)
{
	struct fixture *f = data;

	close_files(f);
	drop_capture(&f->latest);
	drop_capture(&f->old);
}

static int capture_init(struct kunit *test)
{
	struct fixture *f;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->dev = kzalloc(sizeof(*f->dev), GFP_KERNEL);
	if (!f->dev)
		return -ENOMEM;
	kref_init(&f->dev->refs);
	test->priv = f;
	return kunit_add_action_or_reset(test, cleanup_capture, f);
}

static int open_private(struct fixture *f, struct file *file,
			const struct file_operations *ops)
{
	(void)receipt_register;
	(void)transient_register;
	(void)sealed_code_register;
	(void)short_view_register;
	f->dev->misc.fops = ops;
	file->f_op = ops;
	file->f_mode = FMODE_READ | FMODE_WRITE;
	file->private_data = &f->dev->misc;
	return ops->open(NULL, file);
}

static ssize_t store(struct file *file, const char *text)
{
	struct kvec v = { (void *)text, strlen(text) };
	struct iov_iter it;
	struct kiocb io;

	init_sync_kiocb(&io, file);
	iov_iter_kvec(&it, ITER_SOURCE, &v, 1, v.iov_len);
	return file->f_op->write_iter(&io, &it);
}

static void check_read(struct kunit *test, struct file *file, const char *text)
{
	char data[8] = {};
	struct kvec v = { data, sizeof(data) };
	struct iov_iter it;
	struct kiocb io;

	init_sync_kiocb(&io, file);
	iov_iter_kvec(&it, ITER_DEST, &v, 1, sizeof(data));
	KUNIT_ASSERT_EQ(test, file->f_op->read_iter(&io, &it), (ssize_t)strlen(text));
	KUNIT_EXPECT_MEMEQ(test, data, text, strlen(text));
}

static void check_capture(struct kunit *test, const struct capture *c, const char *text)
{
	const u8 *bytes;

	KUNIT_ASSERT_NOT_NULL(test, c->page);
	KUNIT_ASSERT_EQ(test, c->len, strlen(text));
	KUNIT_EXPECT_EQ(test, page_count(c->page), 1);
	bytes = page_address(c->page);
	KUNIT_EXPECT_MEMEQ(test, bytes, text, c->len);
	KUNIT_EXPECT_NULL(test, memchr_inv(bytes + c->len, 0, PAGE_SIZE - c->len));
}

static void check_grant(struct kunit *test, unsigned int i, u8 action, u16 limit)
{
	struct fixture *f = test->priv;
	u64 event = 0x0191910000000000ULL | ((u64)action << 32);
	u64 tag = ((u64)(BK_FILE_BASE + action) << 56) | (17ULL << 48);

	KUNIT_ASSERT_LT(test, i + 1, ARRAY_SIZE(f->observed));
	KUNIT_ASSERT_GT(test, f->calls, i + 1);
	KUNIT_EXPECT_EQ(test, f->observed[i].event, event);
	KUNIT_EXPECT_EQ(test, f->observed[i].reply, 0ULL);
	KUNIT_EXPECT_EQ(test, f->observed[i].word, tag | (1ULL << 40) | limit);
	KUNIT_EXPECT_EQ(test, f->observed[i + 1].event, event | (1ULL << 24));
	KUNIT_EXPECT_EQ(test, f->observed[i + 1].reply, tag);
	KUNIT_EXPECT_EQ(test, f->observed[i + 1].word, 1ULL << 56);
}

static void capture_lifetime(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct file *file = &f->first;

	KUNIT_ASSERT_EQ(test, open_private(f, file, &receipt_fops), 0);
	KUNIT_ASSERT_EQ(test, open_private(f, &f->peer, &receipt_fops), 0);
	KUNIT_ASSERT_EQ(test, store(&f->peer, "peer"), 4);
	KUNIT_ASSERT_EQ(test, store(file, "before"), 6);
	file->f_pos = 2;
	f->calls = 0;
	KUNIT_ASSERT_EQ(test, receipt_capture(file, &f->old, CAP_NONE), 0);
	KUNIT_EXPECT_EQ(test, f->calls, 4U);
	check_grant(test, 0, BK_FILE_READ, 8);
	check_grant(test, 2, BK_FILE_SNAPSHOT, 6);
	KUNIT_EXPECT_EQ(test, file->f_pos, 2);
	KUNIT_ASSERT_EQ(test, store(file, "xy"), 2);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, &f->old, CAP_NONE), -EBUSY);
	KUNIT_ASSERT_EQ(test, receipt_capture(file, &f->latest, CAP_NONE), 0);
	KUNIT_EXPECT_PTR_NE(test, f->old.page, f->latest.page);
	check_read(test, file, "xy");
	check_read(test, &f->peer, "peer");
	check_capture(test, &f->old, "before");
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 3U);
	KUNIT_EXPECT_EQ(test, file->f_op->release(NULL, file), 0);
	KUNIT_EXPECT_NULL(test, file->private_data);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 2U);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, &f->old, CAP_NONE), -ENODEV);
	KUNIT_EXPECT_EQ(test, close_files(f), 1);
	KUNIT_EXPECT_NULL(test, f->peer.private_data);
	check_capture(test, &f->old, "before");
	check_capture(test, &f->latest, "xy");
	drop_capture(&f->latest);
	check_capture(test, &f->old, "before");
	drop_capture(&f->old);
	drop_capture(&f->old);
	KUNIT_EXPECT_NULL(test, f->old.page);
	KUNIT_EXPECT_EQ(test, f->old.len, 0U);
	KUNIT_EXPECT_EQ(test, f->old.puts, 1U);
	KUNIT_EXPECT_EQ(test, f->latest.puts, 1U);
}

static void capture_denied(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct file *file = &f->first;

	KUNIT_ASSERT_EQ(test, open_private(f, file, &transient_fops), 0);
	KUNIT_ASSERT_EQ(test, store(file, "code"), 4);
	check_read(test, file, "code");
	f->calls = 0;
	KUNIT_EXPECT_EQ(test, transient_capture(file, &f->old, CAP_NONE), -EACCES);
	KUNIT_EXPECT_EQ(test, f->calls, 3U);
	check_grant(test, 0, BK_FILE_READ, 4);
	KUNIT_EXPECT_EQ(test, f->observed[2].event, 0x0191910700000000ULL);
	KUNIT_EXPECT_EQ(test, f->observed[2].word, (2ULL << 56) | EACCES);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, &f->old, CAP_NONE), -EXDEV);
	KUNIT_ASSERT_EQ(test, file->f_op->release(NULL, file), 0);
	KUNIT_ASSERT_EQ(test, open_private(f, file, &receipt_fops), 0);
	KUNIT_ASSERT_EQ(test, store(file, "keep"), 4);
	file->f_mode &= ~FMODE_READ;
	KUNIT_EXPECT_EQ(test, receipt_capture(file, &f->old, CAP_NONE), -EBADF);
	file->f_mode |= FMODE_READ;
	WRITE_ONCE(f->dev->revoked, true);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, &f->old, CAP_NONE), -ENODEV);
	KUNIT_EXPECT_NULL(test, f->old.page);
	KUNIT_EXPECT_EQ(test, f->old.allocated, 0U);
}

static void capture_rollback(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct file *file = &f->first;
	struct capture *c = &f->old;

	KUNIT_ASSERT_EQ(test, open_private(f, file, &receipt_fops), 0);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, c, CAP_NONE), -ENODATA);
	KUNIT_ASSERT_EQ(test, store(file, "toolong"), 7);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, c, CAP_NONE), -EMSGSIZE);
	KUNIT_EXPECT_NULL(test, c->page);
	KUNIT_EXPECT_EQ(test, c->puts, 2U);
	check_read(test, file, "toolong");
	KUNIT_ASSERT_EQ(test, store(file, "ok"), 2);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, c, CAP_ALLOC), -ENOMEM);
	KUNIT_EXPECT_EQ(test, c->allocated, 2U);
	KUNIT_EXPECT_EQ(test, receipt_capture(file, c, CAP_COPIED), -ECANCELED);
	KUNIT_EXPECT_NULL(test, c->page);
	KUNIT_EXPECT_EQ(test, c->len, 0U);
	KUNIT_EXPECT_EQ(test, c->published, 0U);
	KUNIT_EXPECT_EQ(test, c->allocated, 3U);
	KUNIT_EXPECT_EQ(test, c->puts, c->allocated);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 2U);
	check_read(test, file, "ok");
	KUNIT_ASSERT_EQ(test, receipt_capture(file, c, CAP_NONE), 0);
	check_capture(test, c, "ok");
	drop_capture(c);
	KUNIT_EXPECT_EQ(test, c->published, 1U);
	KUNIT_EXPECT_EQ(test, c->puts, 4U);
	KUNIT_EXPECT_EQ(test, c->puts, c->allocated);
}

static void capture_wire(struct kunit *test)
{
	struct bk_file_grant g = { .action = BK_FILE_SNAPSHOT };
	struct bk_call call = { .entry = BK_FILE_ENTRY, .bus = BK_FILE_BUS,
				.channel = BK_FILE_SNAPSHOT };
	struct bk_request req = { .op = 0xf7, .role = BK_ROLE_FILE, .resume = 1 };
	u16 limit = 99;

	KUNIT_EXPECT_EQ(test, transient_grant(BK_FILE_SNAPSHOT, &limit), -EACCES);
	KUNIT_EXPECT_EQ(test, limit, 99);
	KUNIT_EXPECT_EQ(test, receipt_grant(BK_FILE_SNAPSHOT, &limit), 0);
	KUNIT_EXPECT_EQ(test, limit, 6);
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &call, &req), -ERANGE);
	req.arg = BK_FILE_MAX + 1;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &call, &req), -ERANGE);
	req.arg = BK_FILE_MAX;
	req.saved = 1;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &call, &req), -EPROTO);
	req.saved = 0;
	req.op = BK_FILE_BASE + BK_FILE_READ;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &call, &req), -EPROTO);
	req.op = 0xf7;
	call.channel = BK_FILE_READ;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &call, &req), -EPROTO);
	call.channel = BK_FILE_SNAPSHOT;
	KUNIT_EXPECT_EQ(test, g.arg, 0);
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &call, &req), 0);
	bk_resume(&call, &req, 0);
	KUNIT_EXPECT_EQ(test, bk_receipt_step_v1(bk_event(&call), call.reply), 1ULL << 56);
	KUNIT_EXPECT_EQ(test, bk_receipt_step_v1(bk_event(&call), call.reply | 1), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_receipt_step_v1(bk_event(&call), call.reply ^ BIT_ULL(48)), 0ULL);
}

static void check_no_commit(struct kunit *test, const struct fixture *f)
{
	const struct bk_file *s = f->first.private_data;

	/* Serialized fixture, no other submitter. Check the entire record
	 * independently of the policy's denied or deliberately short read.
	 */
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->length, 6U);
	KUNIT_EXPECT_MEMEQ(test, s->bytes, "before", 6);
	KUNIT_EXPECT_EQ(test, f->first.f_pos, 2);
	KUNIT_EXPECT_NULL(test, f->old.page);
	KUNIT_EXPECT_EQ(test, f->old.len, 0U);
	KUNIT_EXPECT_EQ(test, f->old.published, 0U);
	KUNIT_EXPECT_EQ(test, f->old.allocated, f->old.puts);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 2U);
}

static void capture_read_gate(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct file *file = &f->first;
	u16 limit = 0;

	KUNIT_ASSERT_EQ(test, open_private(f, file, &sealed_code_fops), 0);
	KUNIT_ASSERT_EQ(test, store(file, "before"), 6);
	file->f_pos = 2;
	/* Establish independent permission outside the measured capture. */
	f->calls = 0;
	KUNIT_ASSERT_EQ(test, sealed_code_grant(BK_FILE_SNAPSHOT, &limit), 0);
	KUNIT_EXPECT_EQ(test, limit, 6);
	KUNIT_EXPECT_EQ(test, f->calls, 2U);
	check_grant(test, 0, BK_FILE_SNAPSHOT, 6);
	f->calls = 0;
	KUNIT_EXPECT_EQ(test, sealed_code_capture(file, &f->old, CAP_NONE), -EACCES);
	KUNIT_EXPECT_EQ(test, f->calls, 1U);
	KUNIT_EXPECT_EQ(test, f->observed[0].event, 0x0191910200000000ULL);
	KUNIT_EXPECT_EQ(test, f->observed[0].reply, 0ULL);
	KUNIT_EXPECT_EQ(test, f->observed[0].word, (2ULL << 56) | EACCES);
	KUNIT_EXPECT_EQ(test, f->old.allocated, 0U);
	check_no_commit(test, f);
}

static void capture_read_limit(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct file *file = &f->first;

	KUNIT_ASSERT_EQ(test, open_private(f, file, &short_view_fops), 0);
	KUNIT_ASSERT_EQ(test, store(file, "before"), 6);
	check_read(test, file, "befo");
	file->f_pos = 2;
	f->calls = 0;
	KUNIT_EXPECT_EQ(test, short_view_capture(file, &f->old, CAP_NONE), -EMSGSIZE);
	KUNIT_EXPECT_EQ(test, f->calls, 4U);
	check_grant(test, 0, BK_FILE_READ, 4);
	check_grant(test, 2, BK_FILE_SNAPSHOT, 6);
	KUNIT_EXPECT_EQ(test, f->old.puts, 1U);
	check_no_commit(test, f);

	KUNIT_ASSERT_EQ(test, store(file, "four"), 4);
	f->calls = 0;
	KUNIT_ASSERT_EQ(test, short_view_capture(file, &f->old, CAP_NONE), 0);
	KUNIT_EXPECT_EQ(test, f->calls, 4U);
	check_grant(test, 0, BK_FILE_READ, 4);
	check_grant(test, 2, BK_FILE_SNAPSHOT, 6);
	check_capture(test, &f->old, "four");
	drop_capture(&f->old);
	KUNIT_EXPECT_EQ(test, f->old.puts, 2U);
}

static struct kunit_case capture_cases[] = {
	KUNIT_CASE(capture_lifetime),
	KUNIT_CASE(capture_denied),
	KUNIT_CASE(capture_rollback),
	KUNIT_CASE(capture_wire),
	KUNIT_CASE(capture_read_gate),
	KUNIT_CASE(capture_read_limit),
	{}
};

static struct kunit_suite capture_suite = {
	.name = "blood-file-snapshot",
	.init = capture_init,
	.test_cases = capture_cases,
};
kunit_test_suite(capture_suite);
MODULE_LICENSE("GPL");
