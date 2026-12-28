/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BK_TEST_VIRTUAL_H
#define BK_TEST_VIRTUAL_H

#include <linux/blood/virtual_phy.h>

#define TEST_PHY_ID 0xfedc5a5aU
#define TEST_ADDR 1

struct registers {
	u16 page, base, bank, vendor, control, status, signature;
	unsigned int probes, removes, reads45, writes45, restores;
	bool reject_data, reject_restore, reject_c45, reject_control, reject_status;
};

struct link_fixture {
	struct mii_bus *bus;
	struct phy_device *phy;
	bool driver_live, bus_live, device_live;
	unsigned int removes;
};

static int virtual_read(struct mii_bus *bus, int addr, int reg)
{
	struct registers *v = bus->priv;

	if (addr != TEST_ADDR)
		return -ENODEV;
	switch (reg) {
	case BK_PHY_SELECTOR:
		return v->page;
	case BK_PHY_SIGNATURE:
		return v->signature;
	case BK_PHY_WORD:
		if (v->reject_data)
			return -EIO;
		return v->page == BK_PHY_PAGE ? v->bank : v->base;
	case MII_BMCR:
		return v->control;
	case MII_BMSR:
		return v->reject_status ? -EREMOTEIO : v->status;
	default:
		return -EOPNOTSUPP;
	}
}

static int virtual_write(struct mii_bus *bus, int addr, int reg, u16 value)
{
	struct registers *v = bus->priv;

	if (addr != TEST_ADDR)
		return -ENODEV;
	switch (reg) {
	case BK_PHY_SELECTOR:
		if (value && value != BK_PHY_PAGE)
			return -EINVAL;
		if (!value) {
			v->restores++;
			if (v->reject_restore)
				return -ETIMEDOUT;
		}
		v->page = value;
		return 0;
	case BK_PHY_WORD:
		if (v->reject_data)
			return -EIO;
		if (v->page == BK_PHY_PAGE)
			v->bank = value;
		else
			v->base = value;
		return 0;
	case MII_BMCR:
		if (v->reject_control)
			return -EIO;
		v->control = value;
		if (value & (BMCR_PDOWN | BMCR_ANRESTART))
			v->status = 0;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int virtual_read45(struct mii_bus *bus, int addr, int devad, int reg)
{
	struct registers *v = bus->priv;

	if (addr != TEST_ADDR || devad != MDIO_MMD_VEND1 || reg != BK_PHY_VENDOR_REG)
		return -EOPNOTSUPP;
	v->reads45++;
	return v->reject_c45 ? -EREMOTEIO : v->vendor;
}

static int virtual_write45(struct mii_bus *bus, int addr, int devad, int reg, u16 value)
{
	struct registers *v = bus->priv;

	if (addr != TEST_ADDR || devad != MDIO_MMD_VEND1 || reg != BK_PHY_VENDOR_REG)
		return -EOPNOTSUPP;
	v->writes45++;
	if (v->reject_c45)
		return -EREMOTEIO;
	v->vendor = value;
	return 0;
}

BK_DEFINE_LINK(virtual_link, bk_link_step_v1)

static int virtual_match(struct phy_device *phy, const struct phy_driver *drv)
{
	struct mii_bus *bus = phy->mdio.bus;

	return bus->read == virtual_read && bus->write == virtual_write &&
	       bus->read_c45 == virtual_read45 && bus->write_c45 == virtual_write45 &&
	       phy->mdio.addr == TEST_ADDR && phy->is_c45 && phy->phy_id == TEST_PHY_ID &&
	       genphy_match_phy_device(phy, drv);
}

static int virtual_probe(struct phy_device *phy)
{
	struct registers *v;
	s32 result;

	if (!virtual_match(phy, phy->drv))
		return -ENODEV;
	v = phy->mdio.bus->priv;
	v->probes++;
	return virtual_link_locked(phy, BK_LINK_PROBE, &result);
}

static void virtual_remove(struct phy_device *phy)
{
	struct registers *v = phy->mdio.bus->priv;

	v->removes++;
}

static int virtual_features(struct phy_device *phy)
{
	linkmode_set_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, phy->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_100baseT_Full_BIT, phy->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_TP_BIT, phy->supported);
	return 0;
}

static int virtual_page_read(struct phy_device *phy)
{
	return __phy_read(phy, BK_PHY_SELECTOR);
}

static int virtual_page_write(struct phy_device *phy, int page)
{
	return __phy_write(phy, BK_PHY_SELECTOR, page);
}

static int virtual_negotiate(struct phy_device *phy)
{
	if (phy->autoneg != AUTONEG_ENABLE)
		return -EOPNOTSUPP;
	return phy_write(phy, MII_BMCR, BMCR_ANENABLE | BMCR_ANRESTART);
}

static int virtual_status(struct phy_device *phy)
{
	int val = phy_read(phy, MII_BMSR);

	if (val < 0)
		return val;
	phy->autoneg_complete = !!(val & BMSR_ANEGCOMPLETE);
	phy->link = phy->autoneg_complete && (val & BMSR_LSTATUS);
	phy->speed = phy->link ? SPEED_100 : SPEED_UNKNOWN;
	phy->duplex = phy->link ? DUPLEX_FULL : DUPLEX_UNKNOWN;
	return 0;
}

static int virtual_suspend(struct phy_device *phy)
{
	int ret = phy_write(phy, MII_BMCR, BMCR_PDOWN);

	if (ret)
		return ret;
	phy->link = 0;
	phy->autoneg_complete = 0;
	phy->speed = SPEED_UNKNOWN;
	phy->duplex = DUPLEX_UNKNOWN;
	return 0;
}

static int virtual_resume(struct phy_device *phy)
{
	return phy_write(phy, MII_BMCR, BMCR_ANENABLE);
}

static struct phy_driver virtual_driver = {
	PHY_ID_MATCH_EXACT(TEST_PHY_ID),
	.name = "Blood virtual link",
	.match_phy_device = virtual_match,
	.probe = virtual_probe,
	.remove = virtual_remove,
	.get_features = virtual_features,
	.read_page = virtual_page_read,
	.write_page = virtual_page_write,
	.config_aneg = virtual_negotiate,
	.read_status = virtual_status,
	.suspend = virtual_suspend,
	.resume = virtual_resume,
};

static void link_close(void *data)
{
	struct link_fixture *f = data;

	if (f->device_live) {
		phy_device_remove(f->phy);
		f->device_live = false;
	}
	if (f->phy) {
		phy_device_free(f->phy);
		f->phy = NULL;
	}
	if (f->bus_live) {
		mdiobus_unregister(f->bus);
		f->bus_live = false;
	}
	if (f->driver_live) {
		phy_drivers_unregister(&virtual_driver, 1);
		f->driver_live = false;
	}
	if (f->bus) {
		struct registers *v = f->bus->priv;

		f->removes += v->removes;
		mdiobus_free(f->bus);
		f->bus = NULL;
	}
}

static int link_open(struct link_fixture *f, bool abort_after_probe)
{
	struct phy_c45_device_ids ids = {
		.devices_in_package = BIT(0) | BIT(MDIO_MMD_VEND1),
		.mmds_present = BIT(MDIO_MMD_VEND1),
	};
	struct phy_device *phy;
	struct registers *v;
	struct mii_bus *bus;
	int ret;

	if (f->bus)
		return -EALREADY;
	bus = mdiobus_alloc_size(sizeof(*v));
	if (!bus)
		return -ENOMEM;
	f->bus = bus;
	v = bus->priv;
	v->signature = 0x5a5a;
	bus->name = "Blood synthetic MDIO";
	strscpy(bus->id, "bk-virtual-9e", sizeof(bus->id));
	bus->phy_mask = U32_MAX;
	bus->irq[TEST_ADDR] = PHY_POLL;
	bus->read = virtual_read;
	bus->write = virtual_write;
	bus->read_c45 = virtual_read45;
	bus->write_c45 = virtual_write45;
	ret = phy_drivers_register(&virtual_driver, 1, THIS_MODULE);
	if (ret)
		goto fail;
	f->driver_live = true;
	ret = mdiobus_register(bus);
	if (ret)
		goto fail;
	f->bus_live = true;
	memset(ids.device_ids, 0xff, sizeof(ids.device_ids));
	ids.device_ids[MDIO_MMD_VEND1] = TEST_PHY_ID;
	phy = phy_device_create(bus, TEST_ADDR, TEST_PHY_ID, true, &ids);
	if (IS_ERR(phy)) {
		ret = PTR_ERR(phy);
		goto fail;
	}
	f->phy = phy;
	ret = phy_device_register(phy);
	if (ret)
		goto fail;
	f->device_live = true;
	if (phy->mdio.dev.driver != &virtual_driver.mdiodrv.driver ||
	    phy->drv != &virtual_driver || phy->state != PHY_READY || v->probes != 1) {
		ret = -ENODEV;
		goto fail;
	}
	if (!abort_after_probe)
		return 0;
	ret = -ECANCELED;
fail:
	link_close(f);
	return ret;
}

static int link_call(struct link_fixture *f, enum bk_link_action action, s32 *result)
{
	struct phy_device *phy = f->phy;

	if (!f->device_live)
		return -ENODEV;
	guard(device)(&phy->mdio.dev);
	if (phy->mdio.dev.driver != &virtual_driver.mdiodrv.driver ||
	    phy->drv != &virtual_driver || action == BK_LINK_PROBE)
		return -ENODEV;
	return virtual_link_locked(phy, action, result);
}
#endif
