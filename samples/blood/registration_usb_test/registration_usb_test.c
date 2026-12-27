// SPDX-License-Identifier: GPL-2.0-only
/* Private, unregistered USB topology. Only the HCD supplies simulated data. */
#include <kunit/test.h>
#include <linux/blood/usb.h>
#include <linux/completion.h>
#include <linux/device/driver.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/usb/hcd.h>
#include <linux/workqueue.h>

extern struct usb_driver bk_control_usb_driver;
extern struct usb_driver bk_bulk_usb_driver;
extern u64 bk_control_step_v1(u64 event, u64 reply);
extern u64 bk_bulk_step_v1(u64 event, u64 reply);

struct fixture {
	struct usb_device dev;
	struct usb_device root;		/* topology only, never enumerated */
	struct usb_interface *intf;
	struct usb_host_interface alt;
	struct usb_host_endpoint ep;
	struct usb_driver *driver;
	struct usb_device_id id;
	struct usb_hcd *hcd;
	spinlock_t lock;
	char *page;
	unsigned int submitted;
	unsigned int cancelled;
	u16 word;
	u8 length;
	int status;
	bool stall;
	bool detach;
	bool queued;
	bool contended;
	struct work_struct unplug;
	struct completion done;
};

static bool valid_request(struct fixture *f, struct urb *urb)
{
	const struct usb_ctrlrequest *setup = (const void *)urb->setup_packet;

	if (!usb_urb_dir_in(urb) || !urb->transfer_buffer || urb->transfer_buffer_length != 2)
		return false;
	if (f->driver == &bk_bulk_usb_driver)
		return urb->pipe == usb_rcvbulkpipe(&f->dev, 1) && urb->ep == &f->ep && !setup;
	return urb->pipe == usb_rcvctrlpipe(&f->dev, 0) && urb->ep == &f->dev.ep0 &&
	       setup && setup->bRequestType == (USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_INTERFACE) &&
	       setup->bRequest == 1 && !setup->wValue && !setup->wIndex &&
	       le16_to_cpu(setup->wLength) == 2;
}

/*
 * No DMA, interrupt source or background completion. A stalled URB stays
 * linked until the synchronous USB helper times out and calls dequeue.
 */
static int fixture_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
	struct fixture *f = container_of(urb->dev, struct fixture, dev);
	__le16 data = cpu_to_le16(f->word);
	unsigned long irqflags;
	int ret;

	f->submitted++;
	if (hcd != f->hcd || !valid_request(f, urb) || f->length > sizeof(data))
		return -EINVAL;
	spin_lock_irqsave(&f->lock, irqflags);
	ret = usb_hcd_link_urb_to_ep(hcd, urb);
	if (ret)
		goto out;
	if (f->stall) {
		if (f->detach)
			f->queued = schedule_work(&f->unplug);
		goto out;
	}
	memcpy(urb->transfer_buffer, &data, f->length);
	urb->actual_length = f->length;
	usb_hcd_unlink_urb_from_ep(hcd, urb);
	spin_unlock(&f->lock);
	usb_hcd_giveback_urb(hcd, urb, f->status);
	local_irq_restore(irqflags);
	return 0;
out:
	spin_unlock_irqrestore(&f->lock, irqflags);
	return ret;
}

static int fixture_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
	struct fixture *f = container_of(urb->dev, struct fixture, dev);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&f->lock, flags);
	ret = usb_hcd_check_unlink_urb(hcd, urb, status);
	if (!ret) {
		f->cancelled++;
		usb_hcd_unlink_urb_from_ep(hcd, urb);
	}
	spin_unlock(&f->lock);
	if (!ret)
		usb_hcd_giveback_urb(hcd, urb, status);
	local_irq_restore(flags);
	return ret;
}

const struct hc_driver bk_usb_fixture_hc = {
	.description = "blood-kunit",
	.flags = HCD_USB2,
	.urb_enqueue = fixture_enqueue,
	.urb_dequeue = fixture_dequeue,
};

static void fixture_unplug(struct work_struct *work)
{
	struct fixture *f = container_of(work, struct fixture, unplug);
	struct bk_usb *usb = usb_get_intfdata(f->intf);

	f->contended = !mutex_trylock(&usb->lock);
	if (!f->contended)
		mutex_unlock(&usb->lock);
	f->driver->disconnect(f->intf);
	complete(&f->done);
}

static void controller_release(struct device *dev)
{
	kfree(dev);
}

/*
 * The interface owns the initial device reference. Each release callback
 * owns its allocation, including when kobject release is deferred.
 */
static void fixture_release(struct device *dev)
{
	struct fixture *f = container_of(to_usb_device(dev), struct fixture, dev);
	struct device *controller = f->hcd->self.controller;

	dev_set_drvdata(controller, NULL);
	usb_put_hcd(f->hcd);
	put_device(controller);
	free_page((unsigned long)f->page);
	kfree(f);
}

static void interface_release(struct device *dev)
{
	put_device(dev->parent);
	kfree(to_usb_interface(dev));
}

static void select_driver(struct fixture *f, struct usb_driver *driver)
{
	bool bulk = driver == &bk_bulk_usb_driver;

	f->driver = driver;
	f->dev.product = bulk ? "bk_bulk" : "bk_control";
	f->alt.desc.bInterfaceProtocol = bulk ? 2 : 1;
	f->alt.desc.bNumEndpoints = bulk ? 1 : 0;
	f->alt.endpoint = bulk ? &f->ep : NULL;
	f->dev.ep_in[1] = f->alt.endpoint;
}

static int fixture_init(struct kunit *test)
{
	struct usb_interface *intf;
	struct device *controller;
	struct fixture *f;

	test->priv = NULL;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	intf = kzalloc(sizeof(*intf), GFP_KERNEL);
	f->page = (char *)get_zeroed_page(GFP_KERNEL);
	controller = kzalloc(sizeof(*controller), GFP_KERNEL);
	if (!intf || !f->page || !controller) {
		kfree(controller);
		goto fail;
	}
	device_initialize(controller);
	controller->release = controller_release;
	f->hcd = usb_create_hcd(&bk_usb_fixture_hc, controller, "blood-kunit");
	if (!f->hcd) {
		put_device(controller);
		goto fail;
	}
	/* Never usb_add_hcd(): no bus registration, root hub, or port scan. */
	set_bit(HCD_FLAG_RH_RUNNING, &f->hcd->flags);
	spin_lock_init(&f->lock);
	INIT_WORK(&f->unplug, fixture_unplug);
	init_completion(&f->done);
	device_initialize(&f->dev.dev);
	f->dev.dev.release = fixture_release;
	f->dev.bus = hcd_to_bus(f->hcd);
	f->dev.parent = &f->root;
	f->dev.devnum = 2;
	f->dev.authorized = 1;
	f->dev.can_submit = 1;
	f->dev.state = USB_STATE_CONFIGURED;
	f->dev.speed = USB_SPEED_FULL;
	f->dev.descriptor.bcdDevice = cpu_to_le16(0x0100);
	f->dev.ep_in[0] = &f->dev.ep0;
	f->dev.ep_out[0] = &f->dev.ep0;
	f->dev.ep0.enabled = 1;
	f->dev.ep0.desc.wMaxPacketSize = cpu_to_le16(64);
	INIT_LIST_HEAD(&f->dev.ep0.urb_list);
	f->ep.enabled = 1;
	f->ep.desc.bEndpointAddress = 0x81;
	f->ep.desc.bmAttributes = USB_ENDPOINT_XFER_BULK;
	f->ep.desc.wMaxPacketSize = cpu_to_le16(64);
	INIT_LIST_HEAD(&f->ep.urb_list);
	device_initialize(&intf->dev);
	intf->dev.release = interface_release;
	intf->dev.parent = &f->dev.dev;
	intf->authorized = 1;
	intf->altsetting = &f->alt;
	intf->cur_altsetting = &f->alt;
	intf->num_altsetting = 1;
	f->intf = intf;
	f->alt.desc.bInterfaceClass = USB_CLASS_VENDOR_SPEC;
	f->alt.desc.bInterfaceSubClass = 0x42;
	f->id.match_flags = USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_INT_CLASS;
	f->id.bInterfaceClass = USB_CLASS_VENDOR_SPEC;
	f->length = 2;
	select_driver(f, &bk_control_usb_driver);
	test->priv = f;
	return 0;
fail:
	kfree(intf);
	free_page((unsigned long)f->page);
	kfree(f);
	return -ENOMEM;
}

static void fixture_exit(struct kunit *test)
{
	struct fixture *f = test->priv;

	if (!f)
		return;
	/* All assertions run outside show(). Join even after a failed wait. */
	if (f->queued)
		flush_work(&f->unplug);
	else if (usb_get_intfdata(f->intf))
		f->driver->disconnect(f->intf);
	usb_put_intf(f->intf);
}

static unsigned int refs(struct fixture *f)
{
	return kref_read(&f->dev.dev.kobj.kref);
}

static int probe(struct fixture *f)
{
	return f->driver->probe(f->intf, &f->id);
}

static ssize_t sample(struct fixture *f)
{
	struct attribute *attr = f->driver->dev_groups[0]->attrs[0];
	struct device_attribute *da = container_of(attr, struct device_attribute, attr);

	f->page[0] = '\0';
	return da->show(&f->intf->dev, da, f->page);
}

static void usb_registration_test(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct usb_driver *drivers[] = { &bk_control_usb_driver, &bk_bulk_usb_driver };
	int i;

	for (i = 0; i < ARRAY_SIZE(drivers); i++) {
		struct usb_driver *drv = drivers[i];
		struct attribute *attr;

		KUNIT_ASSERT_NOT_NULL(test, drv->driver.bus);
		KUNIT_EXPECT_STREQ(test, drv->driver.bus->name, "usb");
		KUNIT_ASSERT_PTR_EQ(test, driver_find(drv->name, drv->driver.bus), &drv->driver);
		KUNIT_EXPECT_NULL(test, drv->id_table);
		KUNIT_EXPECT_TRUE(test, drv->no_dynamic_id);
		KUNIT_ASSERT_NOT_NULL(test, drv->driver.dev_groups);
		attr = drv->driver.dev_groups[0]->attrs[0];
		KUNIT_EXPECT_STREQ(test, attr->name, i ? "voltage_uv" : "temperature_mc");
		KUNIT_EXPECT_EQ(test, attr->mode, 0444);
		select_driver(f, drv);
		KUNIT_EXPECT_EQ(test, usb_match_one_id(f->intf, &f->id), 1);
		KUNIT_EXPECT_EQ(test, sample(f), -ENODEV);
		KUNIT_ASSERT_EQ(test, probe(f), 0);
		KUNIT_EXPECT_EQ(test, refs(f), 2U);
		KUNIT_EXPECT_EQ(test, probe(f), -ENODEV);
		drv->disconnect(f->intf);
		KUNIT_EXPECT_EQ(test, refs(f), 1U);
		KUNIT_EXPECT_NULL(test, usb_get_intfdata(f->intf));
	}
	KUNIT_EXPECT_EQ(test, f->submitted, 0U);
}

static void usb_admission_test(struct kunit *test)
{
	struct fixture *f = test->priv;

#define DENY(field, bad) do {						\
	typeof(f->field) saved = f->field;				\
	f->field = (bad);						\
	KUNIT_ASSERT_EQ_MSG(test, probe(f), -ENODEV, #field);		\
	f->field = saved;						\
	KUNIT_ASSERT_NULL(test, usb_get_intfdata(f->intf));		\
	KUNIT_ASSERT_EQ(test, refs(f), 1U);				\
} while (0)
	DENY(dev.bus, NULL);
	DENY(hcd->driver, NULL);
	DENY(dev.descriptor.idVendor, cpu_to_le16(1));
	DENY(dev.descriptor.idProduct, cpu_to_le16(1));
	DENY(id.match_flags, USB_DEVICE_ID_MATCH_DEVICE);
	DENY(intf->num_altsetting, 2);
	DENY(alt.desc.bAlternateSetting, 1);
	DENY(alt.desc.bInterfaceClass, 0);
	DENY(alt.desc.bInterfaceSubClass, 1);
	DENY(alt.desc.bInterfaceProtocol, 2);
	DENY(alt.desc.bNumEndpoints, 1);
	DENY(dev.ep_in[0], NULL);
	DENY(dev.ep0.desc.bmAttributes, USB_ENDPOINT_XFER_INT);
	DENY(dev.ep0.desc.wMaxPacketSize, cpu_to_le16(1));
	select_driver(f, &bk_bulk_usb_driver);
	DENY(alt.desc.bNumEndpoints, 0);
	DENY(alt.desc.bNumEndpoints, 2);
	DENY(ep.desc.bEndpointAddress, 0x01);
	DENY(ep.desc.bEndpointAddress, 0x82);
	DENY(ep.desc.bmAttributes, USB_ENDPOINT_XFER_INT);
	DENY(ep.desc.wMaxPacketSize, cpu_to_le16(1));
	DENY(dev.ep_in[1], NULL);
#undef DENY
	KUNIT_EXPECT_EQ(test, f->submitted, 0U);
}

static void usb_rollback_test(struct kunit *test)
{
	struct fixture *f = test->priv;

	/* Firmware identity is checked after endpoint binding takes its ref. */
	f->dev.product = NULL;
	KUNIT_ASSERT_EQ(test, probe(f), -ENODEV);
	KUNIT_EXPECT_EQ(test, refs(f), 1U);
	KUNIT_EXPECT_EQ(test, sample(f), -ENODEV);
	select_driver(f, &bk_bulk_usb_driver);
	f->dev.descriptor.bcdDevice = cpu_to_le16(0x0101);
	KUNIT_ASSERT_EQ(test, probe(f), -ENODEV);
	KUNIT_EXPECT_EQ(test, refs(f), 1U);
	KUNIT_EXPECT_EQ(test, sample(f), -ENODEV);
	f->dev.descriptor.bcdDevice = cpu_to_le16(0x0100);
	KUNIT_ASSERT_EQ(test, probe(f), 0);
	KUNIT_EXPECT_EQ(test, refs(f), 2U);
	KUNIT_EXPECT_EQ(test, f->submitted, 0U);
}

static void expect_sample(struct kunit *test, u16 word, const char *text)
{
	struct fixture *f = test->priv;
	unsigned int before = f->submitted;

	f->word = word;
	KUNIT_EXPECT_EQ(test, sample(f), (ssize_t)strlen(text));
	KUNIT_EXPECT_STREQ(test, f->page, text);
	KUNIT_EXPECT_EQ(test, f->submitted, before + 1);
}

static void usb_control_test(struct kunit *test)
{
	struct fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, probe(f), 0);
	expect_sample(test, 0, "0\n");
	expect_sample(test, 0x0102, "32250\n");
	expect_sample(test, 0x07ff, "255875\n");
	expect_sample(test, 0xf800, "-256000\n");
	expect_sample(test, 0xffff, "-125\n");
	f->word = 0x0800;
	KUNIT_EXPECT_EQ(test, sample(f), -ERANGE);
	f->word = 0xf7ff;
	KUNIT_EXPECT_EQ(test, sample(f), -ERANGE);
}

static void usb_bulk_test(struct kunit *test)
{
	struct fixture *f = test->priv;

	select_driver(f, &bk_bulk_usb_driver);
	KUNIT_ASSERT_EQ(test, probe(f), 0);
	expect_sample(test, 0, "0\n");
	expect_sample(test, 0x0123, "363750\n");
	expect_sample(test, 4095, "5118750\n");
	f->word = 0x8001;
	KUNIT_EXPECT_EQ(test, sample(f), -EAGAIN);
	f->word = 0x1000;
	KUNIT_EXPECT_EQ(test, sample(f), -ERANGE);
	f->word = 0xffff;
	KUNIT_EXPECT_EQ(test, sample(f), -ERANGE);
}

static void usb_transfer_errors_test(struct kunit *test)
{
	struct fixture *f = test->priv;
	int i;

	for (i = 0; i < 2; i++) {
		select_driver(f, i ? &bk_bulk_usb_driver : &bk_control_usb_driver);
		KUNIT_ASSERT_EQ(test, probe(f), 0);
		f->length = 0;
		KUNIT_EXPECT_EQ(test, sample(f), -EREMOTEIO);
		KUNIT_EXPECT_STREQ(test, f->page, "");
		f->length = 1;
		KUNIT_EXPECT_EQ(test, sample(f), -EREMOTEIO);
		KUNIT_EXPECT_STREQ(test, f->page, "");
		f->status = -EPIPE;
		KUNIT_EXPECT_EQ(test, sample(f), -EPIPE);
		KUNIT_EXPECT_STREQ(test, f->page, "");
		f->length = 2;
		f->status = 0;
		expect_sample(test, 1, i ? "1250\n" : "125\n");
		f->driver->disconnect(f->intf);
	}
}

static void usb_policy_edges_test(struct kunit *test)
{
	struct bk_call call = { .entry = 0x80, .bus = BK_BUS_USB };
	struct bk_request req;
	u64 reply;

	/* Only entry 0x80 may issue the bulk read. */
	call.entry = 0x81;
	KUNIT_EXPECT_EQ(test, bk_bulk_step_v1(bk_event(&call), 0),
			(u64)BK_OP_FAIL << 56 | EPROTO);
	call.entry = 0x80;
	KUNIT_ASSERT_EQ(test, bk_decode(bk_control_step_v1(bk_event(&call), 0), &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_USB_CONTROL_READ_LE16, BK_ROLE_USB, 1, 0));
	bk_resume(&call, &req, 1);
	reply = bk_bulk_step_v1(bk_event(&call), call.reply);
	KUNIT_ASSERT_EQ(test, bk_decode(reply, &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, EPROTO));
	call.pc = 0;
	KUNIT_ASSERT_EQ(test, bk_decode(bk_bulk_step_v1(bk_event(&call), 0), &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_USB_BULK_READ_LE16, BK_ROLE_USB, 1, 0));
	bk_resume(&call, &req, 1);
	reply = bk_control_step_v1(bk_event(&call), call.reply);
	KUNIT_ASSERT_EQ(test, bk_decode(reply, &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, EPROTO));
	call.channel = 1;
	KUNIT_EXPECT_EQ(test, bk_decode(bk_bulk_step_v1(bk_event(&call), call.reply), &req),
			-EPROTO);
}

static void usb_revoke_test(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct bk_usb *old;

	KUNIT_ASSERT_EQ(test, probe(f), 0);
	old = usb_get_intfdata(f->intf);
	KUNIT_ASSERT_NOT_NULL(test, old);
	f->driver->shutdown(f->intf);
	KUNIT_EXPECT_EQ(test, refs(f), 1U);
	KUNIT_EXPECT_EQ(test, sample(f), -ENODEV);
	f->driver->disconnect(f->intf);
	KUNIT_EXPECT_EQ(test, refs(f), 1U);
	KUNIT_EXPECT_EQ(test, sample(f), -ENODEV);
	KUNIT_ASSERT_EQ(test, probe(f), 0);
	/* Direct callback fixture retains old devres until interface release. */
	scoped_guard(mutex, &old->lock) {
		KUNIT_EXPECT_EQ(test, bk_usb_control_read_le16(old), -ENODEV);
	}
	KUNIT_EXPECT_EQ(test, f->submitted, 0U);
	expect_sample(test, 1, "125\n");
}

static void usb_disconnect_test(struct kunit *test)
{
	struct fixture *f = test->priv;
	ssize_t ret;

	select_driver(f, &bk_bulk_usb_driver);
	KUNIT_ASSERT_EQ(test, probe(f), 0);
	f->stall = true;
	f->detach = true;
	ret = sample(f);
	KUNIT_ASSERT_TRUE(test, f->queued);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&f->done, msecs_to_jiffies(2000)), 0UL);
	KUNIT_EXPECT_TRUE(test, f->contended);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, f->cancelled, 1U);
	KUNIT_EXPECT_TRUE(test, list_empty(&f->ep.urb_list));
	KUNIT_EXPECT_EQ(test, refs(f), 1U);
	KUNIT_EXPECT_EQ(test, sample(f), -ENODEV);
	KUNIT_EXPECT_EQ(test, f->submitted, 1U);
}

static struct kunit_case registration_usb_cases[] = {
	KUNIT_CASE(usb_registration_test),
	KUNIT_CASE(usb_admission_test),
	KUNIT_CASE(usb_rollback_test),
	KUNIT_CASE(usb_control_test),
	KUNIT_CASE(usb_bulk_test),
	KUNIT_CASE(usb_transfer_errors_test),
	KUNIT_CASE(usb_policy_edges_test),
	KUNIT_CASE(usb_revoke_test),
	KUNIT_CASE(usb_disconnect_test),
	{}
};

static struct kunit_suite registration_usb_suite = {
	.name = "blood-registration-usb",
	.init = fixture_init,
	.exit = fixture_exit,
	.test_cases = registration_usb_cases,
};
kunit_test_suite(registration_usb_suite);

MODULE_LICENSE("GPL");
