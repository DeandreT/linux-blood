/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_PAGES_H
#define _LINUX_BLOOD_PAGES_H

#include <asm/cpufeature.h>
#include <linux/blood/abi.h>
#include <linux/highmem.h>
#include <linux/mmap_lock.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/workqueue.h>

#define BK_PAGES_ID	0x97
#define BK_PAGES_ROLE	23
#define BK_PAGES_BASE	(256UL * PAGE_SIZE)
#define BK_PAGES_FLAGS	(VM_READ | VM_MAYREAD | VM_MIXEDMAP | VM_DONTCOPY | \
			 VM_DONTDUMP | VM_DONTEXPAND)

enum bk_pages_fault {
	BK_PAGES_OK,
	BK_PAGES_AFTER_FIRST,
	BK_PAGES_AFTER_MM,
};

/* Counts owned page references and mm users, excluding temporary pins. */
struct bk_pages_counts {
	unsigned int pages, page_puts, users, user_puts, injected;
};

/* One synchronous invocation. Never attach this mm or publish its pages. */
struct bk_pages {
	struct task_struct *owner;
	struct page *page[2];
	struct mm_struct *mm;
	u8 channel;
	u8 next;
	bool user;
	bool mapped;
	bool closed;
	enum bk_pages_fault fault;
	struct bk_pages_counts counts;
};

/* No fault can repopulate a zapped PTE. Both objects have static lifetime. */
static struct page *bk_pages_empty[] = { NULL };
static const struct vm_special_mapping bk_pages_spec = {
	.name = "[blood-private]",
	.pages = bk_pages_empty,
};

static inline bool bk_pages_valid(struct mm_struct *mm, struct vm_area_struct *vma)
{
	return vma && vma->vm_mm == mm && vma->vm_start == BK_PAGES_BASE &&
		vma->vm_end == BK_PAGES_BASE + PAGE_SIZE &&
		vma_is_special_mapping(vma, &bk_pages_spec) &&
		(vma->vm_flags & BK_PAGES_FLAGS) == BK_PAGES_FLAGS &&
		!(vma->vm_flags & (VM_WRITE | VM_EXEC | VM_MAYWRITE | VM_MAYEXEC |
				   VM_SHARED | VM_MAYSHARE | VM_PFNMAP));
}

/* Caller holds mmap_read_lock. The second find must hit the exclusive end. */
static inline int bk_pages_vma_count(struct mm_struct *mm)
{
	VMA_ITERATOR(vmi, mm, BK_PAGES_BASE);
	struct vm_area_struct *vma;
	int count = 0;

	mmap_assert_locked(mm);
	for_each_vma_range(vmi, vma, BK_PAGES_BASE + PAGE_SIZE) {
		if (count || !bk_pages_valid(mm, vma))
			return -EACCES;
		count++;
	}
	return count;
}

static inline int bk_pages_view(struct mm_struct *mm, bool try_rcu)
{
	struct vm_area_struct *vma;
	bool valid;
	int count;

	if (try_rcu) {
		vma = lock_vma_under_rcu(mm, BK_PAGES_BASE);
		if (vma) {
			valid = bk_pages_valid(mm, vma);
			vma_end_read(vma);
			if (!valid)
				return -EACCES;
		}
	}
	if (!mmap_read_trylock(mm))
		mmap_read_lock(mm);
	count = bk_pages_vma_count(mm);
	mmap_read_unlock(mm);
	return count;
}

static inline int bk_pages_change(struct bk_pages *s, u8 op)
{
	struct mm_struct *mm = s->mm;
	struct vm_area_struct *vma;
	int ret = 0;

	mmap_write_lock(mm);
	if (op == 0xf9) {
		vma = _install_special_mapping(mm, BK_PAGES_BASE, PAGE_SIZE,
					       BK_PAGES_FLAGS, &bk_pages_spec);
		if (IS_ERR(vma)) {
			ret = PTR_ERR(vma);
			goto out;
		}
	} else {
		vma = vma_lookup(mm, BK_PAGES_BASE);
	}
	if (!bk_pages_valid(mm, vma)) {
		ret = -EACCES;
		goto out;
	}
	if (op == 0xf9)
		goto out;
	vma_start_write(vma);
	if (op == 0xfb && !s->mapped) {
		ret = vm_insert_page(vma, BK_PAGES_BASE, s->page[0]);
		if (!ret)
			s->mapped = true;
	} else if (op == 0xfc && s->mapped) {
		zap_special_vma_range(vma, BK_PAGES_BASE, PAGE_SIZE);
		s->mapped = folio_mapped(page_folio(s->page[0]));
		if (s->mapped)
			ret = -EIO;
	} else {
		ret = -ESTALE;
	}
out:
	mmap_write_unlock(mm);
	return ret;
}

/* On early exit, exit_mmap tears down any remaining PTE before owner put. */
static inline void bk_pages_close(struct bk_pages *s, bool deferred)
{
	struct mm_struct *mm = s->mm;
	int i;

	if (s->closed)
		return;
	s->closed = true;
	if (mm) {
		if (s->user) {
			mmput(mm);
			s->counts.user_puts++;
		}
		if (deferred) {
			/* Only the creation user remains. Pin the embedded work. */
			mmgrab(mm);
			mmput_async(mm);
			flush_work(&mm->async_put_work);
			mmdrop(mm);
		} else {
			mmput(mm);
		}
		s->counts.user_puts++;
		s->mm = NULL;
		s->user = false;
		s->mapped = false;
	}
	for (i = 1; i >= 0; i--) {
		if (s->page[i]) {
			put_page(s->page[i]);
			s->counts.page_puts++;
		}
		s->page[i] = NULL;
	}
}

static inline bool bk_pages_span(unsigned int off, unsigned int len)
{
	return len && len <= 32 && off < 256 && len <= 256 - off;
}

/* Borrow only the owned pair, with no new references or escaping cursor. */
static inline int bk_pages_pair_count(const struct bk_pages *s)
{
	unsigned int i;
	int count = 0;

	if (s->owner != current || s->closed || s->channel)
		return -ESTALE;
	for (i = 0; i < ARRAY_SIZE(s->page); i++) {
		const struct page *page = s->page[i];
		int nid;

		if (!page || (i && page == s->page[0]))
			return -ESTALE;
		nid = page_to_nid(page);
		if (nid < 0 || nid >= MAX_NUMNODES)
			return -ERANGE;
		count++;
	}
	return count;
}

static inline int bk_pages_pair_op(struct bk_pages *s, u8 op, u32 arg)
{
	unsigned int src = arg >> 16, dst = (arg >> 8) & 255, len = arg & 255;
	struct page *a = s->page[0], *b = s->page[1];
	char byte;
	int nid;

	if (op == 0xf0) {
		if (arg || a || b)
			return -EPROTO;
		s->page[0] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!s->page[0])
			return -ENOMEM;
		s->counts.pages++;
		if (s->fault == BK_PAGES_AFTER_FIRST) {
			s->counts.injected++;
			return -ENOMEM;
		}
		s->page[1] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!s->page[1])
			return -ENOMEM;
		s->counts.pages++;
		memcpy_to_page(s->page[0], 0, "ABCD", 4);
		return bk_pages_pair_count(s);
	}
	if (!a || !b || a == b)
		return -ESTALE;
	switch (op) {
	case 0xf1:
	case 0xf2:
		if (arg != op - 0xf1)
			return -EPROTO;
		nid = page_to_nid(s->page[arg]);
		return nid >= 0 && nid < MAX_NUMNODES ? nid : -ERANGE;
	case 0xf3:
		if (!bk_pages_span(src, len) || !bk_pages_span(dst, len))
			return -ERANGE;
		memcpy_page(b, dst, a, src, len);
		return 0;
	case 0xf4:
		if (src || !bk_pages_span(dst, len))
			return -ERANGE;
		memzero_page(b, dst, len);
		return 0;
	case 0xf5:
		if (!bk_pages_span(arg, 1))
			return -ERANGE;
		memcpy_from_page(&byte, b, arg, 1);
		return (u8)byte;
	case 0xf6:
		if (arg)
			return -EPROTO;
		bk_pages_close(s, false);
		return 0;
	default:
		return -EPROTO;
	}
}

static inline int bk_pages_mm_op(struct bk_pages *s, u8 op, u32 arg)
{
	if (op == 0xf9 && arg != 1)
		return -EACCES;
	if (arg > 1 || (arg && op != 0xf9 && op != 0xfa && op != 0xfd))
		return -EPROTO;
	if (op == 0xf7) {
		if (s->mm || s->page[0])
			return -ESTALE;
		s->mm = mm_alloc();
		if (!s->mm)
			return -ENOMEM;
		s->counts.users++;
		if (s->fault == BK_PAGES_AFTER_MM) {
			s->counts.injected++;
			return -ENOMEM;
		}
		s->page[0] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!s->page[0])
			return -ENOMEM;
		s->counts.pages++;
		return 0;
	}
	if (!s->mm || !s->page[0])
		return -ESTALE;
	if (op == 0xf8) {
		if (s->user || !mmget_not_zero(s->mm))
			return -ESTALE;
		s->user = true;
		s->counts.users++;
		return 0;
	}
	if (!s->user)
		return -ESTALE;
	switch (op) {
	case 0xf9:
	case 0xfb:
	case 0xfc:
		return bk_pages_change(s, op);
	case 0xfa:
		return bk_pages_view(s->mm, arg);
	case 0xfd:
		if (s->mapped)
			return -EBUSY;
		bk_pages_close(s, arg);
		return 0;
	default:
		return -EPROTO;
	}
}

static inline int bk_pages_dispatch(struct bk_pages *s, const struct bk_call *c,
				    const struct bk_request *r)
{
	u8 op;
	int ret;

	if (!boot_cpu_has(X86_FEATURE_HYPERVISOR) || s->owner != current ||
	    current->mm || !(current->flags & PF_KTHREAD))
		return -EPERM;
	if (c->entry != BK_PAGES_ID || c->bus != BK_PAGES_ID || c->saved ||
	    c->channel != s->channel || c->channel > 1)
		return -EPROTO;
	if (c->pc != s->next || s->next > 7)
		return -ESTALE;
	if (s->closed) {
		if (s->next != 7 || !bk_match(r, BK_OP_FINISH, 0, 0, 0))
			return -ESTALE;
		s->next++;
		return 0;
	}
	op = (s->channel ? 0xf7 : 0xf0) + s->next;
	if (s->next == 7 || !bk_match(r, op, BK_PAGES_ROLE, s->next + 1, r->arg))
		return -EPROTO;
	ret = s->channel ? bk_pages_mm_op(s, op, r->arg) :
			   bk_pages_pair_op(s, op, r->arg);
	if (ret >= 0)
		s->next++;
	return ret;
}

#define BK_DEFINE_PAGES_RUNNER(name, policy, scope)				\
	BK_DEFINE_RUNNER(name##_run, policy, bk_pages_dispatch, struct bk_pages) \
	static int name##_observed(enum bk_pages_fault fault,			\
				   struct bk_pages_counts *counts)		\
	{									\
		struct bk_pages s = { .owner = current, .channel = scope,	\
				      .fault = fault };				\
		s32 value;							\
		int ret = name##_run(&s, BK_PAGES_ID, BK_PAGES_ID, scope, &value); \
										\
		bk_pages_close(&s, false);					\
		if (counts)							\
			*counts = s.counts;					\
		return ret;							\
	}									\
	static int name(void)							\
	{									\
		return name##_observed(BK_PAGES_OK, NULL);			\
	}

#endif
