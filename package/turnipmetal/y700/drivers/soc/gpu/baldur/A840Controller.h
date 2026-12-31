// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840ColdBoot.h"
#include "../Sm8750Gpu/adreno830/A830Cp.h"

// One non-copyable cold-boot session. Allocate off the kernel stack. The
// platform owns all mappings, CPU spans and IRQ registrations until power
// is safely removed, including after an error. It serializes these entries
// with jobs and recovery. Nothing here creates a mapping or seizes a domain.
class A840Controller {
public:
    using W = A840Windows;
    using Span = A840Firmware::Span;
    enum class Arena { Mailbox, ColdRead, Gpu };
    struct Mapping { uint64_t physical; volatile uint32_t *data; size_t bytes; };
    struct Mailbox { Mapping qmp, ipcc; };
    // Only the approved subranges are used. Supply Device mappings sliced
    // to these logical extents even when a CPU page is larger.
    // gx: A840Windows::gx only, read while A840Gx holds GX on (probeCore,
    // withCp); A840Windows::cp also written inside withCp. After handoff
    // this interface retains only the fenced WPTR write. A840Completion
    // separately holds INT_0_STATUS and INT_CLEAR_CMD under KEEPALIVE.
    // Exclusive halt revokes WPTR before using SQE and the GBIF halt pair.
    // gdsc: the GX power switch's two words, and with it the rest of the RSCC up to its last TCS status, only with
    // recovery. Without it nothing else is mapped than before there was one, and halt() refuses.
    struct Registers { Mapping tcm, cx, ao, gbif, rscc, clocks, misc, gx, gxHigh, gdsc; };
    // baldur-gpu-recover=1, granted (BaldurGpuWatch.h parts()): set once, before the first layout(). Defined in A840Controller.cpp:
    // clang gives an inline variable internal linkage in a kext (-fapple-kext), one copy for each source file.
    static bool recovery;
    // baldur-gpu-rings=2, granted: handoff() also keeps the six words with which the CP is asked to change rings (A840Windows::contextSwitch).
    // Set as recovery.
    static bool switching;
    struct Memory {
        const uint8_t *image;
        size_t length;
        Span cache, dummy, queue;
        uint32_t pageBytes;
        uint64_t logIova, hfiIova;
    };
    struct Services {
        void *context;
        // A positive answer requires an exclusive, non-revocable lease for
        // this operation. ColdRead permits only powered clock, retention and
        // slice readback. For Gpu that includes the platform power sequence,
        // clocks, IRQs, bandwidth and installed, cache-coherent GMU mappings.
        bool (*held)(void *, Arena);
        // Handlers installed but disabled on entry. Record faults before
        // acknowledging them. Synchronize in-flight handlers on disable.
        bool (*changeIrq)(void *, uint32_t, bool);
        bool (*faulted)(void *); // same monotonic latch for both IRQ handlers
        void (*delay)(void *, uint32_t);
        uint64_t (*nowUs)(void *);
        void (*lock)(void *);
        void (*unlock)(void *);
    };
    A840Controller() = default;
    A840Controller(const A840Controller &) = delete;
    A840Controller &operator=(const A840Controller &) = delete;
    static Registers layout(); // physical addresses and lengths only

    bool prepare(const Services &, const Mailbox &, const Sm8750CmdDb &, const A840Profile &,
                 const A840ClxInput &, A840HostBandwidth &);
    bool preflight(const Registers &);
    // Only after the returned bandwidth was applied and CM3 is held in reset.
    IOReturn launch(const Registers &, const Memory &);
    bool withCore(bool (*work)(void *), void *context);
    // One GX interval (A840Gx, once per launch) that only reads: each of
    // count GPU dwords through A840Windows::gx, gbif or gmu, in order. True
    // only if GX was held and released cleanly and every read completed.
    bool probeCore(const uint32_t *dw, unsigned count, uint32_t *out);
    // The A830Cp and NativeAdrenoRing callbacks, GPU dwords. They answer
    // during withCp's interval: reads through A840Windows::gx, gbif or
    // gmu; writes through A840Windows::cp and GBIF_HALT. fence_status reads
    // AHB_FENCE_STATUS and never clears it. No MMIO lock: nothing else
    // moves CP_APERTURE_CNTL_HOST while the interval runs.
    struct CpIo { A830CpIo cp; NativeAdrenoRingIo ring; };
    // One GX interval (A840Gx, once per launch, instead of probeCore) whose
    // work may start the CP. True only if GX was held and released cleanly
    // and work returned true. Callbacks kept past it fail every access.
    // With hold, a clean interval whose work returned true stays open
    // (A840Gx::hold): GX held and the callbacks live until releaseCp(), for
    // a ring published past the interval. The channel the work sees is the
    // controller's own, so pointers to it stay valid. Nothing else may use
    // the CP while it is held; withCore and probeCore are refused (A840Gx
    // runs once) and sleep() is refused until releaseCp().
    bool withCp(bool (*work)(void *, const CpIo &), void *context, bool hold = false);
    bool cpHeld() const { return boot_.gxState() == A840Gx::State::Held; }
    // Callbacks fail from here on, then the OOB clears. False unless held,
    // or if the clear failed or a fault latched (A840Gx::release).
    bool releaseCp();
    // Once, after a successful held initialization and before publication.
    // Drop OOB, keeping only the ring's WPTR, barrier and AO fence status, and with switching what a switch needs.
    bool handoff();
    bool managed() const { return io_.wptr != nullptr; }
    // Another row of the perf table (A840Startup::vote), also while the CP is held. One caller at a time, and none
    // during sleep(): nothing else sends on the transport after the launch.
    IOReturn vote(uint32_t level);
    bool gxPower(uint32_t &rpmh, uint32_t &pwrClk);
    bool busyTicks(uint64_t &ticks);
    // The counter busyTicks() reads, which A840CpStart set up: y38 stops it before the GMU sleeps (a6xx_gmu.c:587-595).
    bool busyCounter(bool on);

    // y38 a8xx_gpu.c:1333-1346, A830Dcvs.cpp:494-497. At 19.2 MHz
    // a low word takes more than 223 s to wrap. All word values are legal.
    template<class Read> static bool sampleBusy(Read read, uint64_t &ticks) {
        uint32_t first, low, high;
        if (!read(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0, first) ||
            !read(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0, low) ||
            !read(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0, high) ||
            (first != high && !read(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0, low))) return false;
        ticks = (uint64_t(high) << 32) | low;
        return true;
    }
    bool sleep();
    // Exclusive, after submissions and completion delivery have drained. Only with recovery. GX ends off: by the GMU's
    // hand if it was, else by its power switch, under the GMU's own votes.
    bool halt();
    // The same for a GPU with nothing to do, as y38's runtime suspend stops it (a6xx_gmu.c:1462-1549, a6xx_gmu_stop):
    // A840Slumber, whose PREPARE_SLUMBER has the GMU give its votes back; one that fails before that message is followed by
    // halt()'s sequence, as a6xx_gmu_shutdown by a6xx_gmu_force_off. launch() starts the GMU again after either. A GMU that
    // leaves the message unanswered may still write its queue: false, and the caller retains everything.
    bool rest();
    // Where rest()'s slumber stopped (Asleep: all the way).
    A840Slumber::Step slumbered() const { return slumbered_; }
    // CX_MISC_TCM_RET_CNTL once the GMU was in reset, before CX goes, and when CX was back; all ones: not read.
    struct Kept { uint32_t before = UINT32_MAX, after = UINT32_MAX; };
    const Kept &kept() const { return io_.kept; }
    // What halt() last saw: how far it came, and the GX power words before and after.
    enum class Halt : uint8_t { None, Gate, Queues, Interrupts, Firmware, Votes, Reset, GxBus, CxBus, GxPower, Sleep, Done };
    struct HaltReport { Halt step = Halt::None; bool wasOff = false, collapsed = false; uint32_t before = 0, after = 0, gdsc = 0; };
    const HaltReport &halted() const { return io_.report; }
    uint64_t nowUs() const { return io_.nowUs(); }
    const A840ColdBoot &boot() const { return boot_; }
    const A830Hfi &hfi() const { return hfi_; }
    bool interruptsActive() const { return io_.aoEnabled || io_.hfiEnabled; }
    // The HFI channel was refused a register access (Io::channel) and latched it for good: held() answers no
    // from then on, the ring's callbacks with it. Not one of the platform's fault sources.
    bool failed() const { return io_.failed; }

private:
    class Io {
    public:
        Services svc{};
        Mailbox mail{};
        Registers regs{};
        bool bound = false, failed = false, live = false, core = false, cp = false;
        bool aoEnabled = false, hfiEnabled = false;
        volatile uint32_t *wptr = nullptr;
        volatile uint32_t *change = nullptr, *awake = nullptr;   // switching: CP_CONTEXT_SWITCH_CNTL and on; PREEMPTION_KEEPALIVE

        bool held(Arena area) const;
        bool faulted() const;
        bool delay(unsigned us);
        uint64_t nowUs() const;
        bool barrier() const;
        bool disableIrq(uint32_t id);
        bool enableIrq(uint32_t id);
        bool armInterrupts();
        bool signal(uint32_t dw, uint32_t v);
        bool rscc(bool wake);
        bool forceOff(A830Hfi &hfi);
        bool collapseGx();
        bool sleeping = false;
        Kept kept{};
        HaltReport report{};
        bool cold(const Registers &, Arena, A840ClockPlan::Sample (&out)[6]);
        bool read(uint32_t offset, uint32_t &value);
        bool write(uint32_t offset, uint32_t value);
        bool kick(uint32_t offset, uint32_t value);
        bool read(W::Address addr, uint32_t &value);
        bool write(W::Address addr, uint32_t value);
        bool poll(W::Address addr, uint32_t expected, uint32_t mask, uint32_t step, uint32_t timeout);
        bool clocks(const Mapping &, Arena, A840ClockPlan::Sample (&out)[6]);
        A830HfiIo channel();
        CpIo cpChannel();
        bool cpRead(uint32_t dw, uint32_t &value);
        bool cpWrite(uint32_t dw, uint32_t value);
        volatile uint32_t *heldWord(uint32_t dw);
        volatile uint32_t *ringWord(uint32_t dw) const;   // of what is left after handoff(), null for any other
        void revoke() { wptr = change = awake = nullptr; }
        bool ringLive() const { return wptr && held(Arena::Gpu) && !faulted(); }
    private:
        volatile uint32_t *word(W::Address);
    };
    bool retire();
    Io io_{};
    CpIo cp_{};
    A840Slumber::Step slumbered_ = A840Slumber::Step::New;
    A830Hfi hfi_{};
    A840ColdBoot boot_{};
};
