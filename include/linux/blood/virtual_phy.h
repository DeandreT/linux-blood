/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_VIRTUAL_PHY_H
#define _LINUX_BLOOD_VIRTUAL_PHY_H

#include <linux/blood/network.h>
#include <linux/phy.h>

enum bk_link_action {
	BK_LINK_PROBE, BK_LINK_C22, BK_LINK_C45, BK_LINK_PAGE,
	BK_LINK_ANEG, BK_LINK_STATUS, BK_LINK_SUSPEND, BK_LINK_RESUME,
};

/* The trusted synthetic driver supplies the only register map. */
#define BK_PHY_SIGNATURE 16
#define BK_PHY_WORD 17
#define BK_PHY_SELECTOR 31
#define BK_PHY_PAGE 3
#define BK_PHY_VENDOR_REG 0x8123

/* A failed paged operation can leave the virtual bank selected. */
static inline int bk_link_c22_word(struct phy_device *phy, bool write, u16 val)
{
	int ret;

	phy_lock_mdio_bus(phy);
	ret = __phy_read(phy, BK_PHY_SELECTOR);
	if (ret > 0)
		ret = -EUCLEAN;
	else if (!ret)
		ret = write ? __phy_write(phy, BK_PHY_WORD, val) :
			      __phy_read(phy, BK_PHY_WORD);
	phy_unlock_mdio_bus(phy);
	return ret;
}

static inline int bk_link_dispatch(struct phy_device *phy, const struct bk_call *call,
				   const struct bk_request *req)
{
	u8 ch = call->channel;
	int ret;

	lockdep_assert_held(&phy->lock);
	if (ch > BK_LINK_RESUME)
		return -EPROTO;
	if (req->op == BK_OP_FINISH) {
		if (ch >= BK_LINK_C22 && ch <= BK_LINK_PAGE)
			return bk_network_finish(call, req, 2, (u32)call->reply);
		return bk_network_finish(call, req, 1,
					 ch == BK_LINK_STATUS ? (u32)call->reply : 0);
	}
	if (phy->suspended && ch != BK_LINK_RESUME)
		return -EHOSTDOWN;
	if (ch >= BK_LINK_C22 && ch <= BK_LINK_PAGE) {
		u8 op = 0xf7 + 2 * (ch - BK_LINK_C22);

		if (!call->pc) {
			if (!bk_network_edge(call, req, op, 1, req->arg) || req->arg > U16_MAX)
				return -EPROTO;
			if (ch == BK_LINK_C22)
				return bk_link_c22_word(phy, true, req->arg);
			if (ch == BK_LINK_C45)
				return phy_write_mmd(phy, MDIO_MMD_VEND1,
						     BK_PHY_VENDOR_REG, req->arg);
			return phy_write_paged(phy, BK_PHY_PAGE, BK_PHY_WORD, req->arg);
		}
		if (call->pc != 1 || !bk_network_edge(call, req, op + 1, 2, 0))
			return -EPROTO;
		if (ch == BK_LINK_C22)
			return bk_link_c22_word(phy, false, 0);
		if (ch == BK_LINK_C45)
			return phy_read_mmd(phy, MDIO_MMD_VEND1, BK_PHY_VENDOR_REG);
		return phy_read_paged(phy, BK_PHY_PAGE, BK_PHY_WORD);
	}
	if (call->pc)
		return -EPROTO;
	switch (ch) {
	case BK_LINK_PROBE:
		return bk_network_edge(call, req, 0xf6, 1, 0) ?
			phy_read(phy, BK_PHY_SIGNATURE) : -EPROTO;
	case BK_LINK_ANEG:
		return bk_network_edge(call, req, 0xfd, 1, 0) ?
			phy_config_aneg(phy) : -EPROTO;
	case BK_LINK_STATUS:
		if (!bk_network_edge(call, req, 0xfe, 1, 0))
			return -EPROTO;
		ret = phy_read_status(phy);
		return ret < 0 ? ret : (int)phy->link;
	case BK_LINK_SUSPEND:
		return bk_network_edge(call, req, 0xff, 1, 1) ?
			phy_suspend(phy) : -EPROTO;
	case BK_LINK_RESUME:
		if (!bk_network_edge(call, req, 0xff, 1, 0))
			return -EPROTO;
		return phy->suspended ? __phy_resume(phy) : -EALREADY;
	default:
		return -EPROTO;
	}
}

/* Only the matched virtual driver may enter this adapter. Driver core owns
 * the device lock in probe; the external wrapper acquires it for other calls.
 */
#define BK_DEFINE_LINK(tag, policy)							\
extern u64 policy(u64 event, u64 reply);						\
BK_DEFINE_RUNNER(tag##_steps, policy, bk_link_dispatch, struct phy_device)		\
static int tag##_locked(struct phy_device *phy, enum bk_link_action action, s32 *out)	\
{											\
	guard(mutex)(&phy->lock);							\
	if ((unsigned int)action > BK_LINK_RESUME)					\
		return -EINVAL;								\
	return tag##_steps(phy, BK_NETWORK_DOMAIN, BK_NETWORK_DOMAIN, action, out);	\
}
#endif
