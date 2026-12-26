/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_REGISTER_USB_H
#define _LINUX_BLOOD_REGISTER_USB_H

#include <linux/blood/usb.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/usb/hcd.h>

/* One request per read. No device address or transfer parameters on the wire. */
#define BK_USB_READ	0x80

static_assert(BK_DRIVER_LENGTH == sizeof(__le16));
static_assert(BK_DRIVER_TIMEOUT_MS == BK_USB_TIMEOUT_MS);
static_assert(BK_DRIVER_TIMEOUT_MS > 0 && BK_DRIVER_TIMEOUT_MS <= 500);

#if BK_DRIVER_READ_OP == BK_OP_USB_CONTROL_READ_LE16
static_assert(BK_DRIVER_ENDPOINT == 0 && BK_DRIVER_REQUEST == 1);
#define BK_USB_PROTOCOL	1
#define BK_USB_MIN	(-256000)
#define BK_USB_MAX	255875
#elif BK_DRIVER_READ_OP == BK_OP_USB_BULK_READ_LE16
static_assert(BK_DRIVER_ENDPOINT == 0x81);
#define BK_USB_PROTOCOL	2
#define BK_USB_MIN	0
#define BK_USB_MAX	5118750
#else
#error "Unsupported USB read"
#endif

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTERED_USB_KUNIT_TEST) && !defined(MODULE)
extern const struct hc_driver bk_usb_fixture_hc;
#endif

static bool bk_usb_virtual(struct usb_device *udev)
{
	struct usb_hcd *hcd;

	if (!udev->bus || !udev->parent || !udev->bus->controller ||
	    device_has_driver_override(udev->bus->controller))
		return false;
	hcd = bus_to_hcd(udev->bus);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTERED_USB_KUNIT_TEST) && !defined(MODULE)
	return hcd->driver == &bk_usb_fixture_hc;
#else
	return dev_is_platform(udev->bus->controller) &&
	       hcd->driver && hcd->driver->description &&
	       !strcmp(hcd->driver->description, "dummy_hcd");
#endif
}

static bool bk_usb_matches(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	const struct usb_interface_descriptor *desc = &intf->cur_altsetting->desc;

	/* Require an explicit zero VID/PID plus class, never a wildcard match. */
	return bk_usb_virtual(udev) && !device_has_driver_override(&intf->dev) &&
	       !device_has_driver_override(&udev->dev) && udev->authorized &&
	       intf->authorized && id && !id->idVendor && !id->idProduct &&
	       id->match_flags == (USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_INT_CLASS) &&
	       id->bInterfaceClass == USB_CLASS_VENDOR_SPEC && usb_match_one_id(intf, id) &&
	       intf->num_altsetting == 1 && !desc->bAlternateSetting &&
	       !desc->bInterfaceNumber && desc->bInterfaceSubClass == 0x42 &&
	       desc->bInterfaceProtocol == BK_USB_PROTOCOL;
}

static int bk_usb_open(struct bk_usb *usb, struct usb_interface *intf)
{
#if BK_DRIVER_READ_OP == BK_OP_USB_CONTROL_READ_LE16
	struct usb_device *udev = interface_to_usbdev(intf);
	const struct usb_endpoint_descriptor *ep = &udev->ep0.desc;

	if (intf->cur_altsetting->desc.bNumEndpoints ||
	    udev->ep_in[0] != &udev->ep0 || udev->ep_out[0] != &udev->ep0 ||
	    ep->bEndpointAddress || !usb_endpoint_xfer_control(ep) ||
	    usb_endpoint_maxp(ep) < BK_DRIVER_LENGTH)
		return -ENODEV;
	mutex_init(&usb->lock);
	usb->interface = 0;
	usb->request = BK_DRIVER_REQUEST;
	usb->udev = usb_get_dev(udev);
	return 0;
#else
	return bk_usb_bind(usb, intf, BK_DRIVER_ENDPOINT, 0);
#endif
}

static int bk_usb_dispatch(struct bk_usb *usb, const struct bk_call *call,
			   const struct bk_request *req)
{
	u64 prefix = (u64)BK_DRIVER_READ_OP << 56 | (u64)BK_ROLE_USB << 48;

	lockdep_assert_held(&usb->lock);
	if (!usb->udev)
		return -ENODEV;
	if (call->bus != BK_BUS_USB || call->channel || call->saved)
		return -EPROTO;
	if (call->entry == BK_ENTRY_PROBE) {
		if (!call->pc && !call->reply && bk_match(req, BK_OP_FINISH, 0, 0, 0))
			return 0;
		return -EPROTO;
	}
	if (call->entry != BK_USB_READ)
		return -EPROTO;
	if (!call->pc && !call->reply && bk_match(req, BK_DRIVER_READ_OP, BK_ROLE_USB, 1, 0)) {
		if (BK_DRIVER_READ_OP == BK_OP_USB_CONTROL_READ_LE16)
			return bk_usb_control_read_le16(usb);
		return bk_usb_bulk_read_le16(usb);
	}
	if (call->pc == 1 && (call->reply & ~0xffffULL) == prefix &&
	    req->op == BK_OP_FINISH && bk_value(req) >= BK_USB_MIN &&
	    bk_value(req) <= BK_USB_MAX)
		return 0;
	return -EPROTO;
}

BK_DEFINE_RUNNER(bk_usb_run, BK_DRIVER_POLICY, bk_usb_dispatch, struct bk_usb)

static ssize_t bk_usb_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct bk_usb *usb = dev_get_drvdata(dev);
	s32 value;
	int ret;

	if (!usb)
		return -ENODEV;
	guard(mutex)(&usb->lock);
	if (!usb->udev)
		return -ENODEV;
	ret = bk_usb_run(usb, BK_USB_READ, BK_BUS_USB, 0, &value);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", value);
}

#if BK_DRIVER_READ_OP == BK_OP_USB_CONTROL_READ_LE16
static struct device_attribute bk_usb_attr = __ATTR(temperature_mc, 0444, bk_usb_show, NULL);
#else
static struct device_attribute bk_usb_attr = __ATTR(voltage_uv, 0444, bk_usb_show, NULL);
#endif
static struct attribute *bk_usb_attrs[] = { &bk_usb_attr.attr, NULL };
ATTRIBUTE_GROUPS(bk_usb);

static int bk_usb_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct bk_usb *usb;
	s32 result;
	int ret;

	if (!bk_usb_matches(intf, id) || usb_get_intfdata(intf))
		return -ENODEV;
	usb = devm_kzalloc(&intf->dev, sizeof(*usb), GFP_KERNEL);
	if (!usb)
		return -ENOMEM;
	ret = bk_usb_open(usb, intf);
	if (ret)
		return ret;

	/* Check cached firmware identity before policy admission or any I/O. */
	if (le16_to_cpu(usb->udev->descriptor.bcdDevice) != 0x0100 ||
	    !usb->udev->product || strcmp(usb->udev->product, BK_DRIVER_NAME)) {
		ret = -ENODEV;
		goto release;
	}
	scoped_guard(mutex, &usb->lock) {
		ret = bk_usb_run(usb, BK_ENTRY_PROBE, BK_BUS_USB, 0, &result);
	}
	if (ret)
		goto release;
	usb_set_intfdata(intf, usb);
	return 0;

release:
	bk_usb_unbind(usb);
	return ret;
}

/* Shutdown may precede disconnect. Revocation and reads share one mutex. */
static void bk_usb_shutdown(struct usb_interface *intf)
{
	struct bk_usb *usb = usb_get_intfdata(intf);

	if (usb)
		bk_usb_unbind(usb);
}

static void bk_usb_disconnect(struct usb_interface *intf)
{
	/* Driver core has drained dev_groups; devres still owns the binding. */
	bk_usb_shutdown(intf);
	usb_set_intfdata(intf, NULL);
}

/* No static ID table or module alias. USB core owns dynamic ID storage. */
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTERED_USB_KUNIT_TEST) && !defined(MODULE)
struct usb_driver BK_DRIVER_USB_INSTANCE = {
	.no_dynamic_id = 1,
#else
static struct usb_driver BK_DRIVER_USB_INSTANCE = {
#endif
	.name = BK_DRIVER_NAME,
	.probe = bk_usb_probe,
	.disconnect = bk_usb_disconnect,
	.shutdown = bk_usb_shutdown,
	.dev_groups = bk_usb_groups,
};
module_usb_driver(BK_DRIVER_USB_INSTANCE);

#endif /* _LINUX_BLOOD_REGISTER_USB_H */
