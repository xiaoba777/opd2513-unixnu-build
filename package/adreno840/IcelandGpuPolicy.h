// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef ICELAND_GPU_POLICY_H
#define ICELAND_GPU_POLICY_H

#include <stdint.h>

// Host-testable policy. No hardware reads, sleeps, or allocations here.
namespace iceland_gpu {

inline uint32_t clampLevel(uint32_t level, uint32_t lo, uint32_t hi) {
    return level < lo ? lo : (level > hi ? hi : level);
}

inline bool panelRate(uint32_t hz) {
    return hz == 60 || hz == 90 || hz == 120 || hz == 144;
}

inline uint32_t refreshRate(uint32_t live, uint32_t boot) {
    return panelRate(live) ? live : (panelRate(boot) ? boot : 120u);
}

// At most one panel interval while actively presenting. Preserve the longer
// idle timers and wake-on-submit/interaction paths when the display is quiet.
inline uint32_t pollMs(uint32_t mode, bool idle, uint32_t hz, bool presenting,
                       uint64_t idleUs = 160000) {
    // Lowering the clock after sparse work need not slow the next sample.
    if (idle && (mode != 1 || idleUs >= 160000))
        return mode == 0 ? 60u : (mode == 1 ? 16u : 24u);
    const uint32_t normal = mode == 0 ? 16u : (mode == 1 ? 10u : 8u);
    const uint32_t period = 1000u / refreshRate(hz, 0);
    return presenting && period < normal ? period : normal;
}

inline uint32_t effectiveMode(uint32_t selected, bool systemLpm) {
    return selected == 1 && systemLpm ? 0 : selected;
}

struct ThermalLimits {
    int32_t emergency, cpuEmergency, warm, hot, cool, cpuCool;
    uint32_t mode;
};

inline ThermalLimits limitsFor(uint32_t mode, bool manualUnlock) {
    // A manual change affects the die thresholds only. Preserve the mode and battery caps.
    if (manualUnlock) return {1035, 1045, 1030, 1025, 1005, 1030, mode};
    if (mode >= 2)    return {980, 1000, 920, 860, 800, 850, mode};
    if (mode == 0)    return {840, 880, 760, 700, 650, 700, mode};
    return {900, 920, 830, 760, 700, 760, mode};
}

// Values exported as GpuCapReason in the battery registry.
enum CapReason : uint32_t {
    Unrestricted = 0, PowerSave = 1, Balanced = 2,
    GpuHeat = 3, CpuHeat = 4, BatteryHeat = 5, Recovering = 6
};

class ThermalCap {
public:
    ThermalCap(uint32_t lo, uint32_t hi) : low_(lo), high_(hi), current_(hi) {}
    uint32_t level() const { return current_; }
    uint32_t profile(uint32_t mode) const {
        return clampLevel(mode == 0 ? 10u : (mode == 1 ? 16u : high_), low_, high_);
    }
    uint32_t effective(uint32_t mode) const {
        return clampLevel(current_, low_, profile(mode));
    }
    CapReason reason(uint32_t mode) const {
        if (current_ < profile(mode)) return source_;
        if (mode == 0) return PowerSave;
        if (mode == 1) return Balanced;
        return profile(mode) == high_ ? Unrestricted : Balanced;
    }

    // Input units are tenths of a degree C. One call per 500 ms.
    uint32_t sample(int32_t gpu, int32_t cpu, int32_t battery, const ThermalLimits &limits,
                    bool gpuSensor = true) {
        const bool daily = limits.mode < 2;
        const CapReason dieReason = gpuSensor ? GpuHeat : CpuHeat;
        const uint32_t top = profile(limits.mode);
        uint32_t target = high_, step = 1;
        source_ = Recovering;
        if (gpu >= limits.emergency || cpu >= limits.cpuEmergency || battery >= 445) {
            target = ceiling(top, daily ? 6 : 11, 3);
            step = 2;
            source_ = battery >= 445 ? BatteryHeat : (cpu >= limits.cpuEmergency ? CpuHeat : dieReason);
        } else if (gpu >= limits.warm || battery >= 425) {
            target = ceiling(top, daily ? 10 : 14, 2);
            source_ = battery >= 425 ? BatteryHeat : dieReason;
        } else if (gpu >= limits.hot || battery >= 405) {
            target = ceiling(top, daily ? 12 : 16, 1);
            source_ = battery >= 405 ? BatteryHeat : dieReason;
        } else if (gpu > -1000 && cpu > -1000 && battery > -1000 &&
                   gpu <= limits.cool && cpu < limits.cpuCool && battery < 395) {
            if (coolSamples_ < 4) ++coolSamples_;
            if (coolSamples_ >= 4 && current_ < high_) ++current_;
            return current_;
        }
        coolSamples_ = 0;
        // Begin a cut at the active ceiling, not an inaccessible hardware maximum.
        // Never climb on a hot sample, including after changing modes.
        if (current_ > target) {
            if (current_ > top) current_ = top;
            current_ -= current_ - target < step ? current_ - target : step;
        }
        return current_;
    }

    void resetCooling() { coolSamples_ = 0; }

private:
    uint32_t ceiling(uint32_t top, uint32_t nominal, uint32_t drop) const {
        const uint32_t cap = top > drop ? top - drop : low_;
        return clampLevel(nominal, low_, cap > low_ ? cap : low_);
    }
    const uint32_t low_, high_;
    uint32_t current_;
    uint32_t coolSamples_ = 0;
    CapReason source_ = Unrestricted;
};

} // namespace iceland_gpu
#endif
