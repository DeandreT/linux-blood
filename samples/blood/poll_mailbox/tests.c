// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/mailbox.h>
#include <linux/blood/tcg_guest.h>
#include <linux/file.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>

BK_DEFINE_MAILBOX(inbox, bk_mail_ready);

#ifdef CONFIG_SAMPLE_BLOOD_MAIL_PROMOTE_KUNIT_TEST
#include "promote.h"
#endif

/* One serial owner, a private file reference and a persistent listener.
 * The listener never retains a pointer to the shorter-lived queue.
 */
struct mail_fixture {
	struct bk_mailbox box;
	struct file *file;
	poll_table table;
	wait_queue_entry_t entry;
	unsigned int registrations, wakes, frees;
	__poll_t key, free_key;
	bool inject;
	int injected;
};

/* Runs under the waitqueue lock. No allocation, Blood or KUnit calls. */
static int mail_wake(wait_queue_entry_t *entry, unsigned int mode, int flags, void *key)
{
	struct mail_fixture *f = container_of(entry, struct mail_fixture, entry);
	__poll_t mask = key_to_poll(key);

	if (mask & POLLFREE) {
		f->free_key = mask;
		f->frees++;
		list_del_init(&entry->entry);
	} else {
		f->key = mask;
		f->wakes++;
	}
	return 1;
}

static void mail_register(struct file *file, wait_queue_head_t *head, poll_table *pt)
{
	struct mail_fixture *f = container_of(pt, struct mail_fixture, table);

	lockdep_assert_held(&f->box.lock);
	f->registrations++;
	if (file != f->file || !list_empty(&f->entry.entry))
		return;
	add_wait_queue(head, &f->entry);
	/* add_wait_queue has dropped the spinlock. Make a pre-registration
	 * snapshot observable as an incorrect empty result in the same poll.
	 */
	if (f->inject)
		f->injected = inbox_put_locked(&f->box, 0xa5000012U);
}

static void mail_close(struct mail_fixture *f)
{
	struct file *file = f->file;

	f->file = NULL;
	if (file)
		__fput_sync(file);
}

static void mail_cleanup(void *data)
{
	struct mail_fixture *f = data;

	mail_close(f);
	/* Also handles abort between allocating the slot and acquiring a file. */
	bk_mail_revoke(&f->box);
}

static int mail_init(struct kunit *test)
{
	struct mail_fixture *f;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	mutex_init(&f->box.lock);
	init_poll_funcptr(&f->table, mail_register);
	init_waitqueue_func_entry(&f->entry, mail_wake);
	INIT_LIST_HEAD(&f->entry.entry);
	test->priv = f;
	return kunit_add_action_or_reset(test, mail_cleanup, f);
}

static int mail_open(struct mail_fixture *f)
{
	struct file *file;
	int ret = bk_mail_prepare(&f->box);

	if (ret)
		return ret;
	file = anon_inode_getfile("[blood-mail]", &inbox_fops, &f->box, O_RDONLY);
	if (IS_ERR(file))
		return PTR_ERR(file);
	f->file = file;
	return 0;
}

static void expect_closed(struct kunit *test, unsigned int files, unsigned int slots)
{
	struct mail_fixture *f = test->priv;

	kunit_release_action(test, mail_cleanup, f);
	KUNIT_EXPECT_NULL(test, f->file);
	KUNIT_EXPECT_NULL(test, f->box.slot);
	KUNIT_EXPECT_TRUE(test, list_empty(&f->entry.entry));
	KUNIT_EXPECT_EQ(test, f->box.released, files);
	KUNIT_EXPECT_EQ(test, f->box.reclaimed, slots);
}

static void mail_round_trip(struct kunit *test)
{
	struct mail_fixture *f = test->priv;
	u32 word = 99;

	KUNIT_ASSERT_EQ(test, mail_open(f), 0);
	KUNIT_ASSERT_EQ(test, vfs_poll(f->file, &f->table), 0);
	KUNIT_ASSERT_EQ(test, f->registrations, 1U);
	KUNIT_ASSERT_FALSE(test, list_empty(&f->entry.entry));
	KUNIT_EXPECT_EQ(test, bk_mail_take(&f->box, &word), -EAGAIN);
	KUNIT_EXPECT_EQ(test, word, 99U);
	KUNIT_ASSERT_EQ(test, inbox_put(&f->box, 0), 0);
	KUNIT_EXPECT_EQ(test, inbox_put(&f->box, 42), -ENOSPC);
	KUNIT_EXPECT_EQ(test, f->wakes, 1U);
	KUNIT_EXPECT_EQ(test, f->key, EPOLLIN | EPOLLRDNORM);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, NULL), f->key);
	KUNIT_ASSERT_EQ(test, bk_mail_take(&f->box, &word), 0);
	KUNIT_EXPECT_EQ(test, word, 0U);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, NULL), 0);
	KUNIT_ASSERT_FALSE(test, list_empty(&f->entry.entry));
	bk_mail_revoke(&f->box);
	KUNIT_EXPECT_EQ(test, f->free_key, EPOLLHUP | POLLFREE);
	KUNIT_EXPECT_TRUE(test, list_empty(&f->entry.entry));
	KUNIT_EXPECT_EQ(test, f->box.reclaimed, 1U);
	KUNIT_EXPECT_EQ(test, f->box.released, 0U);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, &f->table), EPOLLHUP);
	KUNIT_EXPECT_EQ(test, f->registrations, 1U);
	KUNIT_EXPECT_EQ(test, inbox_put(&f->box, 17), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_mail_take(&f->box, &word), -ENODEV);
	bk_mail_revoke(&f->box);
	expect_closed(test, 1, 1);
	KUNIT_EXPECT_EQ(test, f->frees, 1U);
	KUNIT_EXPECT_EQ(test, f->wakes, 1U);
}

static void mail_during_registration(struct kunit *test)
{
	struct mail_fixture *f = test->priv;
	__poll_t alert = EPOLLIN | EPOLLRDNORM | EPOLLPRI;
	u32 word;

	KUNIT_ASSERT_EQ(test, mail_open(f), 0);
	f->inject = true;
	KUNIT_ASSERT_EQ(test, vfs_poll(f->file, &f->table), alert);
	KUNIT_EXPECT_EQ(test, f->registrations, 1U);
	KUNIT_EXPECT_EQ(test, f->injected, 0);
	KUNIT_EXPECT_EQ(test, f->wakes, 1U);
	KUNIT_EXPECT_EQ(test, f->key, alert);
	KUNIT_ASSERT_EQ(test, bk_mail_take(&f->box, &word), 0);
	KUNIT_EXPECT_EQ(test, word, 0xa5000012U);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, NULL), 0);
	/* Ordinary last put, with a listener and no prior explicit revoke. */
	mail_close(f);
	KUNIT_EXPECT_EQ(test, f->frees, 1U);
	KUNIT_EXPECT_EQ(test, f->free_key, EPOLLHUP | POLLFREE);
	KUNIT_EXPECT_EQ(test, f->box.reclaimed, 1U);
	expect_closed(test, 1, 1);
}

static void mail_cleanup_attached(struct kunit *test)
{
	struct mail_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, mail_open(f), 0);
	KUNIT_ASSERT_EQ(test, inbox_put(&f->box, 7), 0);
	KUNIT_ASSERT_EQ(test, vfs_poll(f->file, &f->table), EPOLLIN | EPOLLRDNORM);
	KUNIT_ASSERT_FALSE(test, list_empty(&f->entry.entry));
	KUNIT_EXPECT_EQ(test, f->wakes, 0U);
	/* Stop here as on early case exit; teardown owns all live resources. */
	expect_closed(test, 1, 1);
	KUNIT_EXPECT_EQ(test, f->frees, 1U);
}

static void mail_before_file(struct kunit *test)
{
	struct mail_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, bk_mail_prepare(&f->box), 0);
	expect_closed(test, 0, 1);
	KUNIT_EXPECT_EQ(test, f->registrations + f->wakes + f->frees, 0U);
}

static void mail_policy_bounds(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, bk_mail_ready(0, 0), 0U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(1, 0xa4ffffffU), 1U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(1, 0xa5000000U), 2U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(1, 0xa5ffffffU), 2U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(1, 0xa6000000U), 1U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(2, 0), 3U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(2, 1), 4U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(0, 1), 4U);
	KUNIT_EXPECT_EQ(test, bk_mail_ready(U32_MAX, 0), 4U);
	KUNIT_EXPECT_EQ(test, bk_mail_decode(BK_MAIL_EMPTY, 1), EPOLLERR);
	KUNIT_EXPECT_EQ(test, bk_mail_decode(BK_MAIL_GONE, 2), EPOLLERR);
	KUNIT_EXPECT_EQ(test, bk_mail_decode(BK_MAIL_FULL, U32_MAX), EPOLLERR);
	expect_closed(test, 0, 0);
}

#ifdef CONFIG_SAMPLE_BLOOD_MAIL_PROMOTE_KUNIT_TEST
static void mail_promote_alert(struct kunit *test)
{
	struct mail_fixture *f = test->priv;
	__poll_t alert = EPOLLIN | EPOLLRDNORM | EPOLLPRI;
	u32 old = 99, word = 0;

	KUNIT_ASSERT_EQ(test, mail_open(f), 0);
	KUNIT_ASSERT_EQ(test, vfs_poll(f->file, &f->table), 0);
	KUNIT_EXPECT_EQ(test, inbox_promote(&f->box, 0xa5000012U, &old), -EAGAIN);
	KUNIT_EXPECT_EQ(test, old, 99U);
	KUNIT_EXPECT_EQ(test, f->wakes, 0U);
	KUNIT_ASSERT_EQ(test, inbox_put(&f->box, 0x01abcdefU), 0);
	KUNIT_EXPECT_EQ(test, inbox_put(&f->box, 0xa5000012U), -ENOSPC);
	KUNIT_EXPECT_EQ(test, f->wakes, 1U);
	KUNIT_EXPECT_EQ(test, f->key, EPOLLIN | EPOLLRDNORM);
	KUNIT_ASSERT_EQ(test, inbox_promote(&f->box, 0xa5000012U, &old), 0);
	KUNIT_EXPECT_EQ(test, old, 0x01abcdefU);
	KUNIT_EXPECT_EQ(test, f->wakes, 2U);
	KUNIT_EXPECT_EQ(test, f->key, alert);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, NULL), alert);
	KUNIT_EXPECT_EQ(test, inbox_promote(&f->box, 0x01000000U, &old), -ENOSPC);
	KUNIT_EXPECT_EQ(test, old, 0x01abcdefU);
	KUNIT_EXPECT_EQ(test, f->wakes, 2U);
	KUNIT_ASSERT_EQ(test, bk_mail_take(&f->box, &word), 0);
	KUNIT_EXPECT_EQ(test, word, 0xa5000012U);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, NULL), 0);
	expect_closed(test, 1, 1);
}

static void mail_retain_ack(struct kunit *test)
{
	struct mail_fixture *f = test->priv;
	u32 old = 99, word = 0;

	KUNIT_ASSERT_EQ(test, mail_open(f), 0);
	KUNIT_ASSERT_EQ(test, vfs_poll(f->file, &f->table), 0);
	KUNIT_ASSERT_EQ(test, inbox_put(&f->box, 0x02abcdefU), 0);
	KUNIT_EXPECT_EQ(test, inbox_promote(&f->box, 0xa5000012U, &old), -ENOSPC);
	KUNIT_EXPECT_EQ(test, old, 99U);
	KUNIT_EXPECT_EQ(test, f->wakes, 1U);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, NULL), EPOLLIN | EPOLLRDNORM);
	KUNIT_ASSERT_EQ(test, bk_mail_take(&f->box, &word), 0);
	KUNIT_EXPECT_EQ(test, word, 0x02abcdefU);
	expect_closed(test, 1, 1);
}

static void mail_invalid_decision(struct kunit *test)
{
	struct mail_fixture *f = test->priv;
	u32 old = 99, word = 0;
	int invalid, ordinary;

	KUNIT_ASSERT_EQ(test, mail_open(f), 0);
	KUNIT_ASSERT_EQ(test, vfs_poll(f->file, &f->table), 0);
	KUNIT_ASSERT_EQ(test, inbox_put(&f->box, 0x01000007U), 0);
	/* Exercise the publication boundary without replacing the export. */
	scoped_guard(mutex, &f->box.lock) {
		invalid = mail_commit_locked(&f->box, 0xa5000012U, 2, &old);
		ordinary = mail_commit_locked(&f->box, 0x01000008U, 1, &old);
	}
	KUNIT_EXPECT_EQ(test, invalid, -EPROTO);
	KUNIT_EXPECT_EQ(test, ordinary, -EPROTO);
	KUNIT_EXPECT_EQ(test, old, 99U);
	KUNIT_EXPECT_EQ(test, f->wakes, 1U);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, NULL), EPOLLIN | EPOLLRDNORM);
	KUNIT_ASSERT_EQ(test, bk_mail_take(&f->box, &word), 0);
	KUNIT_EXPECT_EQ(test, word, 0x01000007U);
	expect_closed(test, 1, 1);
}

static void mail_revoke_pending(struct kunit *test)
{
	struct mail_fixture *f = test->priv;
	u32 old = 99;

	KUNIT_ASSERT_EQ(test, mail_open(f), 0);
	KUNIT_ASSERT_EQ(test, vfs_poll(f->file, &f->table), 0);
	KUNIT_ASSERT_EQ(test, inbox_put(&f->box, 0x01000007U), 0);
	KUNIT_ASSERT_EQ(test, inbox_promote(&f->box, 0xa5000012U, &old), 0);
	bk_mail_revoke(&f->box);
	KUNIT_EXPECT_EQ(test, f->free_key, EPOLLHUP | POLLFREE);
	KUNIT_EXPECT_TRUE(test, list_empty(&f->entry.entry));
	KUNIT_EXPECT_EQ(test, f->box.reclaimed, 1U);
	KUNIT_EXPECT_EQ(test, f->box.released, 0U);
	KUNIT_EXPECT_EQ(test, vfs_poll(f->file, &f->table), EPOLLHUP);
	KUNIT_EXPECT_EQ(test, f->registrations, 1U);
	KUNIT_EXPECT_EQ(test, inbox_promote(&f->box, 1, &old), -ENODEV);
	KUNIT_EXPECT_EQ(test, inbox_put(&f->box, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_mail_take(&f->box, &old), -ENODEV);
	KUNIT_EXPECT_EQ(test, old, 0x01000007U);
	expect_closed(test, 1, 1);
	KUNIT_EXPECT_EQ(test, f->wakes, 2U);
	KUNIT_EXPECT_EQ(test, f->frees, 1U);
}
#endif

static struct kunit_case mail_cases[] = {
	KUNIT_CASE(mail_round_trip),
	KUNIT_CASE(mail_during_registration),
	KUNIT_CASE(mail_cleanup_attached),
	KUNIT_CASE(mail_before_file),
	KUNIT_CASE(mail_policy_bounds),
#ifdef CONFIG_SAMPLE_BLOOD_MAIL_PROMOTE_KUNIT_TEST
	KUNIT_CASE(mail_promote_alert),
	KUNIT_CASE(mail_retain_ack),
	KUNIT_CASE(mail_invalid_decision),
	KUNIT_CASE(mail_revoke_pending),
#endif
	{}
};

static struct kunit_suite mail_suite = {
	.name = "blood-poll-mailbox",
	.init = mail_init,
	.test_cases = mail_cases,
};
kunit_test_suite(mail_suite);
MODULE_LICENSE("GPL");
