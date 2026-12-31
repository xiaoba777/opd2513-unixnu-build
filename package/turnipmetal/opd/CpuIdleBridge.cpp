// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The imported Y700 GPU stack uses Y700's cpuidle latency hold:
// Sm8750ScmLock keeps a 1 us exit-latency cap while it owns the secure-call
// lock. OPD's 4K XNU already exports armcpu_psci_idle_hold(bit, hold), and
// iceland_cpuidle_enter consumes the hold mask once
// patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch is in the kernel.
// Every OPD PSCI retention state has an exit latency above 1 us (129/130 us),
// so holding the mask while any GPU request is active satisfies the lock;
// larger requests are conservatively blocked as well.
//
// OPD's USB driver uses bit mask 1u; this bridge owns 2u. Handles preserve
// Y700's API (0-based, -1 when all eight slots are in use), and the bit stays
// set until the last active hold is released.
#include <stdint.h>

extern "C" void armcpu_psci_idle_hold(uint32_t bit, bool hold);
extern "C" int sm8750_cpuidle_latency_hold(uint32_t max_exit_us);
extern "C" void sm8750_cpuidle_latency_release(int handle);

namespace {
constexpr unsigned kSlots = 8;
constexpr uint32_t kHoldBit = 1u << 1;

bool gUsed[kSlots];
uint32_t gActive;
uint32_t gSpin;

inline void takeSpinLock()
{
    while (__atomic_exchange_n(&gSpin, 1u, __ATOMIC_ACQUIRE) != 0) {
    }
}

inline void dropSpinLock()
{
    __atomic_store_n(&gSpin, 0u, __ATOMIC_RELEASE);
}
}

extern "C" int sm8750_cpuidle_latency_hold(uint32_t max_exit_us)
{
    (void)max_exit_us;

    takeSpinLock();
    int handle = -1;
    for (unsigned i = 0; i < kSlots; i++) {
        if (!gUsed[i]) {
            handle = static_cast<int>(i);
            break;
        }
    }
    if (handle < 0) {
        dropSpinLock();
        return -1;
    }
    if (gActive == 0) {
        armcpu_psci_idle_hold(kHoldBit, true);
    }
    gUsed[handle] = true;
    gActive++;
    dropSpinLock();
    return handle;
}

extern "C" void sm8750_cpuidle_latency_release(int handle)
{
    if (handle < 0 || handle >= static_cast<int>(kSlots)) {
        return;
    }

    takeSpinLock();
    if (gUsed[handle]) {
        gUsed[handle] = false;
        gActive--;
        if (gActive == 0) {
            armcpu_psci_idle_hold(kHoldBit, false);
        }
    }
    dropSpinLock();
}
