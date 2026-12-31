// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Clock.h"
#include "A840CommandDb.h"
#include "A840Firmware.h"
#include "A840Gx.h"
#include "A840HostBandwidth.h"
#include "A840Startup.h"
#include "A840Slumber.h"

// Single cold attempt. Allocate outside the kernel stack. No board power,
// interrupt ownership or SMMU programming here. The platform must acquire
// those, apply the requested host bandwidth, mask replies, and initialize a
// fresh queue before launch. Clock samples can reject a configuration but
// cannot establish ownership. On any failure the caller owns the unwind.
class A840ColdBoot {
public:
    enum class Stage { Idle, Tables, Mailbox, Platform, Clocks, Firmware, Gmu, Hfi, Voted, Stopping, Asleep };
    struct Image {
        const uint8_t *bytes;
        size_t length;
        A840Firmware::Span cache, dummy;
        A840Firmware::Bus bus;
        uint32_t pageBytes;
        uint64_t log, hfi;
    };
    Stage stage() const { return stage_; }
    A840Firmware::State firmwareState() const { return firmware_.state(); }
    A840GmuInit::State gmuState() const { return gmu_.state(); }
    A840Startup::Step hfiStep() const { return startup_.step(); }
    uint32_t hfiStatus() const { return startup_.status(); }
    const A840Startup &startup() const { return startup_; }
    A840Gx::State gxState() const { return gx_.state(); }
    A840Gx::Error gxError() const { return gx_.error(); }
    A840Slumber::Step stopStep() const { return stop_.step(); }

    // Keep the transport and its shared memory live from launch through
    // shutdown. Only the very same transport may retire the GMU queues.
    template<class Io>
    bool sleep(Io &io, A830Hfi &hfi) {
        if (stage_ != Stage::Voted || &hfi != transport_ || gx_.state() == A840Gx::State::Held)
            return false;
        stage_ = Stage::Stopping;
        if (!stop_.run(io, hfi, gx_)) return false;
        stage_ = Stage::Asleep;
        return true;
    }

    // A840Startup::vote on the transport of the launch, while it runs.
    IOReturn vote(A830Hfi &hfi, uint32_t level) {
        if (stage_ != Stage::Voted || &hfi != transport_) return kIOReturnNotReady;
        return startup_.vote(hfi, level);
    }

    template<class Io, class Work>
    bool withCore(Io &io, Work work) {
        return stage_ == Stage::Voted && gx_.run(io, work);
    }
    // A840Gx::hold and release: the interval outlives its work. sleep()
    // refuses while it is held.
    template<class Io, class Work>
    bool holdCore(Io &io, Work work) {
        return stage_ == Stage::Voted && gx_.hold(io, work);
    }
    template<class Io>
    bool releaseCore(Io &io) {
        return stage_ == Stage::Voted && gx_.release(io);
    }

    template<class Peer>
    bool prepare(const Sm8750CmdDb &db, const A840Profile &profile, const A840ClxInput &clx,
                 Peer &peer, uint32_t ramBytes, uint32_t ipccBytes, A840HostBandwidth &demand) {
        if (stage_ != Stage::Idle) return false;
        stage_ = Stage::Tables;
        A840CommandDb resources{};
        A840HostBandwidth host{};
        if (!a840CommandDb(db, resources) ||
            !a840InitialHostBandwidth(profile, resources.inputs, resources.sh1, host) ||
            !startup_.prepare(profile, resources.inputs, clx)) return false;
        stage_ = Stage::Mailbox;
        if (!qmp_.enable(peer, ramBytes, ipccBytes, startup_.acdMask())) return false;
        demand = host;
        stage_ = Stage::Platform;
        return true;
    }

    template<class Io>
    IOReturn launch(const A840ClockPlan::Sample *clocks, unsigned count, const Image &image, Io &io,
                    A830Hfi &hfi, const A840Startup::FaultIo &irq) {
        if (stage_ != Stage::Platform || !irq.write || !irq.enable || !hfi.freshLinuxQueue(image.hfi))
            return kIOReturnNotReady;
        stage_ = Stage::Clocks;
        using namespace A840ClockPlan;
        if (compare(gmu, clocks, count) != Result::Match || compare(hub, clocks, count) != Result::Match)
            return kIOReturnNotReady;
        stage_ = Stage::Firmware;
        if (!firmware_.load(image.bytes, image.length, image.cache, image.dummy, image.bus,
                            image.pageBytes, image.log, image.hfi)) return kIOReturnIOError;
        stage_ = Stage::Gmu;
        if (!gmu_.start(io, image.pageBytes, image.log, image.hfi, firmware_.coreVersion()))
            return kIOReturnIOError;
        stage_ = Stage::Hfi;
        const auto rc = startup_.sendPrepared(hfi, gmu_, irq, qmp_);
        if (rc == kIOReturnSuccess) {
            transport_ = &hfi;
            stage_ = Stage::Voted;
        }
        return rc;
    }

private:
    friend class A840Controller;
    // Only the controller that observed RSCC sleep can retire this
    // generation. Keep the original tables and acknowledged QMP message.
    void retired() {
        stage_ = Stage::Platform;
        transport_ = nullptr;
        gx_ = {};
        gmu_ = {};
        firmware_.state_ = A840Firmware::State::Idle;
        startup_.step_ = A840Startup::Step::Prepare;
        stop_ = {};
    }
    Stage stage_ = Stage::Idle;
    A840Qmp qmp_{};
    A840Firmware firmware_{};
    A840GmuInit gmu_{};
    A840Startup startup_{};
    A840Gx gx_{};
    A830Hfi *transport_ = nullptr;
    A840Slumber stop_{};
};
