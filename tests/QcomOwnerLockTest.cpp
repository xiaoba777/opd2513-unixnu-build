// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>

#include "../package/power/IcelandQcomOwner.h"
#include "../package/turnipmetal/y700/drivers/common/include/Sm8750QmpLock.h"

extern "C" volatile uint32_t sm8750_qmp_owner = 0;
extern "C" volatile uint32_t sm8750_rpmh_drv2_owner = 0;

static unsigned sleep_calls;

static void test_sleep(void *, uint32_t)
{
    sleep_calls++;
}

int main()
{
    /* OPD and Y700 share one QMP word, each with its own tag. */
    assert(iceland_owner_try(&sm8750_qmp_owner, IcelandQmpOwnerTag));
    assert(sm8750_qmp_lock_take(&sm8750_qmp_owner, Sm8750QmpTagA840, test_sleep, nullptr) ==
           IcelandQmpOwnerTag);
    assert(sleep_calls >= Sm8750QmpLockWaitMs);
    assert(sm8750_qmp_lock_give(&sm8750_qmp_owner, Sm8750QmpTagA840) == 0);
    assert(__atomic_load_n(&sm8750_qmp_owner, __ATOMIC_ACQUIRE) == IcelandQmpOwnerTag);
    assert(iceland_owner_give(&sm8750_qmp_owner, IcelandQmpOwnerTag));

    assert(sm8750_qmp_lock_take(&sm8750_qmp_owner, Sm8750QmpTagA840, test_sleep, nullptr) == 0);
    assert(!iceland_owner_try(&sm8750_qmp_owner, IcelandQmpOwnerTag));
    assert(sm8750_qmp_lock_take(&sm8750_qmp_owner, Sm8750QmpTagA840, test_sleep, nullptr) ==
           Sm8750QmpTagA840);
    assert(sm8750_qmp_lock_give(&sm8750_qmp_owner, Sm8750QmpTagA840) == 1);
    assert(__atomic_load_n(&sm8750_qmp_owner, __ATOMIC_ACQUIRE) == 0u);

    /* OPD tags are distinct from the Y700 kernel/GPU tags. */
    assert(IcelandQmpOwnerTag != Sm8750QmpTagKernel);
    assert(IcelandQmpOwnerTag != Sm8750QmpTagA840);
    assert(IcelandQmpOwnerTag != Sm8750QmpTagPower);
    assert(IcelandRpmhOwnerTagWcn != 0x584e5532u); /* XNU2 */
    assert(IcelandRpmhOwnerTagAdsp != IcelandRpmhOwnerTagWcn);
    assert(IcelandRpmhOwnerTagBridge != IcelandRpmhOwnerTagWcn);
    assert(IcelandRpmhOwnerTagBridge != IcelandRpmhOwnerTagAdsp);
    assert(IcelandRpmhOwnerTagWcn != 0x41383430u);  /* A840 */
    assert(IcelandRpmhOwnerTagAdsp != 0x41383430u);
    assert(IcelandRpmhOwnerTagBridge != 0x41383430u);

    assert(iceland_owner_try(&sm8750_rpmh_drv2_owner, IcelandRpmhOwnerTagWcn));
    uint32_t expected = 0u;
    assert(!__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, 0x41383430u, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    assert(expected == IcelandRpmhOwnerTagWcn);
    assert(!iceland_owner_give(&sm8750_rpmh_drv2_owner, IcelandRpmhOwnerTagAdsp));
    assert(__atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE) == IcelandRpmhOwnerTagWcn);
    assert(iceland_owner_give(&sm8750_rpmh_drv2_owner, IcelandRpmhOwnerTagWcn));

    std::puts("QMP/RPMh shared owner tag check passed");
    return 0;
}
