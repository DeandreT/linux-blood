/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_TCG_GUEST_H
#define _LINUX_BLOOD_TCG_GUEST_H

#include <linux/kconfig.h>
#include <asm/cpufeature.h>
#include <asm/cpuid/api.h>

/* Only during sleepable fixture admission. No fallback for hidden CPUID. */
static inline bool bk_tcg_guest(void)
{
	return IS_ENABLED(CONFIG_BLOOD_TCG_FIXTURES) &&
	       boot_cpu_has(X86_FEATURE_HYPERVISOR) &&
	       cpuid_base_hypervisor("TCGTCGTCGTCG", 0) == 0x40000000;
}
#endif
