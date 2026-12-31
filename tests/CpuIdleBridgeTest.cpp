// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>

static uint32_t held_bits;
static unsigned bit_updates;

extern "C" void armcpu_psci_idle_hold(uint32_t bit, bool hold)
{
    if (hold) {
        held_bits |= bit;
    } else {
        held_bits &= ~bit;
    }
    bit_updates++;
}

#include "../package/turnipmetal/opd/CpuIdleBridge.cpp"

int main()
{
    constexpr uint32_t kBridgeBit = 2u;

    assert(held_bits == 0);
    const int first = sm8750_cpuidle_latency_hold(1);
    assert(first == 0);
    assert(held_bits == kBridgeBit);
    assert(bit_updates == 1);

    const int nested = sm8750_cpuidle_latency_hold(2000);
    assert(nested == 1);
    assert(held_bits == kBridgeBit);
    assert(bit_updates == 1);

    sm8750_cpuidle_latency_release(first);
    assert(held_bits == kBridgeBit);
    assert(bit_updates == 1);
    sm8750_cpuidle_latency_release(first);
    assert(held_bits == kBridgeBit);
    sm8750_cpuidle_latency_release(nested);
    assert(held_bits == 0);
    assert(bit_updates == 2);

    sm8750_cpuidle_latency_release(-1);
    sm8750_cpuidle_latency_release(static_cast<int>(kSlots));
    sm8750_cpuidle_latency_release(nested);
    assert(held_bits == 0);
    assert(bit_updates == 2);

    int handles[kSlots];
    for (unsigned i = 0; i < kSlots; i++) {
        handles[i] = sm8750_cpuidle_latency_hold(1);
        assert(handles[i] == static_cast<int>(i));
    }
    assert(held_bits == kBridgeBit);
    assert(bit_updates == 3);
    assert(sm8750_cpuidle_latency_hold(1) == -1);
    assert(bit_updates == 3);
    for (unsigned i = 0; i < kSlots; i++) {
        sm8750_cpuidle_latency_release(handles[i]);
    }
    assert(held_bits == 0);
    assert(bit_updates == 4);

    std::puts("CpuIdle latency hold bridge refcount/polarity check passed");
    return 0;
}
