// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Mappings.h"
#include "A840Translation.h"
#include "A840GpuSpace.h"
#include "A840Irq.h"
#include "A840FaultIrq.h"
#include "A840Catalog.h"
#include "A840Icc.h"
#include "Sm8750Scm.h"

// One cold session. The platform provides serialized non-revocable ownership
// and real power/clock/interrupt readiness. It can withhold a group at any
// step. No resource can be inferred from an unoccupied slot or an address.
class A840Platform final {
public:
    struct Interconnect {
        // Exclusive APSS ACTIVE BCM ownership and completion IRQ (masked
        // at the GIC). Provider guarantees the GPU floor for the session,
        // serializing subsequent changes with this same DRV-2 word.
        void *owner;
        bool (*held)(void *, uint32_t interrupt);
        // Current aggregate without GPU, including existing firmware
        // floors. No sleeping or allocation inside the DRV-2 transaction.
        bool (*others)(void *, A840IccClients &);
        // Publish while still locked. Null removes our client. An uncertain
        // transaction freezes further updates until platform recovery.
        void (*publish)(void *, const A840HostBandwidth *, bool uncertain);
#ifdef ADRENO830_HOST_TEST
        void (*written)(void *, uint32_t, uint32_t);
#endif
    };
    struct Provider {
        A840Mappings::Lease views;
        A840Translation::Lease smmu;
        // Supplies the synchronized GCC/GPUCC lease and a real microsecond
        // delay. This includes parent clocks, rail floors and quiescence
        // at both the start and stop boundaries.
        A840CxIo::Lease clocks;
        // The platform supplies a serialized SCM channel, timing, and
        // explicit permission for this board's single GPU_INIT_REGS call.
        Sm8750ScmOps scm;
        bool (*scmHeld)(void *);
        Interconnect icc;
        // These callbacks take views.context. XNU supplies the controller's
        // real timing and HFI serialization, the host fixture supplies them
        // through this interface.
        bool (*faulted)(void *);
        void (*delay)(void *, uint32_t);
        uint64_t (*nowUs)(void *);
        void (*lock)(void *);
        void (*unlock)(void *);
    };
    enum class State { Idle, Staged, Mailbox, Power, Clocks, Map, Context, Interrupts, Launch,
                       Running, Sleep, Stopping, Stopped, Retain, Off };   // Off: rest() and powerOff(), until powerOn()
    A840Platform() = default;
    A840Platform(const A840Platform &) = delete;
    A840Platform &operator=(const A840Platform &) = delete;

    // No MMIO or IRQ. Keep the backing and validated firmware immutable.
    bool stage(A840Buffers &, A840Tables &, const uint8_t *image, size_t length);
    bool prepare(const Provider &, const A840Catalog &, A840HostBandwidth &out);
    IOReturn powerUp();
    // Apply the host vote after slice readback. Hold CM3 in reset with AO
    // masked and HFI idle until both receivers bind.
    IOReturn launch(const A840Translation::Route &);
    bool withCore(bool (*work)(void *), void *context);
    // A840Controller::probeCore while Running; retained like withCore.
    bool probeCore(const uint32_t *dw, unsigned count, uint32_t *out);
    // While Running: upstream's GPU context brings CB0 up for the GPU and LPAC streams through the translation's programmer
    // (config.programmer is set here), then the launch's one A840Controller::withCp interval; a second call returns false. smmu
    // is A830Cp's route gate (CB0's S2CR read back with every check of gpuRouted) and records the sticky fault status into
    // sticky(). scm is this session's SCM channel while the provider still holds it (scmHeld), else null: the work's only secure
    // calls are the ZAP's PAS 13 sequence (y38 hw_init issues it inside the same OOB interval). A
    // context that fails past its program step, or leaves the platform
    // unhealthy, retains; one refused before it changes nothing. With hold
    // a good interval stays open (A840Controller::withCp): GX and the CP
    // callbacks stay live until handoff() or sleep(). Stop retains afterwards: the CP and CB0 have no teardown.
    using CpWork = bool (*)(void *, const A840Controller::CpIo &, const A830CpSmmu &, Sm8750Scm *scm);
    bool withContext(A840GpuSpace &, NativeAdrenoGpuContextConfig, const uint8_t *sqe, size_t length, CpWork,
                     void *context, bool hold = false);
    bool managed() const { return controller_.managed(); }
    bool cpHeld() const { return controller_.cpHeld(); }
    // Between the successful interval and publication. The published
    // ring and its translation have no teardown.
    bool handoff();
    // Quiesce submissions, completion and policy before halt. Snapshot the
    // final fence afterwards. Only the middle step keeps others from the banks (BaldurGpuCore.h BaldurGpuBanks).
    // The last halt()'s report is the controller's (A840Controller::HaltReport), for the console.
    // Null, or what a power cycle of the GPU lacks: a text for the log.
    const char *cannotRecover() const;
    bool canRecover() const { return !cannotRecover(); }
    const A840Controller::HaltReport &halted() const { return controller_.halted(); }
    bool halt();
    bool restartGmu() { return powerOff() && powerOn(); }
    bool restartCp(CpWork, void *context);
    // baldur-gpu-dark-off: rest() in place of halt() for a GPU with nothing to do, then powerOff(); later powerOn() and
    // restartCp(). Both middle steps as restartGmu(). While Off no register of the GPU, its GMU or its
    // SMMU is reached: everything here refuses but the host's vote for the other clients, and the space's TLB invalidations
    // wait for the way back (BaldurGpuBanks).
    // CX that stays on for a second although all else is well: with stayed given that is said there and is Off like any
    // other, for another client may hold it (it is VOTABLE); without it, for a hang, it is a failure.
    // parkable() before rest(), while the GPU can still go on: powerOff() will take the SMMU's banks as they are.
    bool parkable(uint32_t &differs) { return canRecover() && translation_.parkable(differs); }
    bool rest();
    bool powerOff(bool *stayed = nullptr);
    bool powerOn();
    A840Slumber::Step slumbered() const { return controller_.slumbered(); }
    const A840Controller::Kept &kept() const { return controller_.kept(); }
    // powerOn()'s microseconds: CX and its clocks; the vote and both SMMU banks; the GMU's image, start and tables.
    struct PowerOnUs { uint32_t cx, smmu, gmu; };
    const PowerOnUs &powerOnUs() const { return powerOnUs_; }
    const A840Translation::Sticky &sticky() const { return sticky_; }
    // A840Controller::vote while Running. One caller at a time, and not beside sleep() or stop().
    IOReturn vote(uint32_t level);
    // Same exclusion as vote().
    bool busyTicks(uint64_t &ticks) {
        return state_ == State::Running && controller_.busyTicks(ticks);
    }
    bool busyCounter(bool on) { return state_ == State::Running && controller_.busyCounter(on); }
    // The two raw power words are not an atomic snapshot.
    bool gxPower(uint32_t &rpmh, uint32_t &pwrClk) {
        return state_ == State::Running && controller_.gxPower(rpmh, pwrClk);
    }
    // The host's own bandwidth vote (A840HostBandwidth: SH0, MC0, SH1, ACV) at the lowest row's peak (full false) or
    // the launch's again, while Running. The client stays voted either way: the translation's fault lease and RscIo
    // need voted_, and round 82, which withdrew the vote instead, lost WindowServer at its first submit. While Off the
    // GPU's own demand is not in it, and only what icc.others answers goes out. The same
    // transaction as the launch's, with its outcomes: an uncertain one retains the platform. Same callers as vote().
    bool hostBandwidth(bool full);
    // The host's vote in force (the launch's or the lowest row's, as hostBandwidth left it) sent again with what
    // icc.others answers now: the provider's share for the other clients changed, the GPU's own demand did not. The
    // client stays voted; same outcomes and callers as hostBandwidth.
    bool hostAgain();
    // While work is set the GPU's client asks for the lowest row's peak in the full vote too: the GMU votes for the row itself, and what
    // the others need is icc.others' word. Sends nothing; hostBandwidth(true) and hostAgain() go by it. Same callers.
    void hostWork(bool work) { work_ = work && idle_.peakKbps; }
    bool sleep();
    bool stop();
    bool canRelease() const;
    State state() const { return state_; }
    const A840Translation &translation() const { return translation_; }
    // A840Translation's while Running, 0 otherwise. Before the publish, or with the banks held.
    uint32_t takeGpuFault(uint64_t &far) { return far = 0, state_ == State::Running ? translation_.takeGpuFault(far) : 0; }
    // The one that powerOff() found and cleared, once: true with its address. With the banks released: the core's locks come first.
    bool takeParkedFault(uint64_t &far) {
        far = parkedFar_;
        const bool found = parkedFault_;
        parkedFault_ = false;
        return found;
    }
    A840FaultIrq::Snapshot faults() const { return faults_.snapshot(); }
    const Sm8750SmcResult &initResult() const { return init_; }
    const A840ColdBoot &boot() const { return controller_.boot(); }
    const A840Irq &irq() const { return irq_; }
    void watchFirmware(A840Irq::Wake wake) { irq_.watchFirmware(wake); }
    const A830Hfi &hfi() const { return controller_.hfi(); }
    // What makes healthy() false: 1 the provider reports a fault, 2 the GMU
    // IRQ latched, 4 the SMMU fault IRQ latched, 8 the DRV-2 lease is gone
    // after a vote.
    uint32_t faultSources() const;
    // A840Controller::failed(), which none of those sources shows and which ends the ring's accesses as they do.
    bool controllerFailed() const { return controller_.failed(); }
    // Where the last launch gave up (check 0: it did not), read after it
    // returns: stop() has moved state() and translation() on by then.
    // check: 1-2 a mapping, 3 views or health, 4 preflight, 5 IRQ sources,
    // 6 the DRV-2 view, 7 the vote, 8 fault IRQ, 9 translation, 10 health,
    // 11 boot memory, 12 GMU IRQs, 13 controller launch. vote: where the
    // last bandwidth transaction stopped: Refused its preconditions, Lock
    // the DRV-2 word held elsewhere, Batch no clients or batch, Unsent
    // submit refused before a write, Retain an uncertain submit, Lost the
    // lease or the word gone after one, Complete.
    enum class Vote : uint8_t { None, Refused, Lock, Batch, Unsent, Retain, Lost, Complete };
    struct Failure { uint8_t check; Vote vote; State state; A840Translation::State translation; };
    const Failure &failure() const { return failure_; }

private:
    friend class A840Completion;
    A840Controller::Services services();
    bool initialize();
    struct RscIo;
    bool interconnectHeld() const;
    bool bandwidth(bool add);
    bool bandwidthSurely(bool add);
    A840Translation::Lease faultLease();
    A840Translation::Lease translationLease();
    bool retain();
    bool cpInterval(CpWork, void *context, bool hold = false);
    bool healthy() const;
    bool held(A840Controller::Arena) const;
    IOReturn unwind(IOReturn);
    IOReturn fail(uint8_t check, IOReturn);
    A840Controller controller_;
    A840Translation translation_;
    A840Mappings maps_;
    A840CxIo cxIo_;
    A840Cx cx_;
    Sm8750Scm scm_{};
    Sm8750SmcResult init_{};
    bool secured_ = false;   // that call answered well: once a boot
    A840Irq irq_;
    A840FaultIrq faults_;
    Provider provider_{};
    A840HostBandwidth demand_{}, idle_{};
    bool transact(const A840HostBandwidth &demand, bool add);
    bool voted_ = false, lowered_ = false;   // lowered_: the vote is idle_'s, not demand_'s
    bool work_ = false;                      // hostWork()
    A840Translation::Sticky sticky_{};
    PowerOnUs powerOnUs_{};
    bool cxStayed_ = false;   // powerOff()'s stayed
    bool parkedFault_ = false;
    uint64_t parkedFar_ = 0;
    Vote vote_ = Vote::None;
    Failure failure_{};
    A840Buffers *buffers_ = nullptr;
    const uint8_t *image_ = nullptr;
    size_t length_ = 0;
    State state_ = State::Idle;
};
