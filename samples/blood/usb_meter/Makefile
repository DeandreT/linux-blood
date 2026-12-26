# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_USB_METER) += blood_usb_meter.o
blood_usb_meter-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_USB_METER
blood-object := policy.o
blood-entry := blood_usb_meter.bk_usb_meter_step_v1
blood-symbol := bk_usb_meter_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
