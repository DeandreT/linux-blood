// SPDX-License-Identifier: GPL-2.0-only
#define BK_CONTROL_POLICY bk_config_step_v1
#define BK_CONTROL_TEST
#include <linux/blood/configfs.h>
#include "../control_test.h"

struct config_fixture {
	struct control_files io;
	struct bk_config_root root;
	struct config_item *held;
};

static void config_remove_work(struct work_struct *work)
{
	struct control_files *io = container_of(work, struct control_files, remove);
	struct config_fixture *f = container_of(io, struct config_fixture, io);

	bk_config_unregister(&f->root);
	complete(&io->removed);
}

static int config_init(struct kunit *test)
{
	struct config_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	test->priv = f;
	if (!f)
		return -ENOMEM;
	control_files_init(&f->io, config_remove_work);
	return bk_config_register(&f->root, "bk_period_test");
}

static void config_exit(struct kunit *test)
{
	struct config_fixture *f = test->priv;

	if (!f)
		return;
	control_files_exit(&f->io);
	bk_config_unregister(&f->root);
	config_item_put(f->held);
}

static void config_groups_test(struct kunit *test)
{
	struct config_fixture *f = test->priv;
	struct bk_config_root *root = &f->root;
	struct config_group *parent = &root->subsys.su_group;
	struct config_group *fast, *slow;
	char page[8];

	KUNIT_ASSERT_EQ(test, bk_config_add(root, 0), 0);
	KUNIT_ASSERT_EQ(test, bk_config_add(root, 1), 0);
	fast = root->children[0];
	slow = root->children[1];
	scoped_guard(mutex, &root->subsys.su_mutex) {
		f->held = config_group_find_item(parent, "fast");
	}
	KUNIT_ASSERT_PTR_EQ(test, f->held, &fast->cg_item);
	KUNIT_ASSERT_EQ(test, control_open(&f->io, fast->cg_item.ci_dentry, 0,
					   "fast_ms", O_RDWR), 0);
	KUNIT_ASSERT_EQ(test, control_open(&f->io, slow->cg_item.ci_dentry, 1,
					   "slow_ms", O_RDWR), 0);
	control_expect(test, f->io.files[0], "20\n");
	control_expect(test, f->io.files[1], "1000\n");
	KUNIT_EXPECT_EQ(test, control_write(f->io.files[0], "60000\n", 6), 6);
	control_expect(test, f->io.files[0], "60000\n");
	control_expect(test, f->io.files[1], "1000\n");
	bk_config_remove(root, 0);
	KUNIT_EXPECT_PTR_EQ(test, f->held->ci_parent, NULL);
	KUNIT_EXPECT_EQ(test, bk_period_show(f->held, page), -ENODEV);
	KUNIT_EXPECT_EQ(test, control_write(f->io.files[0], "44", 2), -ENOENT);
	KUNIT_ASSERT_EQ(test, bk_config_add(root, 0), 0);
	KUNIT_ASSERT_EQ(test, control_open(&f->io, root->children[0]->cg_item.ci_dentry,
					   2, "fast_ms", O_RDWR), 0);
	control_expect(test, f->io.files[2], "20\n");
	KUNIT_EXPECT_EQ(test, bk_period_store(f->held, "10", 2), -ENODEV);
}

static void config_store_test(struct kunit *test)
{
	struct config_fixture *f = test->priv;
	struct config_item *item;
	struct file *file;

	KUNIT_ASSERT_EQ(test, bk_config_add(&f->root, 1), 0);
	item = &f->root.children[1]->cg_item;
	KUNIT_ASSERT_EQ(test, control_open(&f->io, item->ci_dentry, 0, "slow_ms", O_RDWR), 0);
	file = f->io.files[0];
	KUNIT_EXPECT_EQ(test, control_write(file, "2", 1), 1);
	KUNIT_EXPECT_EQ(test, control_write(file, "3", 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, control_write(file, "0", 1), -ERANGE);
	KUNIT_EXPECT_EQ(test, control_write(file, "60002", 5), -ERANGE);
	KUNIT_EXPECT_EQ(test, control_write(file, "65536", 5), -ERANGE);
	KUNIT_EXPECT_EQ(test, control_write(file, "1234567", 7), -EINVAL);
	KUNIT_EXPECT_EQ(test, control_write(file, "24\0000", 4), -EINVAL);
	KUNIT_EXPECT_EQ(test, control_write(file, "24\n\n", 4), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_period_store(item, "", 0), -EINVAL);
	control_expect(test, file, "2\n");
}

static void config_partial_test(struct kunit *test)
{
	struct config_fixture *f = test->priv;
	struct bk_config_root *root = &f->root;
	struct config_group *parent = &root->subsys.su_group;
	struct config_group *denied;

	KUNIT_ASSERT_EQ(test, bk_config_add(root, 0), 0);
	root->fail_publish = true;
	KUNIT_EXPECT_EQ(test, bk_config_add(root, 1), -ENOMEM);
	root->fail_publish = false;
	KUNIT_EXPECT_NULL(test, root->children[1]);
	KUNIT_EXPECT_EQ(test, root->releases, 1U);
	KUNIT_ASSERT_EQ(test, bk_config_add(root, 1), 0);
	bk_config_remove(root, 1);
	KUNIT_EXPECT_EQ(test, root->releases, 2U);
	KUNIT_EXPECT_EQ(test, bk_config_add(root, 0), -EEXIST);
	KUNIT_EXPECT_EQ(test, bk_config_add(root, 2), -EINVAL);
	mutex_lock(&root->subsys.su_mutex);
	denied = parent->cg_item.ci_type->ct_group_ops->make_group(parent, "slow");
	mutex_unlock(&root->subsys.su_mutex);
	if (!IS_ERR(denied))
		config_group_put(denied);
	KUNIT_EXPECT_PTR_EQ(test, denied, ERR_PTR(-EACCES));
	bk_config_unregister(root);
	KUNIT_EXPECT_NULL(test, root->children[0]);
	KUNIT_EXPECT_EQ(test, root->releases, 3U);
	KUNIT_EXPECT_FALSE(test, root->registered);
	KUNIT_EXPECT_EQ(test, bk_config_add(root, 1), -ENODEV);
}

static void config_attach_rollback_test(struct kunit *test)
{
	struct config_fixture *f = test->priv;
	struct bk_config_root *root = &f->root;
	struct config_group *parent = &root->subsys.su_group;
	struct config_item *item;

	KUNIT_ASSERT_EQ(test, bk_config_add(root, 0), 0);
	root->fail_attach = true;
	KUNIT_ASSERT_EQ(test, bk_config_add(root, 1), -EINVAL);
	root->fail_attach = false;
	KUNIT_EXPECT_NULL(test, root->children[1]);
	KUNIT_EXPECT_EQ(test, root->releases, 1U);
	scoped_guard(mutex, &root->subsys.su_mutex) {
		f->held = config_group_find_item(parent, "slow");
	}
	KUNIT_ASSERT_NULL(test, f->held);
	KUNIT_ASSERT_EQ(test, bk_config_add(root, 1), 0);
	item = &root->children[1]->cg_item;
	KUNIT_ASSERT_EQ(test, control_open(&f->io, item->ci_dentry, 0, "slow_ms", O_RDWR), 0);
	control_expect(test, f->io.files[0], "1000\n");
	item = &root->children[0]->cg_item;
	KUNIT_ASSERT_EQ(test, control_open(&f->io, item->ci_dentry, 1, "fast_ms", O_RDWR), 0);
	control_expect(test, f->io.files[1], "20\n");
	bk_config_unregister(root);
	KUNIT_EXPECT_EQ(test, root->releases, 3U);
}

static void config_drain_test(struct kunit *test)
{
	struct config_fixture *f = test->priv;
	struct config_item *item;
	char buf[8];
	loff_t pos = 0;

	KUNIT_ASSERT_EQ(test, bk_config_add(&f->root, 0), 0);
	item = &f->root.children[0]->cg_item;
	KUNIT_ASSERT_EQ(test, control_open(&f->io, item->ci_dentry, 0, "fast_ms", O_RDWR), 0);
	control_race(test, &f->io, &bk_config_from_item(item)->control);
	KUNIT_EXPECT_EQ(test, kernel_read(f->io.files[0], buf, sizeof(buf), &pos), -ENOENT);
	KUNIT_EXPECT_EQ(test, control_write(f->io.files[0], "22", 2), -ENOENT);
}

static struct kunit_case config_cases[] = {
	KUNIT_CASE(config_groups_test),
	KUNIT_CASE(config_store_test),
	KUNIT_CASE(config_partial_test),
	KUNIT_CASE(config_attach_rollback_test),
	KUNIT_CASE(config_drain_test),
	{}
};

static struct kunit_suite config_suite = {
	.name = "blood-control-configfs",
	.init = config_init,
	.exit = config_exit,
	.test_cases = config_cases,
};
kunit_test_suite(config_suite);
MODULE_LICENSE("GPL");
