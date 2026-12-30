# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_MAIL_PROMOTE_KUNIT_TEST) += policy.o
ifdef CONFIG_SAMPLE_BLOOD_MAIL_PROMOTE_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_mail_promote.bk_mail_promote_v1
blood-symbol := bk_mail_promote_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
