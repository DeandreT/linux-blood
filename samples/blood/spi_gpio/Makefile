# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_SPI_GPIO) += blood_spi_gpio.o
blood_spi_gpio-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_SPI_GPIO
blood-object := policy.o
blood-entry := blood_spi_gpio.bk_spi_gpio_step_v1
blood-symbol := bk_spi_gpio_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
