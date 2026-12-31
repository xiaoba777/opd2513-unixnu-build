// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// baldur-gpu-dark-off=1: with the display dark and no job for a while the whole GPU goes off, as y38's runtime suspend has
// it (a6xx_gmu.c:1534-1573): the GMU asleep and in reset, its clocks, the CX power switch and the GPU's own bandwidth vote.
// What is decided here has no hardware in it; BaldurGpuIdle.cpp asks, BaldurGpuPeers.h has the steps.
//
// y38 waits a fraction of a second (adreno_gpu.c:1247, the catalog's inactive_period). Here a way back is a cold start of the
// GMU, some tens of milliseconds of work (y38 loads the image as well unless CX_MISC_TCM_RET_CNTL reads 1; what it reads on this
// board after a GMU ran nobody has measured), so it has to buy seconds: 5 s, twice as long after each rest that a job ended
// within 30 s, 80 s at most, and 5 s again after a longer rest or when the display went dark anew. A program that draws every ten
// seconds in the dark thus wakes the GPU a few times and then no more than about once in a minute and a half.
struct BaldurGpuRest {
    static constexpr uint64_t kSecond = 1000000000;
    // kRetryNs: after an attempt that was put off, twice as long after each further one in a row, kMostNs at most.
    static constexpr uint64_t kQuietNs = 5 * kSecond, kMostNs = 80 * kSecond, kLongNs = 30 * kSecond, kRetryNs = kSecond;
    bool down = false;        // the GPU is off
    uint64_t baseNs = kQuietNs;   // less for a test alone (kern.baldur_gpu.dark_quiet), and then it does not grow
    uint64_t quietNs = kQuietNs;
    uint64_t darkNs = 0;      // since when the display is dark
    uint64_t againNs = 0;     // not before this: something was still under way at the last attempt
    uint64_t retryNs = kRetryNs;
    uint64_t downNs = 0, restedNs = 0;
    uint32_t rests = 0, jobs = 0, refused = 0;   // jobs: of the rests, ended by a job

    void dark(uint64_t now) {
        darkNs = now;
        quietNs = baseNs;
        againNs = 0;
        retryNs = kRetryNs;
    }
    // When the GPU may go, last being its latest activity.
    uint64_t due(uint64_t last) const {
        const uint64_t at = (last > darkNs ? last : darkNs) + quietNs;
        return at > againNs ? at : againNs;
    }
    void later(uint64_t now) {
        againNs = now + retryNs;
        retryNs = retryNs * 2 < kMostNs ? retryNs * 2 : kMostNs;
        ++refused;
    }
    void went(uint64_t now) {
        down = true;
        downNs = now;
        retryNs = kRetryNs;
        ++rests;
    }
    // The time it was off.
    uint64_t came(uint64_t now, bool job) {
        const uint64_t span = now > downNs ? now - downNs : 0;
        down = false;
        restedNs += span;
        jobs += job;
        if (!job || span >= kLongNs || baseNs < kQuietNs) quietNs = baseNs;
        else quietNs = quietNs * 2 < kMostNs ? quietNs * 2 : kMostNs;
        return span;
    }
};

// One way off or back, for the log and the counters.
struct BaldurGpuRestReport {
    const char *step = nullptr;   // where it stopped, null: done
    bool forced = false;          // off by a6xx_gmu_force_off's sequence, the slumber did not get to its end
    // Off: the slumber, then the banks, the vote and CX. Back: CX, the vote and the banks, the GMU, the CP and its interrupt.
    // A step that did not end is 0.
    uint32_t us[4]{};
    // Of a failure: BaldurGpuPlatform.cpp diagnose() (platform, boot stage, translation, HFI step, a byte each), the
    // A840Slumber::Step the slumber stopped at and the A840Controller::Halt of the forced sequence behind it.
    uint32_t diagnosis = 0, slumber = 0, halt = 0;
    // Of a way back: CX_MISC_TCM_RET_CNTL before CX went and when it was back (A840Controller::Kept).
    uint32_t kept[2]{UINT32_MAX, UINT32_MAX};
};
enum class BaldurGpuRestResult : uint8_t {
    Done,
    NotNow,   // nothing was touched
    Stayed,   // all of it is off but CX, which another client may hold: nothing is lost, and nothing much saved
    Failed    // the device is given up and the restart follows
};

// The order of either way without the parts it moves, as BaldurGpuRecover.h has the recovery's: BaldurGpuPeers.h gives them.
// The restart is armed before the first of them and taken back after the last, so one that never returns ends in it too.
//
// Peer:
//   const char *refuses()       why it cannot begin, null if it can; nothing changed
//   bool ahead(), back()        arm the restart; take it back, false: it has begun
//   bool votes()                the bandwidth vote in force goes through once more: both ways need one that does
//   bool broken()               the ring, the submit object or the device was given up
//   void retell()               what was given up while the restart was armed found it armed: say it again
//   bool close(bool &shut)      the ring held shut (shut) and nothing on it
//   bool open()                 and open again
//   bool pause(), resume()      the completion interrupt, its handler and its work drained (false: nothing changed); open for a GPU started anew
//   bool undo()                 open again for the GPU as it was
//   bool fatal()                it has named an error meanwhile
//   bool rest(r), off(stayed)   the GMU asleep; the vote, the clocks and CX off, or CX stayed on
//   bool on(r), start()         CX, the vote, both SMMU banks and the GMU, its times and kept in r; the CP on its empty ring
//   bool whole()                everything as after a start
//   void lose(r, down)          the diagnosis, and the device is given up
//   uint64_t nowUs()
namespace BaldurGpuRestSteps {

template <class Peer> bool over(Peer &p) {
    if (!p.back()) return false;
    if (!p.broken()) return true;
    p.retell();
    return false;
}

template <class Peer> BaldurGpuRestResult down(Peer &p, BaldurGpuRestReport &r) {
    using Result = BaldurGpuRestResult;
    r = {};
    if ((r.step = p.refuses())) return Result::NotNow;
    r.step = "no restart stands behind it";
    if (!p.ahead()) return Result::NotNow;
    const auto failed = [&] {
        p.lose(r, true);
        return Result::Failed;
    };
    r.step = "the bandwidth votes are refused";
    if (!p.votes()) return !p.whole() || !over(p) ? failed() : Result::NotNow;
    bool shut = false;
    r.step = "work is under way";
    if (!p.close(shut)) return (shut && !p.open()) || !over(p) ? failed() : Result::NotNow;
    r.step = "the interrupt does not drain";
    if (!p.pause()) return !p.open() || !over(p) ? failed() : Result::NotNow;
    r.step = "the interrupt named an error";
    if (p.fatal()) return !p.undo() || !p.open() || !over(p) ? failed() : Result::NotNow;
    const uint64_t began = p.nowUs();
    r.step = "slumber";
    const bool rested = p.rest(r);
    const uint64_t slept = p.nowUs();
    r.us[0] = uint32_t(slept - began);
    if (!rested) return failed();
    r.step = "CX off";
    bool stayed = false;
    if (!p.off(stayed)) return failed();
    r.us[1] = uint32_t(p.nowUs() - slept);
    r.step = "the restart has begun";
    if (!over(p)) return failed();
    r.step = stayed ? "CX stayed on" : nullptr;
    return stayed ? Result::Stayed : Result::Done;
}

// False: the device is given up and the restart follows. A shutdown under way arms none; the GPU comes back all the same.
template <class Peer> bool up(Peer &p, BaldurGpuRestReport &r) {
    r = {};
    const bool armed = p.ahead();
    const auto steps = [&] {
        r.step = "power and GMU";
        if (p.broken() || !p.on(r)) return false;
        const uint64_t began = p.nowUs();
        r.step = "CP start";
        if (!p.start()) return false;
        r.step = "interrupt";
        if (!p.resume() || p.fatal()) return false;
        r.step = "ring";
        if (!p.open() || p.broken() || !p.whole()) return false;
        r.us[3] = uint32_t(p.nowUs() - began);
        r.step = "the restart has begun";
        return !armed || over(p);
    };
    if (!steps()) {
        p.lose(r, false);
        return false;
    }
    r.step = nullptr;
    return true;
}

} // namespace BaldurGpuRestSteps
