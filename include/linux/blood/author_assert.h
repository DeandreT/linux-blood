/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_AUTHOR_ASSERT_H
#define _LINUX_BLOOD_AUTHOR_ASSERT_H

#include <kunit/test.h>
#include <linux/blood/abi.h>

/* Only the generator supplies these immutable, built-in bindings. */
struct bka_script {
	const char *name;
	const char *labels[BK_MAX_STEPS - 1];
	u64 (*step)(u64 event, u64 reply);
	u8 count;
	bool indexed;
};

void bka_run(struct kunit *test, const struct bka_script *script);
#endif
