// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Which row of the perf table the GPU should be voted to: the start's row
// for a lit contact onset or submit and while work remains outstanding,
// the lowest row after idleNs without activity. Between the two, work picks
// its own row with baldur-gpu-active=1 (BaldurLoad below); without it the
// GMU's busy counter (A840CpStart) is measured only. Until round 81
// the start's row and its bandwidth vote (826 MHz, 16.5 GB/s) stayed for the
// whole boot. A vote that fails ends it: the row in force is then unknown
// (A840Startup::vote), and the next one would be a guess.
struct BaldurGpuIdle {
    enum class Row : uint8_t { High, Low };
    uint64_t idleNs = 0;      // 0: off
    Row row = Row::High;      // the row last voted
    bool stopped = false;     // a vote failed
    uint32_t votes = 0, failures = 0;

    // The row wanted now. lastSubmitNs: the latest submit; outstanding: a fence is not retired.
    Row want(uint64_t nowNs, uint64_t lastSubmitNs, bool outstanding) const {
        return outstanding || lastSubmitNs > nowNs || nowNs - lastSubmitNs < idleNs ? Row::High : Row::Low;
    }
    // True when a vote is due; after it the caller reports voted(ok).
    bool due(uint64_t nowNs, uint64_t lastSubmitNs, bool outstanding) const {
        return idleNs && !stopped && want(nowNs, lastSubmitNs, outstanding) != row;
    }
    // An uncertain GMU row cannot justify keeping a reduced host vote.
    bool hostFull(bool cpuBusy) const { return stopped || row == Row::High || cpuBusy; }
    void voted(Row to, bool ok) {
        ++votes;
        if (ok) row = to;
        else { ++failures; stopped = true; }
    }
};

// Whether the host's low vote counts the display among the other clients (baldur-gpu-dark-bw=1). The display says
// when its timing engines stop and before they start again; the vote at the launch's (the ceiling) covers it either
// way, so only a low vote is ever sent again for it. A low vote that does not count the display while the display
// scans out is the one state to leave at once: the DPU underruns.
struct BaldurGpuDark {
    bool dark = false;   // the display's engines are stopped, as it told
    bool sent = false;   // the low vote in force does not count the display (meaningful while the host's vote is low)

    // A host vote completed at the launch's (low false) or the lowest row's: its others counted the display unless it
    // was dark then.
    void hostVoted(bool low) { sent = low && dark; }
    // The low vote in force disagrees with the display: send it again.
    bool due(bool hostLow, bool stopped) const { return hostLow && sent != dark && (!stopped || !dark); }
    void resent() { sent = dark; }
    // The display scans out (or is about to) under a low vote that does not count it.
    bool starved(bool hostLow) const { return hostLow && sent && !dark; }
};

// baldur-gpu-active=1: which row an active GPU gets, from the share of the time it was busy. The GMU's XOCLK_0 counts busy
// time at 19.2 MHz. The rule is msm_gpu_devfreq's simple_ondemand (y38 msm_gpu_devfreq.c: 50 % up, 10 points of hysteresis),
// kept inside the bandwidth already voted: ceiling is the start's row, and khz(row) is 0 for a row that asks for more
// (A840Startup::activeKhz). The host's vote stays the launch's, so what a lower row saves is the GPU's power alone.
//
// Not below kFloorKhz. The tablet's own Linux skipped 4.5 % of a 120 Hz load's refreshes with a floor of 160 MHz against 0.1
// to 0.4 % with 342 MHz (measured with its clocks at half of what they were called), and nothing here looks again before
// kPeriodMs, twelve refreshes later. A model of this worker (tests/idle_load.cpp) misses none at 461 MHz where an animation
// starts from a light scene, up to 4.2 ms of work per refresh at 826 MHz; at 342 MHz it misses about twelve. The lowest row
// is for the idle vote alone.
struct BaldurLoad {
    static constexpr uint32_t kPeriodMs = 100;     // BaldurGpuIdle.cpp run()
    static constexpr uint32_t kFloorKhz = 578000;
    uint64_t time = 0, ticks = 0;
    bool valid = false;   // time and ticks are of the row in force

    void forget() { valid = false; }

    // The lowest row with that clock, the ceiling when there is none.
    template <class Khz> static uint32_t floor(uint32_t ceiling, Khz khz) {
        for (uint32_t row = 1; row < ceiling; ++row)
            if (khz(row) >= kFloorKhz) return row;
        return ceiling;
    }

    // The row for the time since the last call, current when it is too short to say. The ceiling when the counter says
    // nothing: a first look, one that went back, or one that stood still beside outstanding work (busy, but not counted).
    template <class Khz>
    uint32_t target(uint64_t now, uint64_t busy, uint32_t current, uint32_t ceiling, Khz khz, bool outstanding) {
        const uint64_t span = now - time, delta = busy - ticks;
        if (valid && now >= time && busy >= ticks && span < kPeriodMs * 1000000ULL) return current;
        const bool usable = valid && now > time && busy >= ticks && (delta || !outstanding);
        time = now;
        ticks = busy;
        valid = true;
        if (!usable) return ceiling;
        // 12 ticks per 625 ns. Divide first, then compare the exact
        // proportional target without intermediate kHz truncation.
        const uint64_t total = span / 625 * 12 + span % 625 * 12 / 625;
        if (delta * 5 > total * 2) return ceiling;
        const uint32_t least = floor(ceiling, khz);
        if (delta * 10 > total * 3 && current >= least) return current;
        const __uint128_t demand = __uint128_t(delta) * 100 * khz(current);
        for (uint32_t row = least; row < ceiling; ++row) {
            const uint32_t clock = khz(row);
            if (clock && __uint128_t(total) * 40 * clock >= demand) return row;
        }
        return ceiling;
    }
};

// Who asks for the start's row whatever the counter says: a finger on the screen and kHoldNs after it left (what it started
// still moves), and a frame the display is waiting for (BaldurFenceWait::Late).
struct BaldurBoost {
    static constexpr uint64_t kHoldNs = 800000000;
    uint64_t until = 0;
    bool finger = false;
    void hold(uint64_t now) { if (now + kHoldNs > until) until = now + kHoldNs; }
    bool on(uint64_t now) const { return finger || now < until; }
};

// baldur-gpu-top=MHz: a frame the display waits for gets a row above the start's, and keeps it for kHoldNs after the last such
// frame. A finger alone gets the start's row: scrolls and drags are on time there (docs/baldur-gpu-arguments.md). The GMU has
// all 17 rows since its start, with the CLX and ACD tables that make their clocks real (A840Startup.h; y700
// linux/kernel-y37/NOTES.md), and a row's bandwidth goes with its vote.
//
// It is for animations. What still keeps the display waiting after kBurstNs above the start's row is a load that goes on, a
// game: it gets the start's row until nobody has asked for a quarter of that time. The time spent comes back twice as fast as
// it went, so late frames here and there in a long scroll never run out of it.
//
// The heat takes rows off that top. This tablet's Linux ran a full load for 20 s on each (kernel-y37/NOTES.md): 73 C at
// the end on 902 MHz, 91 C and rising on 1000, the GPU's passive trip of 105 C on 1050 and 1200. Under macOS nothing acts
// on that trip (BaldurThermalTable.h kGpuPassive), so the numbers here leave 10 and 20 C to it; they are choices. A row
// less at each reading of kLessMilliC or more that is not falling, none left at kOffMilliC, one back under kMoreMilliC, all
// under kCoolMilliC. With the battery at its limit (BaldurCpuLimit.h: the shell near 48 C) there is none.
// Without a reading of the last kFreshNs the top lasts kBlindNs of one request: the first answer takes a second.
struct BaldurTop {
    static constexpr int32_t kOffMilliC = 95000, kLessMilliC = 85000, kMoreMilliC = 75000, kCoolMilliC = 65000, kSameMilliC = 1000;
    static constexpr uint64_t kFreshNs = 5000000000, kBlindNs = 3000000000;
    static constexpr uint64_t kBurstNs = 10000000000;
    uint32_t less = 0;         // rows off the top
    int32_t milliC = 0;        // the GPU's hottest zone at the last reading
    bool warm = false;         // the battery is at its limit
    uint64_t readNs = 0;       // the last reading's time, 0 before one
    uint64_t sinceNs = 0;      // since when somebody asks, 0: nobody
    uint64_t spentNs = 0;      // the time above the start's row that has not come back
    uint64_t askedNs = 0;      // the last ask()
    bool wanted = false;       // its answer
    bool spent = false;        // the burst is over

    bool fresh(uint64_t now) const { return readNs && now - readNs < kFreshNs; }
    // rows: how many the top is above the start's.
    void reading(uint64_t now, int32_t value, bool isWarm, uint32_t rows) {
        const bool falls = fresh(now) && value < milliC - kSameMilliC;
        if (value >= kOffMilliC) less = rows;
        else if (value >= kLessMilliC) less += !falls;
        else if (value < kCoolMilliC) less = 0;
        else if (value < kMoreMilliC && less) --less;
        if (less > rows) less = rows;
        milliC = value;
        warm = isWarm;
        readNs = now;
    }
    // At each look; above: the row was above the start's since the last one.
    void ask(uint64_t now, bool wants, bool above) {
        const uint64_t span = now > askedNs ? now - askedNs : 0;
        if (above) spentNs += span;
        else if (!wanted) spentNs = spentNs / 2 > span ? spentNs - 2 * span : 0;
        if (spentNs >= kBurstNs) spent = true;
        else if (spentNs <= kBurstNs / 2) spent = false;
        askedNs = now;
        wanted = wants;
        if (!wants) sinceNs = 0;
        else if (!sinceNs) sinceNs = now;
    }
    // The row a request gets now, from the start's (high) to the top.
    uint32_t row(uint64_t now, uint32_t high, uint32_t top, bool sustained = false) const {
        if (top <= high || warm || (!sustained && spent) || (fresh(now) && milliC >= kOffMilliC) || (!fresh(now) && sinceNs && now - sinceNs >= kBlindNs)) return high;
        return top - high > less ? top - less : high;
    }
};
