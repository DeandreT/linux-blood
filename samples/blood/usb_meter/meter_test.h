/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by glue.c so tests exercise the same private callbacks and policy. */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/mm.h>
#include <linux/workqueue.h>

struct meter_fixture {
	struct usb_device udev;
	struct usb_interface *intf;
	struct usb_host_interface alt;
	struct usb_host_endpoint ep;
	struct usb_device_id id;
	char *page;
	u16 status;
	u16 sample;
	int control_error;
	int bulk_error;
	int actual;
	unsigned int controls;
	unsigned int bulks;
	bool detach;
	bool queued;
	bool contended;
	struct work_struct unplug;
	struct completion started;
	struct completion done;
};

/* Each object owns its storage even with delayed kobject release. */
static void meter_test_device_release(struct device *dev)
{
	struct meter_fixture *f = container_of(to_usb_device(dev), struct meter_fixture, udev);

	free_page((unsigned long)f->page);
	kfree(f);
}

static void meter_test_interface_release(struct device *dev)
{
	put_device(dev->parent);
	kfree(to_usb_interface(dev));
}

static unsigned int meter_refs(struct meter_fixture *f)
{
	return kref_read(&f->udev.dev.kobj.kref);
}

static void meter_unplug_work(struct work_struct *work)
{
	struct meter_fixture *f = container_of(work, struct meter_fixture, unplug);
	struct bk_usb *usb = usb_get_intfdata(f->intf);

	f->contended = !mutex_trylock(&usb->lock);
	if (!f->contended)
		mutex_unlock(&usb->lock);
	complete(&f->started);
	meter_driver.disconnect(f->intf);
	complete_all(&f->done);
	usb_put_intf(f->intf);
}

/*
 * The reader holds the invocation mutex here. Hand off disconnect, including
 * responsibility for the binding reference, before waiting for contention.
 * The worker owns an interface reference and never touches KUnit resources.
 */
static int meter_start_unplug(struct meter_fixture *f)
{
	usb_get_intf(f->intf);
	f->queued = schedule_work(&f->unplug);
	if (!f->queued) {
		usb_put_intf(f->intf);
		return -EBUSY;
	}
	if (!wait_for_completion_timeout(&f->started, msecs_to_jiffies(2000)))
		return -ETIMEDOUT;
	if (!f->contended ||
	    wait_for_completion_timeout(&f->done, msecs_to_jiffies(20)) ||
	    meter_refs(f) != 2)
		return -EPROTO;
	return 0;
}

/* Only unregistered devices created below have this private release method. */
static int meter_test_control(struct usb_device *dev, u8 endpoint, u8 request,
			      u8 type, u16 value, u16 index, void *data,
			      u16 size, int timeout, gfp_t flags)
{
	struct meter_fixture *f;

	if (dev->dev.release != meter_test_device_release)
		return usb_control_msg_recv(dev, endpoint, request, type, value, index,
					    data, size, timeout, flags);

	f = container_of(dev, struct meter_fixture, udev);
	if (++f->controls != 1 || f->bulks || endpoint || request != 1 ||
	    type != (USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_INTERFACE) ||
	    value || index || size != 2 || timeout != 500 || flags != GFP_KERNEL)
		return -EINVAL;
	/* usb_control_msg_recv reports a short receive as -EREMOTEIO. */
	if (f->control_error)
		return f->control_error;
	*(__le16 *)data = cpu_to_le16(f->status);
	return 0;
}

static int meter_test_bulk(struct usb_device *dev, unsigned int pipe, void *data,
			   int len, int *actual, int timeout)
{
	struct meter_fixture *f;
	int ret;

	if (dev->dev.release != meter_test_device_release)
		return usb_bulk_msg(dev, pipe, data, len, actual, timeout);

	f = container_of(dev, struct meter_fixture, udev);
	if (++f->bulks != 1 || f->controls != 1 || f->control_error ||
	    f->status != 0x0101 || pipe != usb_rcvbulkpipe(dev, 1) ||
	    len != 2 || !actual || timeout != 500)
		return -EINVAL;
	if (f->detach) {
		ret = meter_start_unplug(f);
		if (ret)
			return ret;
	}
	*actual = f->actual;
	*(__le16 *)data = cpu_to_le16(f->sample);
	return f->bulk_error;
}

static int meter_test_init(struct kunit *test)
{
	struct meter_fixture *f;
	struct usb_interface *intf;

	test->priv = NULL;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	intf = kzalloc(sizeof(*intf), GFP_KERNEL);
	f->page = (char *)get_zeroed_page(GFP_KERNEL);
	if (!intf || !f->page) {
		free_page((unsigned long)f->page);
		kfree(intf);
		kfree(f);
		return -ENOMEM;
	}

	device_initialize(&f->udev.dev);
	f->udev.dev.release = meter_test_device_release;
	device_initialize(&intf->dev);
	intf->dev.release = meter_test_interface_release;
	/* Transfer the initial parent reference to the interface. */
	intf->dev.parent = &f->udev.dev;
	f->intf = intf;
	f->id.match_flags = USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_INT_CLASS;
	f->id.idProduct = 0xb10d;
	f->id.bInterfaceClass = USB_CLASS_VENDOR_SPEC;
	f->udev.descriptor.idProduct = cpu_to_le16(0xb10d);
	f->udev.descriptor.bcdDevice = cpu_to_le16(0x0100);
	f->udev.product = "Blood USB Meter v1";
	f->udev.devnum = 7;
	intf->num_altsetting = 1;
	intf->altsetting = &f->alt;
	intf->cur_altsetting = &f->alt;
	f->alt.desc.bInterfaceClass = USB_CLASS_VENDOR_SPEC;
	f->alt.desc.bInterfaceSubClass = 0x42;
	f->alt.desc.bInterfaceProtocol = 1;
	f->alt.desc.bNumEndpoints = 1;
	f->alt.endpoint = &f->ep;
	f->ep.desc.bEndpointAddress = 0x81;
	f->ep.desc.bmAttributes = USB_ENDPOINT_XFER_BULK;
	f->ep.desc.wMaxPacketSize = cpu_to_le16(64);
	f->udev.ep_in[1] = &f->ep;
	f->status = 0x0101;
	f->actual = 2;
	INIT_WORK(&f->unplug, meter_unplug_work);
	init_completion(&f->started);
	init_completion(&f->done);
	test->priv = f;
	return 0;
}

static void meter_test_exit(struct kunit *test)
{
	struct meter_fixture *f = test->priv;

	if (!f)
		return;
	/* show() has unlocked. Join the sole disconnect owner even on timeout. */
	if (f->queued)
		flush_work(&f->unplug);
	else if (usb_get_intfdata(f->intf))
		meter_driver.disconnect(f->intf);
	usb_put_intf(f->intf);
}

static void meter_probe_test(struct kunit *test)
{
	struct meter_fixture *f = test->priv;
	struct usb_interface *intf = f->intf;

	KUNIT_EXPECT_PTR_EQ(test, meter_driver.id_table, NULL);
	KUNIT_EXPECT_EQ(test, usb_match_one_id(intf, &f->id), 1);
	f->udev.descriptor.idVendor = cpu_to_le16(1);
	KUNIT_EXPECT_EQ(test, usb_match_one_id(intf, &f->id), 0);
	f->udev.descriptor.idVendor = 0;

#define REJECT(field, bad) do {							\
	typeof(f->field) saved = f->field;					\
	f->field = (bad);							\
	KUNIT_ASSERT_EQ_MSG(test, meter_driver.probe(intf, &f->id), -ENODEV,	\
			    "accepted " #field);				\
	f->field = saved;							\
	KUNIT_ASSERT_NULL(test, usb_get_intfdata(intf));				\
	KUNIT_ASSERT_EQ(test, meter_refs(f), 1U);				\
} while (0)
	REJECT(id.match_flags, USB_DEVICE_ID_MATCH_DEVICE);
	REJECT(id.idVendor, 1);
	REJECT(id.idProduct, 1);
	REJECT(id.bInterfaceClass, 0);
	REJECT(udev.descriptor.bcdDevice, cpu_to_le16(0x0101));
	REJECT(udev.product, NULL);
	REJECT(udev.product, "Other device");
	REJECT(alt.desc.bInterfaceNumber, 1);
	REJECT(alt.desc.bInterfaceClass, 0);
	REJECT(alt.desc.bInterfaceSubClass, 0);
	REJECT(alt.desc.bInterfaceProtocol, 0);
	REJECT(intf->num_altsetting, 2);
	REJECT(alt.desc.bAlternateSetting, 1);
	REJECT(alt.desc.bNumEndpoints, 0);
	REJECT(alt.desc.bNumEndpoints, 2);
	REJECT(ep.desc.bEndpointAddress, 0x01);
	REJECT(ep.desc.bEndpointAddress, 0x82);
	REJECT(ep.desc.bmAttributes, USB_ENDPOINT_XFER_INT);
	REJECT(ep.desc.wMaxPacketSize, cpu_to_le16(1));
	REJECT(udev.ep_in[1], NULL);
#undef REJECT

	KUNIT_ASSERT_EQ(test, meter_driver.probe(intf, &f->id), 0);
	KUNIT_EXPECT_EQ(test, meter_refs(f), 2U);
	KUNIT_EXPECT_EQ(test, f->controls, 0U);
	KUNIT_EXPECT_EQ(test, f->bulks, 0U);
	meter_driver.disconnect(intf);
	KUNIT_EXPECT_NULL(test, usb_get_intfdata(intf));
	KUNIT_EXPECT_EQ(test, meter_refs(f), 1U);
}

static ssize_t meter_show(struct meter_fixture *f)
{
	f->controls = 0;
	f->bulks = 0;
	f->page[0] = '\0';
	return dev_attr_voltage_uv.show(&f->intf->dev, &dev_attr_voltage_uv, f->page);
}

static void meter_conversion_test(struct kunit *test)
{
	struct meter_fixture *f = test->priv;
	static const struct {
		u16 code;
		const char *text;
	} cases[] = {
		{ 0, "0\n" }, { 1, "1250\n" }, { 0x123, "363750\n" },
		{ 4095, "5118750\n" },
	};
	int i;

	KUNIT_ASSERT_EQ(test, meter_driver.probe(f->intf, &f->id), 0);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		f->sample = cases[i].code;
		KUNIT_EXPECT_EQ(test, meter_show(f), (ssize_t)strlen(cases[i].text));
		KUNIT_EXPECT_STREQ(test, f->page, cases[i].text);
		KUNIT_EXPECT_EQ(test, f->controls, 1U);
		KUNIT_EXPECT_EQ(test, f->bulks, 1U);
	}
}

static void meter_failures_test(struct kunit *test)
{
	struct meter_fixture *f = test->priv;
	static const struct {
		u16 status;
		int control_error;
		int bulk_error;
		int actual;
		u16 sample;
		int expected;
		unsigned int bulks;
	} cases[] = {
		{ 0x0100, 0, 0, 2, 0, -EAGAIN, 0 },
		{ 0x0102, 0, 0, 2, 0, -EPROTO, 0 },
		{ 0x0201, 0, 0, 2, 0, -EPROTO, 0 },
		{ 0x0101, -EREMOTEIO, 0, 2, 0, -EREMOTEIO, 0 },
		{ 0x0101, -ETIMEDOUT, 0, 2, 0, -ETIMEDOUT, 0 },
		{ 0x0101, 0, -EPIPE, 1, 1, -EPIPE, 1 },
		{ 0x0101, 0, -ETIMEDOUT, 0, 0, -ETIMEDOUT, 1 },
		{ 0x0101, 0, 0, 0, 0, -EREMOTEIO, 1 },
		{ 0x0101, 0, 0, 1, 1, -EREMOTEIO, 1 },
		{ 0x0101, 0, 0, 2, 4096, -ERANGE, 1 },
		{ 0x0101, 0, 0, 2, 65535, -ERANGE, 1 },
	};
	int i;

	KUNIT_ASSERT_EQ(test, meter_driver.probe(f->intf, &f->id), 0);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		f->status = cases[i].status;
		f->control_error = cases[i].control_error;
		f->bulk_error = cases[i].bulk_error;
		f->actual = cases[i].actual;
		f->sample = cases[i].sample;
		KUNIT_EXPECT_EQ_MSG(test, meter_show(f), cases[i].expected, "case %d", i);
		KUNIT_EXPECT_STREQ(test, f->page, "");
		KUNIT_EXPECT_EQ(test, f->controls, 1U);
		KUNIT_EXPECT_EQ(test, f->bulks, cases[i].bulks);
	}
}

static void meter_disconnect_test(struct kunit *test)
{
	struct meter_fixture *f = test->priv;
	struct bk_usb *usb;
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, meter_driver.probe(f->intf, &f->id), 0);
	usb = usb_get_intfdata(f->intf);
	KUNIT_ASSERT_NOT_NULL(test, usb);
	KUNIT_ASSERT_EQ(test, meter_refs(f), 2U);
	f->detach = true;
	f->sample = 2;
	ret = meter_show(f);
	KUNIT_ASSERT_TRUE(test, f->queued);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&f->done,
							  msecs_to_jiffies(2000)), 0UL);
	KUNIT_EXPECT_TRUE(test, f->contended);
	KUNIT_EXPECT_EQ(test, ret, 5);
	KUNIT_EXPECT_STREQ(test, f->page, "2500\n");
	KUNIT_EXPECT_NULL(test, usb_get_intfdata(f->intf));
	KUNIT_EXPECT_NULL(test, usb->udev);
	KUNIT_EXPECT_EQ(test, meter_refs(f), 1U);
	KUNIT_EXPECT_EQ(test, meter_show(f), -ENODEV);
	KUNIT_EXPECT_EQ(test, f->controls, 0U);
	KUNIT_EXPECT_EQ(test, f->bulks, 0U);
}

static struct kunit_case meter_cases[] = {
	KUNIT_CASE(meter_probe_test),
	KUNIT_CASE(meter_conversion_test),
	KUNIT_CASE(meter_failures_test),
	KUNIT_CASE(meter_disconnect_test),
	{}
};

static struct kunit_suite meter_suite = {
	.name = "blood-usb-meter",
	.init = meter_test_init,
	.exit = meter_test_exit,
	.test_cases = meter_cases,
};
kunit_test_suite(meter_suite);
