# SPDX-License-Identifier: GPL-2.0-only
ifeq ($(CONFIG_SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST),y)
obj-y += policy.o
blood-object := policy.o
blood-entry := blood_spi_status.bk_spi_status_step_v1
blood-symbol := bk_spi_status_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
