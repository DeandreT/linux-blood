// SPDX-License-Identifier: GPL-2.0-only
#define BK_CONTROL_POLICY bk_debug_step_v1
#define BK_CONTROL_TEST
#include <linux/blood/debugfs.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <kunit/test.h>

#if IS_ENABLED(CONFIG_DEBUG_FS)
#include "../control_test.h"

struct debug_fixture {
	struct control_files io;
	struct bk_debug_dir *owned;
	struct platform_driver driver;
	struct platform_device *pdev;
	bool registered;
	bool added;
};

static void debug_remove_work(struct work_struct *work)
{
	struct control_files *io = container_of(work, struct control_files, remove);
	struct debug_fixture *f = container_of(io, struct debug_fixture, io);

	bk_debug_destroy(f->owned);
	f->owned = NULL;
	complete(&io->removed);
}

static int debug_init(struct kunit *test)
{
	struct debug_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	test->priv = f;
	if (!f)
		return -ENOMEM;
	control_files_init(&f->io, debug_remove_work);
	if (!debugfs_initialized())
		kunit_skip(test, "debugfs disabled at boot");
	return 0;
}

static void debug_exit(struct kunit *test)
{
	struct debug_fixture *f = test->priv;

	if (!f)
		return;
	control_files_exit(&f->io);
	bk_debug_destroy(f->owned);
	if (f->added)
		platform_device_unregister(f->pdev);
	else if (f->pdev)
		platform_device_put(f->pdev);
	if (f->registered)
		platform_driver_unregister(&f->driver);
}

static int debug_probe(struct platform_device *pdev)
{
	struct platform_driver *drv = to_platform_driver(pdev->dev.driver);
	struct debug_fixture *f = container_of(drv, struct debug_fixture, driver);
	struct bk_debug_dir *scope;
	int ret;

	if (pdev != f->pdev || pdev->num_resources || dev_fwnode(&pdev->dev) ||
	    device_has_driver_override(&pdev->dev))
		return -ENODEV;
	ret = bk_debug_device(&pdev->dev, "bk_test_counter", &scope);
	if (!ret)
		platform_set_drvdata(pdev, scope);
	return ret;
}

static void debug_device_test(struct kunit *test)
{
	struct debug_fixture *f = test->priv;
	struct bk_debug_dir *scope;
	struct file *file;
	loff_t pos = 0;
	char buf[8];

	f->pdev = platform_device_alloc("bk-debug-test", PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, f->pdev);
	f->driver.driver.name = "bk-debug-test";
	f->driver.driver.probe_type = PROBE_FORCE_SYNCHRONOUS;
	f->driver.probe = debug_probe;
	KUNIT_ASSERT_EQ(test, platform_driver_register(&f->driver), 0);
	f->registered = true;
	KUNIT_ASSERT_EQ(test, platform_device_add(f->pdev), 0);
	f->added = true;
	KUNIT_ASSERT_PTR_EQ(test, f->pdev->dev.driver, &f->driver.driver);
	scope = platform_get_drvdata(f->pdev);
	KUNIT_ASSERT_NOT_NULL(test, scope);
	KUNIT_ASSERT_EQ(test, control_open(&f->io, scope->dir, 0, "counter", O_RDWR), 0);
	file = f->io.files[0];
	control_expect(test, file, "0\n");
	KUNIT_EXPECT_EQ(test, control_write(file, "4095\n", 5), 5);
	KUNIT_EXPECT_EQ(test, control_write(file, "4096", 4), -ERANGE);
	KUNIT_EXPECT_EQ(test, control_write(file, "12\0003", 4), -EINVAL);
	KUNIT_EXPECT_EQ(test, control_write(file, "-1", 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, control_write(file, "65536", 5), -ERANGE);
	KUNIT_EXPECT_EQ(test, control_write(file, "1234567", 7), -EINVAL);
	control_expect(test, file, "4095\n");
	platform_device_unregister(f->pdev);
	f->pdev = NULL;
	f->added = false;
	KUNIT_EXPECT_EQ(test, kernel_read(file, buf, sizeof(buf), &pos), -EIO);
	KUNIT_EXPECT_EQ(test, control_write(file, "1", 1), -EIO);
}

static void debug_owned_test(struct kunit *test)
{
	struct debug_fixture *f = test->priv;
	struct control_files *io = &f->io;
	struct dentry *dir;
	const u8 word[] = { 0x23, 0x01 };
	u8 data[2];
	loff_t pos = 0;

	f->owned = bk_debug_owned("bk_test_owned");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f->owned);
	dir = f->owned->dir;
	KUNIT_ASSERT_EQ(test, control_open(io, dir, 0, "counter", O_RDWR), 0);
	KUNIT_ASSERT_EQ(test, control_open(io, dir, 1, "counter_le", O_RDWR), 0);
	KUNIT_ASSERT_EQ(test, control_open(io, dir, 2, "summary", O_RDONLY), 0);
	control_expect(test, io->files[0], "7\n");
	KUNIT_EXPECT_EQ(test, control_write(io->files[1], word, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, control_write(io->files[1], "\0\x10", 2), -ERANGE);
	KUNIT_EXPECT_EQ(test, control_write(io->files[1], word, 2), 2);
	control_expect(test, io->files[0], "291\n");
	control_expect(test, io->files[2], "counter=291\nremaining=3804\n");
	KUNIT_EXPECT_EQ(test, kernel_read(io->files[1], data, 1, &pos), -EINVAL);
	KUNIT_ASSERT_EQ(test, kernel_read(io->files[1], data, 2, &pos), 2);
	KUNIT_EXPECT_MEMEQ(test, data, word, 2);
	KUNIT_EXPECT_EQ(test, kernel_read(io->files[1], data, 2, &pos), 0);
	bk_debug_destroy(f->owned);
	f->owned = NULL;
	KUNIT_EXPECT_EQ(test, kernel_read(io->files[2], data, 2, &pos), -EIO);
}

/* Ordinary return unwinds the directory even when opening or writing fails. */
static int debug_scope(struct control_files *io)
{
	struct bk_debug_dir *scope __free(bk_debug_owned) = bk_debug_owned("bk_test_scope");
	int ret;

	if (IS_ERR(scope))
		return PTR_ERR(scope);
	ret = control_open(io, scope->dir, 0, "counter", O_RDWR);
	if (ret)
		return ret;
	return control_write(io->files[0], "42", 2);
}

static void debug_scope_test(struct kunit *test)
{
	struct debug_fixture *f = test->priv;
	char buf[8];
	loff_t pos = 0;

	KUNIT_ASSERT_EQ(test, debug_scope(&f->io), 2);
	KUNIT_EXPECT_EQ(test, kernel_read(f->io.files[0], buf, sizeof(buf), &pos), -EIO);
	f->owned = bk_debug_owned("bk_test_scope");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f->owned);
	KUNIT_EXPECT_EQ(test, control_write(f->io.files[0], "1", 1), -EIO);
	KUNIT_EXPECT_EQ(test, bk_control_apply(&f->owned->counter, BK_TEXT_READ, 0), 7);
}

static void debug_drain_test(struct kunit *test)
{
	struct debug_fixture *f = test->priv;

	f->owned = bk_debug_owned("bk_test_drain");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f->owned);
	KUNIT_ASSERT_EQ(test, control_open(&f->io, f->owned->dir, 0, "counter", O_RDWR), 0);
	control_race(test, &f->io, &f->owned->counter);
	KUNIT_EXPECT_EQ(test, control_write(f->io.files[0], "5", 1), -EIO);
}

static void debug_partial_test(struct kunit *test)
{
	struct debug_fixture *f = test->priv;

	f->owned = kzalloc(sizeof(*f->owned), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->owned);
	f->owned->fail_file = 2;
	KUNIT_ASSERT_EQ(test, bk_debug_publish(f->owned, "bk_test_partial", true), -ENOMEM);
	KUNIT_EXPECT_NULL(test, f->owned->dir);
	KUNIT_EXPECT_EQ(test, bk_control_apply(&f->owned->counter, BK_TEXT_READ, 0), -ENODEV);
	bk_debug_destroy(f->owned);
	f->owned = bk_debug_owned("bk_test_partial");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f->owned);
}

static void debug_edges_test(struct kunit *test)
{
	struct bk_control c = {};
	struct bk_transaction tx = { .control = &c, .channel = BK_TEXT_READ };
	struct bk_call call = {
		.bus = BK_CONTROL_ID, .entry = BK_CONTROL_ID, .channel = BK_TEXT_READ,
	};
	struct bk_request req = {
		.op = BK_CONTROL_BASE + BK_TEXT_INPUT, .role = BK_CONTROL_ROLE, .resume = 1,
	};

	KUNIT_ASSERT_EQ(test, bk_control_init(&c, 0), 0);
	KUNIT_EXPECT_EQ(test, bk_control_apply(&c, BK_ATTR_INPUT, 22), -EPROTO);
	scoped_guard(mutex, &c.lock) {
		KUNIT_EXPECT_EQ(test, bk_control_dispatch(&tx, &call, &req), -EPROTO);
		req.op = BK_CONTROL_BASE + BK_TEXT_READ;
		req.arg = 1;
		KUNIT_EXPECT_EQ(test, bk_control_dispatch(&tx, &call, &req), -EPROTO);
	}
	bk_control_close(&c);
	KUNIT_EXPECT_EQ(test, bk_control_apply(&c, BK_DEBUG_OPEN, 0), -ENODEV);
}
#else
static void debug_disabled_test(struct kunit *test)
{
	struct bk_debug_dir *scope = bk_debug_owned("bk_test_disabled");

	KUNIT_EXPECT_FALSE(test, debugfs_initialized());
	KUNIT_EXPECT_PTR_EQ(test, scope, ERR_PTR(-ENODEV));
	bk_debug_destroy(scope);
}
#endif

static struct kunit_case debug_cases[] = {
#if IS_ENABLED(CONFIG_DEBUG_FS)
	KUNIT_CASE(debug_device_test),
	KUNIT_CASE(debug_owned_test),
	KUNIT_CASE(debug_scope_test),
	KUNIT_CASE(debug_partial_test),
	KUNIT_CASE(debug_drain_test),
	KUNIT_CASE(debug_edges_test),
#else
	KUNIT_CASE(debug_disabled_test),
#endif
	{}
};

static struct kunit_suite debug_suite = {
	.name = "blood-control-debugfs",
#if IS_ENABLED(CONFIG_DEBUG_FS)
	.init = debug_init,
	.exit = debug_exit,
#endif
	.test_cases = debug_cases,
};
kunit_test_suite(debug_suite);
MODULE_LICENSE("GPL");
