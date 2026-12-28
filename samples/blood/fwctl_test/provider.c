// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/fwctl.h>
#include <linux/blood/tcg_guest.h>
#include <linux/fwctl.h>
#include <linux/module.h>
#include <linux/slab.h>

MODULE_IMPORT_NS("FWCTL");

struct bk_fwctl_provider {
	struct fwctl_device core;
	struct bk_fwctl *owner;
	enum bk_fwctl_grant grant;
	u16 capacity;
	u8 health;
};

struct bk_fwctl_context {
	struct fwctl_uctx core;
	struct bk_fwctl_provider *bound;
	u8 *scratch;
	bool open;
};

/* Private host-endian RAM records. The two RPC records have equal size. */
struct ctl_info { u8 version, grant, request_size, reply_size; };
struct ctl_query { u8 version, query; u16 reserved; };
struct ctl_reply { u8 version, query; u16 value; };
static_assert(sizeof(struct ctl_query) == 4);
static_assert(sizeof(struct ctl_reply) == sizeof(struct ctl_query));
static_assert(offsetof(struct bk_fwctl_context, core) == 0);

static bool inject(struct bk_fwctl *o, enum bk_fwctl_case scenario)
{
	if (o->scenario != scenario)
		return false;
	o->stats.injected++;
	return true;
}

static struct bk_fwctl_context *context(struct fwctl_uctx *u)
{
	return container_of(u, struct bk_fwctl_context, core);
}

static int ctl_open(struct fwctl_uctx *u)
{
	struct bk_fwctl_provider *p = container_of(u->fwctl, struct bk_fwctl_provider, core);
	struct bk_fwctl_context *c = context(u);
	struct bk_fwctl *o = p->owner;

	if (o->provider != p || o->ctx != c || READ_ONCE(o->stopping))
		return -ENODEV;
	c->scratch = kzalloc(sizeof(struct ctl_query), GFP_KERNEL);
	if (!c->scratch)
		return -ENOMEM;
	o->stats.scratch++;
	if (inject(o, BK_CTL_OPEN_FAIL)) {
		kfree(c->scratch);
		c->scratch = NULL;
		o->stats.discarded++;
		return -ENOMEM;
	}
	c->bound = p;
	c->open = true;
	o->stats.opens++;
	return 0;
}

static void ctl_close(struct fwctl_uctx *u)
{
	struct bk_fwctl_context *c = context(u);
	struct bk_fwctl *o = c->bound->owner;

	kfree(c->scratch);
	c->scratch = NULL;
	c->open = false;
	c->bound = NULL;
	o->stats.discarded++;
	o->stats.closes++;
}

static bool available(struct bk_fwctl_context *c)
{
	return c->open && c->bound && c->core.fwctl == &c->bound->core &&
	       c->bound->owner->ctx == c && !READ_ONCE(c->bound->owner->stopping);
}

static void *ctl_info(struct fwctl_uctx *u, size_t *len)
{
	struct bk_fwctl_context *c = context(u);
	struct ctl_info *info;
	struct bk_fwctl *o;

	if (!available(c))
		return ERR_PTR(-ENODEV);
	o = c->bound->owner;
	o->stats.infos++;
	info = kmalloc_obj(*info);
	if (!info)
		return ERR_PTR(-ENOMEM);
	o->stats.buffers++;
	*info = (struct ctl_info){ 1, c->bound->grant, sizeof(struct ctl_query),
				   sizeof(struct ctl_reply) };
	*len = inject(o, BK_CTL_BAD_INFO) ? sizeof(*info) - 1 : sizeof(*info);
	return info;
}

static enum fwctl_rpc_scope query_scope(enum bk_fwctl_grant grant)
{
	return grant == BK_CAPACITY ? FWCTL_RPC_CONFIGURATION : FWCTL_RPC_DEBUG_READ_ONLY;
}

static void *ctl_rpc(struct fwctl_uctx *u, enum fwctl_rpc_scope scope,
		     void *in, size_t len, size_t *out_len)
{
	struct bk_fwctl_context *c = context(u);
	struct bk_fwctl_provider *p;
	struct bk_fwctl *o;
	struct ctl_query *q;
	struct ctl_reply *reply;

	if (!available(c))
		return ERR_PTR(-ENODEV);
	p = c->bound;
	o = p->owner;
	o->stats.calls++;
	if (scope != query_scope(p->grant))
		return ERR_PTR(-EACCES);
	if (len != sizeof(*q) || *out_len != sizeof(*reply))
		return ERR_PTR(-EMSGSIZE);
	memcpy(c->scratch, in, sizeof(*q));
	q = (struct ctl_query *)c->scratch;
	if (q->version != 1 || q->reserved || q->query != p->grant)
		return ERR_PTR(-EACCES);
	if (p->grant == BK_CAPACITY) {
		reply = in;
		o->stats.reused++;
	} else {
		reply = kmalloc_obj(*reply);
		if (!reply)
			return ERR_PTR(-ENOMEM);
		o->stats.buffers++;
	}
	o->stats.accepted++;
	*reply = (struct ctl_reply){ 1, p->grant,
				    p->grant == BK_CAPACITY ? p->capacity : p->health };
	if (inject(o, BK_CTL_BAD_REPLY))
		reply->query = 0;
	*out_len = inject(o, BK_CTL_BAD_LENGTH) ? sizeof(*reply) + 1 : sizeof(*reply);
	return reply;
}

static const struct fwctl_ops ram_ops = {
	/* No hardware type or new uABI assignment. Never register this provider. */
	.device_type = FWCTL_DEVICE_TYPE_ERROR,
	.uctx_size = sizeof(struct bk_fwctl_context),
	.open_uctx = ctl_open, .close_uctx = ctl_close,
	.info = ctl_info, .fw_rpc = ctl_rpc,
};

static void free_parent(struct device *parent)
{
	kfree(parent);
}

static void drop_context(struct bk_fwctl *o)
{
	struct bk_fwctl_context *c = o->ctx;

	if (!c)
		return;
	if (c->open)
		ram_ops.close_uctx(&c->core);
	if (c->core.fwctl) {
		fwctl_put(c->core.fwctl);
		o->stats.unpins++;
	}
	kfree(c);
	o->ctx = NULL;
	o->stats.freed++;
}

static void drop_device(struct bk_fwctl *o)
{
	if (o->provider) {
		fwctl_put(&o->provider->core);
		o->provider = NULL;
		o->stats.puts++;
	}
	put_device(o->parent);
	o->parent = NULL;
}

int bk_fwctl_init(struct bk_fwctl *o, enum bk_fwctl_grant grant,
		  enum bk_fwctl_case scenario)
{
	struct bk_fwctl_provider *p;
	int ret;

	if (!o || (grant != BK_CAPACITY && grant != BK_HEALTH) ||
	    (unsigned int)scenario > BK_CTL_LOW)
		return -EINVAL;
	if (!bk_tcg_guest())
		return -EOPNOTSUPP;
	*o = (struct bk_fwctl){ .scenario = scenario };
	o->parent = kzalloc_obj(*o->parent);
	if (!o->parent)
		return -ENOMEM;
	device_initialize(o->parent);
	o->parent->release = free_parent;
	ret = dev_set_name(o->parent, "bk-fwctl-ram");
	if (ret)
		goto fail;
	p = fwctl_alloc_device(o->parent, &ram_ops, struct bk_fwctl_provider, core);
	if (!p) {
		ret = -ENOMEM;
		goto fail;
	}
	o->provider = p;
	o->stats.devices++;
	o->stats.hidden = !device_is_registered(o->parent) &&
			  !device_is_registered(&p->core.dev);
	if (!o->stats.hidden) {
		ret = -ENODEV;
		goto fail;
	}
	p->owner = o;
	p->grant = grant;
	p->capacity = scenario == BK_CTL_EMPTY ? 0 : 512;
	p->health = scenario == BK_CTL_LOW ? 79 : 96;
	o->ctx = kzalloc(ram_ops.uctx_size, GFP_KERNEL);
	if (!o->ctx) {
		ret = -ENOMEM;
		goto fail;
	}
	o->stats.contexts++;
	o->ctx->core.fwctl = fwctl_get(&p->core);
	o->stats.pins++;
	ret = ram_ops.open_uctx(&o->ctx->core);
	if (ret)
		goto fail;
	if (inject(o, BK_CTL_AFTER_OPEN)) {
		ret = -EIO;
		goto fail;
	}
	mutex_init(&o->gate);
	return 0;
fail:
	drop_context(o);
	drop_device(o);
	return ret;
}

void bk_fwctl_begin_revoke(struct bk_fwctl *o)
{
	WRITE_ONCE(o->stopping, true);
}

void bk_fwctl_revoke(struct bk_fwctl *o)
{
	bk_fwctl_begin_revoke(o);
	guard(mutex)(&o->gate);
	if (o->revoked)
		return;
	if (o->ctx && o->ctx->open)
		ram_ops.close_uctx(&o->ctx->core);
	o->revoked = true;
	o->stats.revokes++;
}

void bk_fwctl_close(struct bk_fwctl *o)
{
	guard(mutex)(&o->gate);
	drop_context(o);
}

void bk_fwctl_destroy(struct bk_fwctl *o)
{
	bk_fwctl_revoke(o);
	bk_fwctl_close(o);
	drop_device(o);
	mutex_destroy(&o->gate);
}

static int read_info(struct bk_fwctl *o)
{
	size_t len = 0;
	struct ctl_info *info = ram_ops.info(&o->ctx->core, &len);
	int ret = -EPROTO;

	if (IS_ERR(info))
		return PTR_ERR(info);
	if (len == sizeof(*info) && info->version == 1 &&
	    info->grant == o->provider->grant &&
	    info->request_size == sizeof(struct ctl_query) &&
	    info->reply_size == sizeof(struct ctl_reply))
		ret = info->grant;
	kfree(info);
	o->stats.releases++;
	return ret;
}

static int query(struct bk_fwctl *o)
{
	enum bk_fwctl_grant grant = o->provider->grant;
	enum fwctl_rpc_scope scope = query_scope(grant);
	struct ctl_query *in;
	struct ctl_reply *out;
	size_t len = sizeof(*in), cap = sizeof(*out);
	int ret;

	in = kmalloc_obj(*in);
	if (!in)
		return -ENOMEM;
	o->stats.buffers++;
	*in = (struct ctl_query){ .version = 1, .query = grant };
	if (inject(o, BK_CTL_BAD_SCOPE))
		scope = grant == BK_CAPACITY ? FWCTL_RPC_DEBUG_READ_ONLY : FWCTL_RPC_CONFIGURATION;
	if (inject(o, BK_CTL_BAD_QUERY))
		in->query = grant == BK_CAPACITY ? BK_HEALTH : BK_CAPACITY;
	if (inject(o, BK_CTL_SHORT_IN))
		len--;
	if (inject(o, BK_CTL_LONG_IN))
		len++;
	if (inject(o, BK_CTL_SHORT_OUT))
		cap--;
	if (inject(o, BK_CTL_LONG_OUT))
		cap++;
	out = ram_ops.fw_rpc(&o->ctx->core, scope, in, len, &cap);
	if (IS_ERR(out)) {
		ret = PTR_ERR(out);
		goto free_in;
	}
	ret = -EPROTO;
	if (cap == sizeof(*out) && out->version == 1 && out->query == grant &&
	    out->value <= (grant == BK_CAPACITY ? 4096 : 100))
		ret = out->value;
	if ((void *)out != in) {
		kvfree(out);
		o->stats.releases++;
	}
free_in:
	kvfree(in);
	o->stats.releases++;
	return ret;
}

int bk_fwctl_begin(struct bk_fwctl *o, struct bk_fwctl_tx *tx)
{
	if (READ_ONCE(o->stopping))
		return -ENODEV;
	mutex_lock(&o->gate);
	if (!o->ctx || !available(o->ctx)) {
		mutex_unlock(&o->gate);
		return -ENODEV;
	}
	*tx = (struct bk_fwctl_tx){
		.owner = o,
		.expected = { .bus = BK_FWCTL_ID, .entry = BK_FWCTL_ID,
			      .channel = o->provider->grant },
	};
	return 0;
}

int bk_fwctl_dispatch(struct bk_fwctl_tx *tx, const struct bk_call *c,
		      const struct bk_request *r)
{
	struct bk_fwctl *o = tx->owner;
	struct bk_call *e = &tx->expected;
	u8 op;
	int ret;

	lockdep_assert_held(&o->gate);
	if (!o->ctx || !available(o->ctx))
		return -ENODEV;
	if (c->bus != BK_FWCTL_ID || c->entry != BK_FWCTL_ID || c->saved ||
	    c->channel != o->provider->grant || c->pc != e->pc || c->reply != e->reply)
		return -EPROTO;
	if (c->pc == 2)
		return bk_match(r, BK_OP_FINISH, 0, 0, (u32)c->reply) ? 0 : -EPROTO;
	op = c->channel == BK_CAPACITY ? BK_CTL_CAPACITY : BK_CTL_HEALTH;
	if (!c->pc)
		op = BK_CTL_INFO;
	if (r->op != op)
		return -EACCES;
	if (!bk_match(r, op, BK_FWCTL_ROLE, c->pc + 1, 0))
		return -EPROTO;
	ret = !c->pc ? read_info(o) : query(o);
	if (ret >= 0)
		bk_resume(e, r, ret);
	return ret;
}
