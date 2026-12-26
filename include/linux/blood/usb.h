/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_USB_H
#define _LINUX_BLOOD_USB_H

#include <linux/blood/abi.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/usb.h>

#define BK_OP_USB_CONTROL_READ_LE16	BK_OP_USB_BASE
#define BK_OP_USB_BULK_READ_LE16	(BK_OP_USB_BASE + 1)
#define BK_USB_TIMEOUT_MS		500

/* One fixed interface request and one bulk IN pipe per binding. */
struct bk_usb {
	struct mutex lock;
	struct usb_device *udev;
	unsigned int pipe;
	u8 interface;
	u8 request;
};

/* Probe only, before publication. The driver supplies trusted constants. */
static inline int bk_usb_bind(struct bk_usb *usb, struct usb_interface *intf,
			      u8 address, u8 request)
{
	struct usb_host_interface *alt = intf->cur_altsetting;
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_endpoint_descriptor *desc;
	unsigned int pipe;

	if (intf->num_altsetting != 1 || alt->desc.bAlternateSetting ||
	    alt->desc.bNumEndpoints != 1)
		return -ENODEV;

	desc = &alt->endpoint[0].desc;
	if (desc->bEndpointAddress != address || !usb_endpoint_is_bulk_in(desc) ||
	    !usb_endpoint_num(desc) || usb_endpoint_maxp(desc) < sizeof(__le16))
		return -ENODEV;

	pipe = usb_rcvbulkpipe(udev, usb_endpoint_num(desc));
	if (usb_pipe_endpoint(udev, pipe) != &alt->endpoint[0])
		return -ENODEV;

	mutex_init(&usb->lock);
	usb->interface = alt->desc.bInterfaceNumber;
	usb->request = request;
	usb->pipe = pipe;
	usb->udev = usb_get_dev(udev);
	return 0;
}

/* Hold lock across the entire sleepable invocation, including both reads. */
static inline int bk_usb_control_read_le16(struct bk_usb *usb)
{
	__le16 data;
	int ret;

	lockdep_assert_held(&usb->lock);
	if (!usb->udev)
		return -ENODEV;
	ret = usb_control_msg_recv(usb->udev, 0, usb->request,
				   USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_INTERFACE,
				   0, usb->interface, &data, sizeof(data),
				   BK_USB_TIMEOUT_MS, GFP_KERNEL);
	if (ret)
		return ret;
	return le16_to_cpu(data);
}

static inline int bk_usb_bulk_read_le16(struct bk_usb *usb)
{
	__le16 *data;
	int actual, ret;

	lockdep_assert_held(&usb->lock);
	if (!usb->udev)
		return -ENODEV;
	/* Unlike usb_control_msg_recv(), usb_bulk_msg() needs a DMA buffer. */
	data = kmalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	ret = usb_bulk_msg(usb->udev, usb->pipe, data, sizeof(*data), &actual,
			   BK_USB_TIMEOUT_MS);
	if (!ret)
		ret = actual == sizeof(*data) ? le16_to_cpu(*data) : -EREMOTEIO;
	kfree(data);
	return ret;
}

/* Stop and drain callback sources before dropping the binding. */
static inline void bk_usb_unbind(struct bk_usb *usb)
{
	struct usb_device *udev;

	mutex_lock(&usb->lock);
	udev = usb->udev;
	usb->udev = NULL;
	mutex_unlock(&usb->lock);
	usb_put_dev(udev);
}

#endif /* _LINUX_BLOOD_USB_H */
