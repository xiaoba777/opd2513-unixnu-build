// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include "../package/power/IcelandCpuIdlePolicy.h"

static void checkPatchHeaderParity() {
    std::ifstream hdr("package/power/IcelandCpuIdlePolicy.h");
    std::ifstream pat("patches/xnu-12377/iceland-psci-cpuidle.patch");
    assert(hdr.is_open() && pat.is_open());
    std::stringstream hs;
    hs << hdr.rdbuf();
    std::string expected = hs.str();

    std::string line, extracted;
    bool inPolicy = false;
    while (std::getline(pat, line)) {
        if (line == "diff --git a/osfmk/arm64/iceland_cpuidle_policy.h b/osfmk/arm64/iceland_cpuidle_policy.h") {
            inPolicy = true;
            continue;
        }
        if (inPolicy && line.rfind("diff --git ", 0) == 0) break;
        if (inPolicy && !line.empty() && line[0] == '+' && line.rfind("+++ ", 0) != 0) {
            extracted.append(line.substr(1));
            extracted.push_back('\n');
        }
    }
    assert(!extracted.empty());
    assert(extracted == expected);
}

int main() {
    // PSCI support checks (SMC32 sign-extended int32).
    assert(iceland_cpuidle_psci_supported(0x00010000, 0));
    assert(iceland_cpuidle_psci_supported(0x00010001, 3));
    assert(!iceland_cpuidle_psci_supported(0x00000002, 0));
    assert(!iceland_cpuidle_psci_supported(-1, 0));
    assert(!iceland_cpuidle_psci_supported(0x00010001, -1)); // NOT_SUPPORTED

    // OPD2513 live.dts residency constants.
    assert(ICELAND_CPUIDLE_PARAM_RET == 0x4u);
    assert(iceland_cpuidle_residency_us(false) == 560u);
    assert(iceland_cpuidle_residency_us(true) == 686u);

    // Mode gating and canary CPU mask (0x04 = CPU 2 only).
    assert(!iceland_cpuidle_cpu_allowed(ICELAND_CPUIDLE_MODE_OFF, 0u, 2u, false));
    assert(!iceland_cpuidle_cpu_allowed(ICELAND_CPUIDLE_MODE_SECONDARY, 0u, 0u, true));
    assert(iceland_cpuidle_cpu_allowed(ICELAND_CPUIDLE_MODE_SECONDARY, 0u, 2u, false));
    assert(iceland_cpuidle_cpu_allowed(ICELAND_CPUIDLE_MODE_ALL, 0u, 0u, true));
    assert(!iceland_cpuidle_cpu_allowed(ICELAND_CPUIDLE_MODE_ALL, 0x04u, 1u, false));
    assert(iceland_cpuidle_cpu_allowed(ICELAND_CPUIDLE_MODE_ALL, 0x04u, 2u, false));
    assert(!iceland_cpuidle_cpu_allowed(ICELAND_CPUIDLE_MODE_ALL, 0x04u, 32u, false));

    // Entry gating: disabled, debugger rendezvous, quiescing, deadline slack.
    assert(iceland_cpuidle_should_enter(2u, 0u, 1u, false, false, false, false, 1000u, 1560u, 560u));
    assert(!iceland_cpuidle_should_enter(2u, 0u, 1u, false, false, false, false, 1000u, 1559u, 560u));
    assert(!iceland_cpuidle_should_enter(2u, 0u, 1u, false, false, false, false, 1000u, 999u, 560u));
    assert(!iceland_cpuidle_should_enter(2u, 0u, 1u, false, true, false, false, 1000u, 5000u, 560u));
    assert(!iceland_cpuidle_should_enter(2u, 0u, 1u, false, false, true, false, 1000u, 5000u, 560u));
    assert(!iceland_cpuidle_should_enter(2u, 0u, 1u, false, false, false, true, 1000u, 5000u, 560u));

    // Only INVALID_PARAMETERS (-2) disables retention for a CPU.
    assert(iceland_cpuidle_disable_on_err(-2));
    assert(!iceland_cpuidle_disable_on_err(-3)); // DENIED
    assert(!iceland_cpuidle_disable_on_err(-1)); // NOT_SUPPORTED
    assert(!iceland_cpuidle_disable_on_err(0));

    checkPatchHeaderParity();
    std::puts("CpuIdlePolicyTest passed (including XNU patch header parity)");
    return 0;
}
