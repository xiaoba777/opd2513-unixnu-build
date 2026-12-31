// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840Platform.h"
#include "A840Rsc.h"

// Same word as XNU and other APSS clients. Never use the old board's
// sm8750_rpmh_write_batch path or instantiate a second private lock.
extern "C" volatile uint32_t sm8750_rpmh_drv2_owner;

using Area = A840Mappings::Area;
using Arena = A840Controller::Arena;

bool A840Platform::stage(A840Buffers &buffers, A840Tables &tables,
                         const uint8_t *image, size_t length) {
    if (state_ != State::Idle || !image || length != kFiles[NativeAdrenoFirmwareGmu].length ||
        !translation_.stage(buffers, tables)) return false;
    image_ = image;
    length_ = length;
    buffers_ = &buffers;
    state_ = State::Staged;
    return true;
}

bool A840Platform::healthy() const {
    return provider_.faulted && !provider_.faulted(provider_.views.context) &&
           !irq_.faulted() && !faults_.faulted() && (!voted_ || interconnectHeld());
}

uint32_t A840Platform::faultSources() const {
    return uint32_t(!provider_.faulted || provider_.faulted(provider_.views.context)) |
           uint32_t(irq_.faulted()) << 1 | uint32_t(faults_.faulted()) << 2 |
           uint32_t(voted_ && !interconnectHeld()) << 3;
}

bool A840Platform::held(Arena area) const {
    if (area == Arena::Mailbox) return maps_.mailbox() != nullptr;
    if (!cx_.ready() || !cxIo_.held()) return false;
    if (area == Arena::ColdRead) return state_ == State::Context && maps_.registers() != nullptr;
    return area == Arena::Gpu && maps_.registers() && translation_.active();
}

A840Translation::Lease A840Platform::faultLease() {
    // The context lease alone does not guarantee that the MMIO window
    // remains usable, in particular across a deferred drain on stop.
    return {this, [](void *c, const A840Translation::Route &route) {
        auto &self = *static_cast<A840Platform *>(c);
        const auto &s = self.provider_.smmu;
        // A freshly latched SMMU fault must not block its own syndrome
        // reads. The translation lease additionally checks faults_.active().
        return !self.provider_.faulted(self.provider_.views.context) && !self.irq_.faulted() &&
               self.voted_ && self.interconnectHeld() &&
               self.cx_.ready() && self.cxIo_.held() && self.maps_.smmu() && s.held(s.owner, route);
    }, [](void *c) {
        const auto &s = static_cast<A840Platform *>(c)->provider_.smmu;
        return s.quiet(s.owner);
    }};
}

A840Translation::Lease A840Platform::translationLease() {
    auto lease = faultLease();
    lease.held = [](void *c, const A840Translation::Route &route) {
        auto &self = *static_cast<A840Platform *>(c);
        return self.faults_.active() && self.faultLease().held(c, route);
    };
    return lease;
}

bool A840Platform::retain() {
    // An unhealthy CM3 may still issue DMA. Shut both dispatch gates even
    // when we cannot put the device to sleep or release a single mapping.
    state_ = State::Retain;
    (void)irq_.stop();
    (void)faults_.stop();
    return false;
}

A840Controller::Services A840Platform::services() {
    A840Controller::Services s{};
    s.context = this;
    s.held = [](void *c, Arena a) { return static_cast<A840Platform *>(c)->held(a); };
    s.changeIrq = [](void *c, uint32_t id, bool on) {
        return static_cast<A840Platform *>(c)->irq_.changeIrq(id, on);
    };
    s.faulted = [](void *c) { return !static_cast<A840Platform *>(c)->healthy(); };
#ifdef ADRENO830_HOST_TEST
    s.delay = [](void *c, uint32_t us) {
        const auto &p = static_cast<A840Platform *>(c)->provider_;
        p.delay(p.views.context, us);
    };
    s.nowUs = [](void *c) {
        const auto &p = static_cast<A840Platform *>(c)->provider_;
        return p.nowUs(p.views.context);
    };
    s.lock = [](void *c) {
        const auto &p = static_cast<A840Platform *>(c)->provider_;
        p.lock(p.views.context);
    };
    s.unlock = [](void *c) {
        const auto &p = static_cast<A840Platform *>(c)->provider_;
        p.unlock(p.views.context);
    };
#endif
    return s;
}

bool A840Platform::prepare(const Provider &p, const A840Catalog &catalog, A840HostBandwidth &out) {
    const auto *db = catalog.snapshot();
    if (!db || state_ != State::Staged || !p.views.context || !p.views.held || !p.faulted ||
        !p.smmu.owner || !p.smmu.held || !p.smmu.quiet ||
        !p.icc.owner || !p.icc.held || !p.icc.others || !p.icc.publish ||
        !p.clocks.context || !p.clocks.held || !p.clocks.delay || !p.scmHeld ||
        !p.scm.cookie || !p.scm.now_us || !p.scm.sleep_us || !p.scm.lock || !p.scm.unlock ||
        bool(p.scm.wait) != bool(p.scm.wake)) return false;
#ifdef ADRENO830_HOST_TEST
    if (!p.scm.smc || !p.delay || !p.nowUs || !p.lock || !p.unlock) return false;
#endif
    provider_ = p;
#ifndef ADRENO830_HOST_TEST
    provider_.scm.smc = Sm8750ScmSmcInstruction;
#endif
    if (!healthy() || maps_.acquire(Area::Mailbox, p.views)) return false;
    state_ = State::Mailbox;
    const auto *mail = maps_.mailbox();
    if (!mail || !controller_.prepare(services(), *mail, *db, catalog.profile(), catalog.clx(), out) || !healthy()) {
        // Even a timed-out message can still have reached the AOP. Never
        // send another cold request through this session.
        stop();
        return false;
    }
    demand_ = out;
    // The lowest row's peak for hostBandwidth(false); without one that call refuses.
    A840CommandDb resources{};
    const auto &profile = catalog.profile();
    idle_ = {};
    if (profile.gpuCount && a840CommandDb(*db, resources) &&
        !a840HostBandwidth(resources.inputs, resources.sh1, profile.gpu[0].peakKbps, idle_)) idle_ = {};
    state_ = State::Power;
    return true;
}

IOReturn A840Platform::unwind(IOReturn rc) {
    return stop() ? rc : kIOReturnIOError;
}

IOReturn A840Platform::fail(uint8_t check, IOReturn rc) {
    failure_ = {check, vote_, state_, translation_.state()};
    return unwind(rc);
}

bool A840Platform::initialize() {
    // y38 a6xx_gmu.c:1221-1267,1379-1388 and qcom_scm.c:2019-2030.
    // Run once, with clocks up, before consuming the slice register.
    // Unlike the shared KGSL policy, y38 rejects unsupported calls. No
    // direct fuse writes and no fallback to a different request.
    if (!cx_.ready() || !cxIo_.held() || !healthy() ||
        !provider_.scmHeld(provider_.scm.cookie)) return false;
    // Not after a recovery's power cycle: y38 asks once a boot (GMU_STATUS_SECURE_INIT, a6xx_gmu.c:1229), and its CX goes
    // off at every suspend. The slices are read again before CM3 starts (A840Controller::preflight).
    if (secured_) return true;
    Sm8750ScmInit(&scm_, &provider_.scm);
    constexpr uint32_t request = Sm8750ScmGpuAlwaysEn | Sm8750ScmGpuTsenseEn;
    const auto status = Sm8750ScmGpuInitRegs(&scm_, request, &init_);
    secured_ = status == Sm8750ScmOk && init_.x0 == 0 && init_.calls &&
               provider_.scmHeld(provider_.scm.cookie) && cxIo_.held() && healthy();
    return secured_;
}

IOReturn A840Platform::powerUp() {
    if (state_ != State::Power || !healthy() || !held(Arena::Mailbox)) return kIOReturnNotReady;
    const auto &p = provider_.clocks;
    if (!p.held(p.context) || !provider_.scmHeld(provider_.scm.cookie)) return kIOReturnNotReady;
    auto rc = maps_.acquire(Area::Clocks, provider_.views);
    if (rc) return unwind(rc);
    // The provider's lock of GCC's shared vote word, when it has one (BaldurGpuPlatform.cpp: sm8750_gcc_vote_owner).
    bool (*const shared)(void *, bool) = [](void *c, bool take) {
        const auto &p = static_cast<A840Platform *>(c)->provider_.clocks;
        return p.shared(p.context, take);
    };
    const A840CxIo::Lease lease{this, [](void *c) {
        auto &self = *static_cast<A840Platform *>(c);
        const auto &p = self.provider_.clocks;
        return self.maps_.clocks() && p.held(p.context);
    }, [](void *c, uint32_t us) {
        const auto &p = static_cast<A840Platform *>(c)->provider_.clocks;
        return p.delay(p.context, us);
    }, p.shared ? shared : nullptr};
    const auto *views = maps_.clocks();
    if (!views || !cxIo_.bind(*views, lease) || !healthy() || !cx_.start(cxIo_)) {
        if (cx_.retained()) { retain(); return kIOReturnIOError; }
        return unwind(kIOReturnNotReady);
    }
    if (!initialize()) {
        retain();
        return kIOReturnIOError;
    }
    state_ = State::Clocks;
    return kIOReturnSuccess;
}

bool A840Platform::interconnectHeld() const {
    const auto &icc = provider_.icc;
    return maps_.apps() && icc.held(icc.owner, BaldurGpuBoard::appsRscIrq);
}

struct A840Platform::RscIo {
    static constexpr uint32_t tag = 0x41383430; // A840
    A840Platform &p;
    static void barrier() {
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    }
    bool held() const {
        return __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE) == tag &&
               p.cxIo_.held() && p.healthy() && (p.voted_ || p.interconnectHeld());
    }
    bool read(uint32_t off, uint32_t &v) {
        const auto *m = p.maps_.apps();
        if (!m || (off & 3) || off >= m->bytes ||
            (off < BaldurGpuBoard::appsTcsOffset && off != 0 && off != 12)) return false;
        v = m->data[off / 4];
        barrier();
        return true;
    }
    bool write(uint32_t off, uint32_t v) {
        const auto *m = p.maps_.apps();
        const auto base = BaldurGpuBoard::appsTcsOffset;
        // Only TCS0 plus its IRQ enable and acknowledge. Forbid writes
        // to other active slots even if the transaction code changes.
        if (!m || (off & 3) || off < base || off >= base + A840Tcs::stride ||
            off == base + 4 || (off == base + 8 && v != 1)) return false;
        m->data[off / 4] = v;
        barrier();
#ifdef ADRENO830_HOST_TEST
        const auto &icc = p.provider_.icc;
        if (icc.written) icc.written(icc.owner, off, v);
#endif
        return true;
    }
    bool delay(uint32_t us) {
        const auto &clk = p.provider_.clocks;
        return clk.delay(clk.context, us);
    }
};

bool A840Platform::bandwidth(bool add) {
    vote_ = Vote::Refused;
    if (voted_ == add) return false;
    // The launch's size, also where work_ asks for less: with that the way back took 53 ms instead of 27. The worker sends the other one
    // in its next look (BaldurGpuIdle.cpp startsAgain).
    if (!transact(demand_, add)) return false;
    voted_ = add;
    if (!add) lowered_ = false;
    return true;
}

// On the way off and back there is no later look that asks again. A refusal has sent nothing, and the lock or a slot can be another's.
bool A840Platform::bandwidthSurely(bool add) {
    for (uint32_t waited = 0;; waited += vote_ == Vote::Lock ? 210000 : 10000) {   // a try waits 200 ms for the lock itself
        if (bandwidth(add)) return true;
        if ((vote_ != Vote::Lock && vote_ != Vote::Unsent) || waited >= 1000000 ||
            !provider_.clocks.delay(provider_.clocks.context, 10000)) return false;
    }
}

bool A840Platform::hostBandwidth(bool full) {
    if (state_ == State::Off) return hostAgain();
    if (state_ != State::Running || !voted_ || !idle_.peakKbps) return false;
    if (full != lowered_) return true;
    vote_ = Vote::Refused;
    if (!transact(full && !work_ ? demand_ : idle_, true)) return false;
    lowered_ = !full;
    return true;
}

bool A840Platform::hostAgain() {
    if (state_ != State::Off && (state_ != State::Running || !voted_)) return false;
    vote_ = Vote::Refused;
    if (state_ == State::Off) return transact(demand_, false);
    return transact(lowered_ || work_ ? idle_ : demand_, true);
}

// One DRV-2 transaction for the GPU's client at this demand (add) or without it. False: nothing sent, or an uncertain
// outcome, which has retained the platform.
bool A840Platform::transact(const A840HostBandwidth &demand, bool add) {
    if (!interconnectHeld() || !cxIo_.held() || !healthy()) return false;
    vote_ = Vote::Lock;
    uint32_t expected = 0;
    auto *word = &sm8750_rpmh_drv2_owner;
    // The kernel's own ACTIVE transfers (sm8750_rpmh.h, sm8850-rpmh-w) hold the word for one transaction, 100 ms at
    // most and its cleanup: wait that out, a millisecond at a time, before calling the word another owner's.
    for (uint32_t waited = 0;; waited += 1000) {
        expected = 0;
        if (__atomic_compare_exchange_n(word, &expected, RscIo::tag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        if (waited >= 200000 || !provider_.clocks.delay(provider_.clocks.context, 1000)) return false;
    }
    vote_ = Vote::Batch;
    RscIo io{*this};
    const auto &icc = provider_.icc;
    A840IccClients others{};
    A840IccBatch batch{};
    using Result = A840Rsc::Result;
    Result result = Result::Refused;
    if (io.held() && icc.others(icc.owner, others) && a840IccBatch(demand, others, add, batch)) {
        result = A840Rsc::submit(io, batch);
        vote_ = result == Result::Refused ? Vote::Unsent :
                result == Result::Retain ? Vote::Retain : Vote::Complete;
    }
    // Keep the exclusive lease on any uncertain outcome, never the
    // shared transaction lock. Another client's tag must not be cleared.
    const bool intact = io.held();
    if (result != Result::Refused && __atomic_load_n(word, __ATOMIC_ACQUIRE) == RscIo::tag) {
        const bool uncertain = !intact || result != Result::Complete;
        icc.publish(icc.owner, (add || uncertain) ? &demand : nullptr, uncertain);
    }
    expected = RscIo::tag;
    if (!__atomic_compare_exchange_n(word, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ||
        !intact || result == Result::Retain) {
        if (result != Result::Retain) vote_ = Vote::Lost;
        return retain();
    }
    return result == Result::Complete;
}

IOReturn A840Platform::launch(const A840Translation::Route &route) {
    if (state_ != State::Clocks || !healthy() || !held(Arena::Mailbox) || !cxIo_.held())
        return kIOReturnNotReady;
    failure_ = {};
    vote_ = Vote::None;
    state_ = State::Map;
    auto rc = maps_.acquire(Area::Smmu, provider_.views);
    if (rc) return fail(1, rc);
    rc = maps_.acquire(Area::Registers, provider_.views);
    if (rc) return fail(2, rc);
    state_ = State::Context;
    const auto *mmu = maps_.smmu();
    const auto *regs = maps_.registers();
    if (!mmu || !regs || !healthy()) return fail(3, kIOReturnNotReady);
    if (!controller_.preflight(*regs)) return fail(4, kIOReturnNotReady);
    if (!A840Irq::coldSources(*regs)) return fail(5, kIOReturnNotReady);
    // y38 a6xx_gmu.c:1379-1395. The APSS vote follows the initial
    // slice check and must complete before enabling the GMU IRQ.
    rc = maps_.acquire(Area::Apps, provider_.views);
    if (rc) return fail(6, rc);
    if (!bandwidth(true)) return fail(7, kIOReturnNotReady);
    if (!faults_.bind(*mmu, route, faultLease())) return fail(8, kIOReturnNotReady);
    if (!translation_.install(*mmu, route, translationLease())) return fail(9, kIOReturnNotReady);
    state_ = State::Interrupts;
    A840Controller::Memory memory{};
    if (!healthy() || !held(Arena::Gpu)) return fail(10, kIOReturnNotReady);
    if (!buffers_->memory(image_, length_, memory)) return fail(11, kIOReturnNotReady);
    if (!irq_.bind(*regs, services())) return fail(12, kIOReturnNotReady);

    state_ = State::Launch;
    rc = controller_.launch(*regs, memory);
    if (rc || !healthy() || !held(Arena::Gpu)) {
        // CM3 could already be fetching from DDR. Keep every lease and
        // mapping and reservation for a platform recovery sequence.
        failure_ = {13, vote_, state_, translation_.state()};
        retain();
        return rc ? rc : kIOReturnIOError;
    }
    state_ = State::Running;
    return kIOReturnSuccess;
}

bool A840Platform::withCore(bool (*work)(void *), void *context) {
    if (state_ != State::Running) return false;
    if (!healthy() || !held(Arena::Gpu)) return retain();
    const bool ok = controller_.withCore(work, context);
    if (!healthy() || !held(Arena::Gpu)) return retain();
    return ok;
}

bool A840Platform::probeCore(const uint32_t *dw, unsigned count, uint32_t *out) {
    if (state_ != State::Running) return false;
    if (!healthy() || !held(Arena::Gpu)) return retain();
    const bool ok = controller_.probeCore(dw, count, out);
    if (!healthy() || !held(Arena::Gpu)) return retain();
    return ok;
}

bool A840Platform::withContext(A840GpuSpace &space, NativeAdrenoGpuContextConfig config, const uint8_t *sqe,
                               size_t length, CpWork work, void *context, bool hold) {
    if (state_ != State::Running || !work) return false;
    if (!healthy() || !held(Arena::Gpu)) return retain();
    // One per launch: no programmer once CB0 has an owner or was offered.
    config.programmer = translation_.gpuProgrammer();
    if (!config.programmer) return false;
    // Past the program step the context routed CB0 and has no teardown:
    // the translation retains it (A840Translation::gpu()).
    if (space.build(config, sqe, length))
        return translation_.gpu() == A840Translation::Gpu::None ? false : retain();
    if (!healthy() || !held(Arena::Gpu)) return retain();
    return cpInterval(work, context, hold);
}

bool A840Platform::cpInterval(CpWork work, void *context, bool hold) {
    struct Call {
        A840Platform &self;
        CpWork work;
        void *context;
    } call{*this, work, context};
    const bool ok = controller_.withCp([](void *p, const A840Controller::CpIo &io) {
        auto &c = *static_cast<Call *>(p);
        const A830CpSmmu smmu{&c.self,
            [](void *q, uint32_t *s2cr) {
                return static_cast<A840Platform *>(q)->translation_.gpuRouted(s2cr) ? kIOReturnSuccess
                                                                                    : kIOReturnNotReady;
            },
            [](void *q) {
                auto &self = *static_cast<A840Platform *>(q);
                self.sticky_ = self.translation_.sticky();
            }};
        auto &host = c.self.provider_;
        return c.work(c.context, io, smmu, host.scmHeld(host.scm.cookie) ? &c.self.scm_ : nullptr);
    }, &call, hold);
    if (!healthy() || !held(Arena::Gpu)) return retain();
    return ok;
}

bool A840Platform::handoff() {
    uint32_t s2cr;
    return state_ == State::Running && controller_.cpHeld() && healthy() &&
           translation_.gpuRouted(&s2cr) && controller_.handoff();
}

IOReturn A840Platform::vote(uint32_t level) {
    if (state_ != State::Running || !healthy()) return kIOReturnNotReady;
    const IOReturn rc = controller_.vote(level);
    return rc == kIOReturnSuccess && !healthy() ? kIOReturnIOError : rc;
}

const char *A840Platform::cannotRecover() const {
    return !A840Controller::recovery ? "it was not granted before the start"
         : state_ != State::Running ? "the platform does not run"
         : !cx_.ownsCx() ? "CX was on before this driver, whose vote then cannot turn it off"
         : !managed() ? "the CP is still held"
         : !healthy() ? "a fault is latched"
         : !held(Arena::Gpu) ? "the translation is not this driver's"
         : !voted_ ? "there is no bandwidth vote"
         : !maps_.smmu() ? "the SMMU is not mapped"
         : !maps_.registers() ? "the registers are not mapped" : nullptr;
}

bool A840Platform::halt() {
    if (!canRecover() || (lowered_ && !hostBandwidth(true))) return false;
    if (!controller_.halt() || controller_.interruptsActive() || !healthy()) return retain();
    state_ = State::Sleep;
    return true;
}

bool A840Platform::rest() {
    if (!canRecover()) return false;
    if (!controller_.rest() || controller_.interruptsActive() || !healthy()) return retain();
    state_ = State::Sleep;
    return true;
}

bool A840Platform::powerOff(bool *stayed) {
    if (state_ != State::Sleep || controller_.interruptsActive()) return false;
    cxStayed_ = false;
    // A job that reads or writes where nothing is sets CB0's fault bits again as fast as the worker clears them, and park() refuses a
    // bank that has any. Both ways here have GX off: nothing sets them any more. Whose they are is for the caller to say afterwards.
    if (uint64_t far = 0; translation_.takeGpuFault(far)) {
        parkedFault_ = true;
        parkedFar_ = far;
    }
    if (!maps_.smmu() || !maps_.registers() || !healthy() || !translation_.park() || !faults_.finish() || !healthy()) return retain();

    state_ = State::Stopping;
    if (!bandwidthSurely(false) || !cx_.stop(cxIo_)) return retain();
    // y38 a8xx_recover waits up to one second on the CX power domain.
    // Never reacquire the vote until the hardware reports OFF.
    const auto &clk = provider_.clocks;
    const uint64_t start = controller_.nowUs();
    for (;;) {
        uint32_t status;
        if (!healthy() || !cxIo_.held() ||
            !cxIo_.read(A840Cx::Space::Gpucc, A840ClockPlan::cxStatus, status) ||
            status == UINT32_MAX) return retain();
        if (!(status & (1u << 31))) break;
        // a8xx_recover's 1000 ms bound, one IOSleep tick (BaldurGpuPlatform.cpp sleepUs).
        if (controller_.nowUs() - start >= 1000000) {
            if (!stayed) return retain();
            cxStayed_ = true;
            break;
        }
        if (!clk.delay(clk.context, 1000)) return retain();
    }
    if (stayed) *stayed = cxStayed_;
    state_ = State::Off;
    return true;
}

bool A840Platform::powerOn() {
    if (state_ != State::Off || controller_.interruptsActive()) return false;
    const auto *mmu = maps_.smmu();
    const auto *regs = maps_.registers();
    if (!mmu || !regs || !healthy()) return retain();
    powerOnUs_ = {};
    uint64_t at = controller_.nowUs();
    const auto lap = [&](uint32_t &us) {
        const uint64_t now = controller_.nowUs();
        us = uint32_t(now - at);
        at = now;
    };
    if (!cx_.restart(cxIo_, cxStayed_) || !initialize()) return retain();
    lap(powerOnUs_.cx);
    state_ = State::Context;
    if (!controller_.preflight(*regs) || !A840Irq::coldSources(*regs) || !bandwidthSurely(true)) return retain();
    if (!faults_.bind(*mmu, translation_.route_, faultLease()) || !translation_.resume()) return retain();
    lap(powerOnUs_.smmu);
    state_ = State::Launch;
    A840Controller::Memory memory{};
    if (!healthy() || !held(Arena::Gpu) || !buffers_->memory(image_, length_, memory) ||
        controller_.launch(*regs, memory) || !healthy()) return retain();
    lap(powerOnUs_.gmu);
    return true;
}

bool A840Platform::restartCp(CpWork work, void *context) {
    if (state_ != State::Launch || !work || !held(Arena::Gpu) || !healthy()) return false;
    state_ = State::Running;
    if (!cpInterval(work, context, true) || !handoff() || !healthy()) return retain();
    return true;
}

bool A840Platform::sleep() {
    if (state_ != State::Running || controller_.managed()) return false;
    state_ = State::Sleep;
    // A held interval ends first: A840ColdBoot::sleep refuses it.
    if (controller_.cpHeld() && !controller_.releaseCp()) return retain();
    if (!healthy() || !controller_.sleep() || controller_.interruptsActive() || !healthy())
        return retain();
    state_ = State::Stopping;
    return stop();
}

bool A840Platform::stop() {
    if (state_ == State::Retain) return retain();
    if (state_ == State::Sleep || state_ == State::Launch) return false;
    if (state_ == State::Running) return sleep();
    state_ = State::Stopping;
    if (!irq_.stop()) return false;
    if (!translation_.stop([](void *c) {
            auto &self = *static_cast<A840Platform *>(c);
            return self.healthy() && self.faults_.finish() && self.healthy();
        })) {
        if (!healthy() || !translation_.active()) return retain();
        return false;
    }
    if (!faults_.finish()) return retain();
    if (cx_.ready()) {
        // The clock owner attests quiescence through this point. Never
        // lower a vote with an uncertain device state or a lost mapping.
        if (!healthy() || !cxIo_.held()) return retain();
        if (!provider_.smmu.quiet(provider_.smmu.owner)) return false;
        if (voted_ && !bandwidth(false)) return retain();
        if (!cx_.stop(cxIo_)) return retain();
    }
    maps_.releaseAll();
    state_ = State::Stopped;
    return true;
}

bool A840Platform::canRelease() const {
    return (state_ == State::Idle || state_ == State::Staged || state_ == State::Stopped) &&
           !voted_ && !cx_.ready() && !cx_.retained() && irq_.canRelease() && faults_.canRelease() &&
           translation_.canRelease();
}
