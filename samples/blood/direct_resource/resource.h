/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SAMPLES_BLOOD_DIRECT_RESOURCE_H
#define _SAMPLES_BLOOD_DIRECT_RESOURCE_H

#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/types.h>

extern s64 bk_resource_policy_v2(u64 invocation) __attribute__((visibility("hidden")));
extern s64 bk_resource_size_v2(u64 invocation) __attribute__((visibility("hidden")));
extern s64 bk_resource_read32_v2(u64 invocation, u32 offset) __attribute__((visibility("hidden")));

#define BK_RESOURCE_SIZE	BIT(0)
#define BK_RESOURCE_READ	BIT(1)

struct platform_device;

/* Copied at registration. The provider can fail without accessing bytes. */
struct bk_resource_config {
	u8 bytes[8];
	u64 length;
	u32 rights;
	int size_error;
	int read_error;
	bool pause_read;
};

struct bk_resource_trace {
	u64 token;
	s64 raw;
	u32 observed;
	unsigned int calls;
	unsigned int sizes;
	unsigned int reads;
	unsigned int accesses;
	unsigned int revokes;
	bool timed_out;
};

/*
 * A caller's reference keeps the handle and observations alive across
 * unbind. Only an admitted invocation pins the managed provider data.
 * Observe trace after return or at the corresponding completion.
 */
struct bk_resource {
	struct kref refs;
	struct mutex use;
	const struct bk_resource_config *provider;
	bool closed;
	struct bk_resource_trace trace;
	struct completion reading;
	struct completion resume;
	struct completion closing;
	struct completion drained;
};

struct platform_device *bk_resource_create(const struct bk_resource_config *config);
struct bk_resource *bk_resource_get(struct platform_device *pdev);
void bk_resource_put(struct bk_resource *resource);
int bk_resource_invoke_v2(struct bk_resource *resource, u32 *output)
	__attribute__((visibility("hidden")));
int bk_resource_check_token(struct bk_resource *resource, u64 token);

#if IS_ENABLED(CONFIG_KUNIT)
struct bk_scope_checks {
	int premature;
	int stale;
	int nested;
	int bad_offset;
	s64 first_read;
	int duplicate;
	int exhausted;
};

int bk_resource_scope_checks(struct bk_resource *r, struct bk_resource *other,
			     struct bk_scope_checks *checks, u32 *output);
#endif

#endif /* _SAMPLES_BLOOD_DIRECT_RESOURCE_H */
