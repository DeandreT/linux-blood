// SPDX-License-Identifier: GPL-2.0-only
/* Interpose only the two synchronous message providers in this translation unit. */
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_USB_METER_KUNIT_TEST)
#include <linux/usb.h>
static typeof(usb_control_msg_recv) meter_test_control;
static typeof(usb_bulk_msg) meter_test_bulk;
#define usb_control_msg_recv meter_test_control
#define usb_bulk_msg meter_test_bulk
#endif
#include <linux/blood/usb.h>
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_USB_METER_KUNIT_TEST)
#undef usb_control_msg_recv
#undef usb_bulk_msg
#endif
#include <linux/device.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#define METER_READ_UV		0x80
#define METER_GET_STATUS	0x01
#define METER_READY		0x0101
#define METER_BULK_IN		0x81

extern u64 bk_usb_meter_step_v1(u64 event, u64 reply);

static int meter_dispatch(struct bk_usb *usb, const struct bk_call *call,
			  const struct bk_request *req)
{
	u64 reply = call->reply;

	lockdep_assert_held(&usb->lock);
	if (!usb->udev)
		return -ENODEV;
	if (call->entry != METER_READ_UV || call->bus != BK_BUS_USB ||
	    call->channel || call->saved)
		return -EPROTO;

	switch (call->pc) {
	case 0:
		if (reply || !bk_match(req, BK_OP_USB_CONTROL_READ_LE16,
				       BK_ROLE_USB, 1, 0))
			return -EPROTO;
		return bk_usb_control_read_le16(usb);
	case 1:
		if (reply != ((u64)BK_OP_USB_CONTROL_READ_LE16 << 56 |
			      (u64)BK_ROLE_USB << 48 | METER_READY) ||
		    !bk_match(req, BK_OP_USB_BULK_READ_LE16, BK_ROLE_USB, 2, 0))
			return -EPROTO;
		return bk_usb_bulk_read_le16(usb);
	case 2:
		if (reply >> 32 != (BK_OP_USB_BULK_READ_LE16 << 24 |
				    BK_ROLE_USB << 16) ||
		    (u32)reply > 4095 || req->op != BK_OP_FINISH ||
		    bk_value(req) < 0 || bk_value(req) > 4095 * 1250)
			return -EPROTO;
		return 0;
	default:
		return -EPROTO;
	}
}

BK_DEFINE_RUNNER(meter_run, bk_usb_meter_step_v1, meter_dispatch, struct bk_usb)

static ssize_t voltage_uv_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct bk_usb *usb = dev_get_drvdata(dev);
	s32 sample;
	int ret;

	if (!usb)
		return -ENODEV;
	mutex_lock(&usb->lock);
	ret = meter_run(usb, METER_READ_UV, BK_BUS_USB, 0, &sample);
	mutex_unlock(&usb->lock);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", sample);
}
static DEVICE_ATTR_RO(voltage_uv);

static struct attribute *meter_attrs[] = {
	&dev_attr_voltage_uv.attr,
	NULL,
};
ATTRIBUTE_GROUPS(meter);

static int meter_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct usb_interface_descriptor *desc = &intf->cur_altsetting->desc;
	struct usb_device *udev = interface_to_usbdev(intf);
	struct bk_usb *usb;
	int ret;

	/*
	 * Synthetic fixture only: require "0000 b10d ff" via new_id and
	 * verify cached firmware descriptors before issuing any requests.
	 */
	if (id->match_flags != (USB_DEVICE_ID_MATCH_DEVICE |
				USB_DEVICE_ID_MATCH_INT_CLASS) ||
	    id->idVendor || id->idProduct != 0xb10d ||
	    id->bInterfaceClass != USB_CLASS_VENDOR_SPEC ||
	    le16_to_cpu(udev->descriptor.bcdDevice) != 0x0100 ||
	    !udev->product || strcmp(udev->product, "Blood USB Meter v1") ||
	    desc->bInterfaceNumber || desc->bInterfaceClass != USB_CLASS_VENDOR_SPEC ||
	    desc->bInterfaceSubClass != 0x42 || desc->bInterfaceProtocol != 1)
		return -ENODEV;

	usb = devm_kzalloc(&intf->dev, sizeof(*usb), GFP_KERNEL);
	if (!usb)
		return -ENOMEM;
	ret = bk_usb_bind(usb, intf, METER_BULK_IN, METER_GET_STATUS);
	if (ret)
		return ret;
	usb_set_intfdata(intf, usb);
	return 0;
}

static void meter_disconnect(struct usb_interface *intf)
{
	struct bk_usb *usb = usb_get_intfdata(intf);

	/* Driver core removes dev_groups and drains show() before disconnect. */
	usb_set_intfdata(intf, NULL);
	bk_usb_unbind(usb);
}

/* No static IDs or aliases. Only an explicitly added dynamic ID can match. */
static struct usb_driver meter_driver = {
	.name = "blood_usb_meter",
	.probe = meter_probe,
	.disconnect = meter_disconnect,
	.dev_groups = meter_groups,
};
module_usb_driver(meter_driver);

MODULE_DESCRIPTION("Blood synthetic USB voltage meter");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_USB_METER_KUNIT_TEST)
#include "meter_test.h"
#endif
