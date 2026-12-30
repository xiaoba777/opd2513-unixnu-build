/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * OPD2513 (SM8850P) opt-in PSCI core retention policy.
 * Hardware values verified from OPD2513 factory live.dts (idle-states):
 *   - MEDIUM_OFF_C4 (cores 0-5): "ret", param 0x04, entry 93 us, exit 129 us, min-residency 560 us
 *   - LARGE_OFF_C4  (cores 6-7): "ret", param 0x04, entry 172 us, exit 130 us, min-residency 686 us
 * Core retention ONLY (StateType bit 30 clear, returns inline with context/GIC/timer intact).
 * Cluster (cl5) and subsystem (ss3) states are intentionally excluded.
 *
 * Adapted conceptually from lenzhang/UniXNU-xiaomipad8pro (k27 0061) and
 * bobsixsixsix-boop/legion-y700-macos (arm64-keep-a-cpuidle-level-through-pending-wakeups).
 * Zero kernel headers; compiled identically by XNU (iceland_cpuidle_policy.h) and host tests.
 */
#ifndef ICELAND_CPUIDLE_POLICY_H
#define ICELAND_CPUIDLE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define ICELAND_CPUIDLE_MODE_OFF       0u
#define ICELAND_CPUIDLE_MODE_SECONDARY 1u
#define ICELAND_CPUIDLE_MODE_ALL       2u
#define ICELAND_CPUIDLE_MODE_MAX       2u

#define ICELAND_CPUIDLE_PARAM_RET      0x00000004u
#define ICELAND_CPUIDLE_E_ENTRY_US     93u
#define ICELAND_CPUIDLE_E_EXIT_US      129u
#define ICELAND_CPUIDLE_E_RESIDENCY_US 560u
#define ICELAND_CPUIDLE_P_ENTRY_US     172u
#define ICELAND_CPUIDLE_P_EXIT_US      130u
#define ICELAND_CPUIDLE_P_RESIDENCY_US 686u

/* PSCI DEN0022 5.4.2 error codes (SMC32 returns sign-extended int32). */
#define ICELAND_PSCI_SUCCESS            0
#define ICELAND_PSCI_NOT_SUPPORTED     (-1)
#define ICELAND_PSCI_INVALID_PARAMETERS (-2)
#define ICELAND_PSCI_DENIED            (-3)

static inline bool
iceland_cpuidle_psci_supported(int32_t version, int32_t suspend_features)
{
	/* Require PSCI >= 1.0 (major >= 1) and PSCI_FEATURES(CPU_SUSPEND64) >= 0. */
	return version >= 0x00010000 && suspend_features >= 0;
}

static inline uint32_t
iceland_cpuidle_residency_us(bool is_p_cluster)
{
	return is_p_cluster ? ICELAND_CPUIDLE_P_RESIDENCY_US : ICELAND_CPUIDLE_E_RESIDENCY_US;
}

static inline bool
iceland_cpuidle_cpu_allowed(uint32_t mode, uint32_t cpu_mask, uint32_t cpu_num, bool is_boot_cpu)
{
	if (mode == ICELAND_CPUIDLE_MODE_OFF) {
		return false;
	}
	if (mode == ICELAND_CPUIDLE_MODE_SECONDARY && (is_boot_cpu || cpu_num == 0u)) {
		return false;
	}
	if (cpu_mask != 0u) {
		if (cpu_num >= 32u || (cpu_mask & (1u << cpu_num)) == 0u) {
			return false;
		}
	}
	return true;
}

static inline bool
iceland_cpuidle_fits(uint64_t now_abs, uint64_t deadline_abs, uint64_t min_residency_abs)
{
	return deadline_abs > now_abs && (deadline_abs - now_abs) >= min_residency_abs;
}

static inline bool
iceland_cpuidle_should_enter(
    uint32_t mode,
    uint32_t cpu_mask,
    uint32_t cpu_num,
    bool is_boot_cpu,
    bool disabled,
    bool debugger_sync,
    bool quiescing,
    uint64_t now_abs,
    uint64_t deadline_abs,
    uint64_t min_residency_abs)
{
	if (disabled || debugger_sync || quiescing) {
		return false;
	}
	if (!iceland_cpuidle_cpu_allowed(mode, cpu_mask, cpu_num, is_boot_cpu)) {
		return false;
	}
	return iceland_cpuidle_fits(now_abs, deadline_abs, min_residency_abs);
}

/*
 * Only INVALID_PARAMETERS turns retention off for a CPU: power_state is a DT constant so
 * firmware gives the same answer every time. DENIED and quick wakeup returns keep the level.
 */
static inline bool
iceland_cpuidle_disable_on_err(int64_t psci_rc)
{
	return psci_rc == ICELAND_PSCI_INVALID_PARAMETERS;
}

#endif /* ICELAND_CPUIDLE_POLICY_H */
