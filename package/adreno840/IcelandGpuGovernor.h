/* SPDX-License-Identifier: MIT */
/* Adapted from yzddmr6/onepluspad-2pro-macos (A830Governor.h) for OPD2513 / Adreno 840. */
#ifndef ICELAND_GPU_GOVERNOR_H
#define ICELAND_GPU_GOVERNOR_H

#include "IcelandGpuPolicy.h"

// The internal display publishes a confirmed flip and its observed fence wait
// in one atomic word. The DCVS thread can skip samples without blocking scanout.
// 48-bit monotonic microseconds span >8 years. Wait is saturated, not wrapped.
struct IcelandGpuDisplayFeedback {
    uint64_t value;

    void publish(uint64_t latchUs, uint32_t waitUs) {
        const uint64_t sample = (latchUs << 16) | (waitUs > 65535u ? 65535u : waitUs);
        __atomic_store_n(&value, sample, __ATOMIC_RELEASE);
    }
    uint64_t read() const { return __atomic_load_n(&value, __ATOMIC_ACQUIRE); }
};

// Single consumer: only the DCVS thread mutates this state. GPU busy time
// measures work; display cadence and fence pressure qualify interactive boosts.
// Submission intervals include idle time and are never charged as render time.
class IcelandGpuGovernor {
public:
    enum : uint32_t { BusyTarget = 600, BusyAlone = 450, BusyFull = 900,
                      Windows = 6, ResumeKhz = 680000 };
    static constexpr uint64_t AloneUs = 70000;

    void reset(uint64_t sample, uint32_t hz) {
        *this = IcelandGpuGovernor{};
        lastSample_ = sample;
        hz_ = hz;
    }
    bool presenting(uint64_t nowUs) const {
        return lastUs_ && nowUs >= lastUs_ && nowUs - lastUs_ <= AloneUs;
    }
    bool interactive() const { return streak_ >= 3; }
    bool display(uint64_t sample, uint64_t nowUs, uint32_t hz) {
        if (hz != hz_) reset(lastSample_, hz);
        if (!presenting(nowUs)) {
            streak_ = 0;
            fencePressure_ = false;
        }
        if (!sample || sample == lastSample_) return false;
        const uint64_t latchUs = sample >> 16;
        if (latchUs > nowUs) return false; // publication raced the clock read
        lastSample_ = sample;
        if (latchUs <= lastUs_ || nowUs - latchUs > AloneUs) return false;
        const uint32_t rate = iceland_gpu::refreshRate(hz, 0);
        const uint64_t periodUs = 1000000u / rate;
        const uint64_t delta = latchUs - lastUs_;
        // Half-rate video at 120 Hz should not sustain an animation boost.
        if (lastUs_ && delta >= periodUs / 2 && delta < periodUs * 3 / 2) {
            if (streak_ < 3) ++streak_;
        } else {
            streak_ = 1;
        }
        lastUs_ = latchUs;
        // Fence wait only measures the blocked portion of the frame. Ignore
        // isolated long stalls, which are not evidence of continuous GPU work.
        const uint32_t waitUs = uint32_t(sample & 65535u);
        fencePressure_ = waitUs >= periodUs / 2 && waitUs <= 2 * periodUs;
        return true;
    }

    // DCVS may poll dozens of times between sparse active samples. Do not
    // let one old peak stay in the max filter until six more jobs arrive.
    // Leave interactive, pending and fence-limited work on the normal path.
    bool balancedQuiet(uint64_t nowUs, uint32_t mode, bool input, bool pending,
                       uint32_t busyPermille, uint32_t smoothedPct) {
        if (mode != 1 || input || pending || interactive() || fencePressure_ ||
            busyPermille > 120) {
            quiet_ = false;
            quietSinceUs_ = 0;
            return false;
        }
        if (!quietSinceUs_ || nowUs < quietSinceUs_) quietSinceUs_ = nowUs;
        // Let the EWMA decay during the same interval as the raw counter.
        if (nowUs - quietSinceUs_ < 80000 || smoothedPct > 15) return false;
        // Drop stale peak votes once, without rearming the resume boost.
        if (!quiet_) {
            for (uint32_t &value : asks_) value = 0;
            quiet_ = true;
        }
        return true;
    }

    uint32_t window(uint64_t nowUs, uint32_t khz, uint32_t busyPermille) {
        const bool shown = presenting(nowUs);
        const uint32_t target = shown ? BusyTarget : BusyAlone;
        uint32_t ask = busyPermille >= BusyFull ? khz * 2 :
                       uint32_t(uint64_t(khz) * busyPermille / target);
        if (shown && fencePressure_ && busyPermille >= 250 && ask < khz + khz / 4)
            ask = khz + khz / 4;
        fencePressure_ = false;
        asks_[next_++ % Windows] = ask;
        uint32_t most = 0;
        for (uint32_t value : asks_) if (value > most) most = value;
        // Consume resume exactly once, after calculating the first active vote.
        if (resuming_ && !quiet_ && most < ResumeKhz) most = ResumeKhz;
        resuming_ = false;
        return most;
    }

    void pause() {
        for (uint32_t &value : asks_) value = 0;
        streak_ = 0;
        fencePressure_ = false;
        resuming_ = true;
    }

private:
    uint32_t asks_[Windows] = {};
    uint64_t lastSample_ = 0, lastUs_ = 0, quietSinceUs_ = 0;
    uint32_t hz_ = 0, next_ = 0, streak_ = 0;
    bool resuming_ = false, fencePressure_ = false, quiet_ = false;
};
#endif
