/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_SPANPOOL_H
#define _LINUX_BLOOD_SPANPOOL_H

#include <linux/types.h>

#ifdef CONFIG_SAMPLE_BLOOD_SPANPOOL_KUNIT_TEST
/* Built-in sample only. The provider retains its cache for the whole boot. */
bool bk_spanpool_ready(void);
#endif
#endif
