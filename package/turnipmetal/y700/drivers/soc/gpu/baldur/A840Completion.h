// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A830Irq.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "A830Rings.h"

// The CP's completion interrupt, from the publish on. Boot lifetime, like the CP ring. Only these five words survive the OOB
// handoff for interrupt handling. No CP programming or diagnostic window.
// A830Irq.cpp's top half and y38 a8xx_gpu.c:1207-1256.
//
// baldur-gpu-irq=1 alone makes one of these. A fence's bit tells the GPU core at once what is done (Hooks::completed, interrupt
// context) and has a thread call do the rest (Hooks::retire). The two fatal bits (the GPU's
// own hang detector and a CP hardware error) are a word against the GPU, not
// a verdict: y38 only logs the second, and nobody here had looked at either
// before. The line is masked, the waits go on in short slices, and the idle
// worker is told (Hooks::hang). It either sees the fence move and answers
// forgive(), or ends the wait: recovery or loss. Without a worker the bits are
// a loss at once.
//
// With two rings (baldur-gpu-rings=2) CP_SW comes when the CP has gone to the other one. The rings read that from the CP themselves
// (A830Rings::arrived): gen80200_sqe.fw keeps CP_CONTEXT_SWITCH_CNTL as gen80000_sqe.fw does, 0x10 from the save on (its word 0x27a3), 0x11
// from the restore on (0x29f9), 0 at the end (0x2bec, 0x2d80).
class A840Completion final {
public:
    struct Hooks {
        void *owner;
        bool (*live)(void *);
        void (*completed)();   // the interrupt's: whoever waits for the work wakes
        void (*retire)();      // a thread call's, for as long as completions come
        void (*lost)(uint32_t);
        bool (*hang)() = nullptr;
    };
    IOReturn bind(class A840Platform &, A830Rings &);

    // Single owner, unpublished rings with nothing on them. A level interrupt can arrive inside attach.
    template<class Registers>
    IOReturn start(const Registers &r, const Hooks &hooks, A830Rings &rings,
                   const A830IrqPlatform *spi, uint32_t id) {
        if (work_ || !spi || !spi->disable || !hooks.live || !hooks.completed || !hooks.retire || !hooks.lost ||
            !hooks.live(hooks.owner) || !rings[A830Rings::High].attached() || rings.failed() ||
            rings[A830Rings::High].poisoned() || rings.retired() != rings.submitted())
            return kIOReturnNotReady;
        keep_ = word(r.cx, A8XX_GMUCX_PWR_COL_KEEPALIVE);
        power_ = word(r.cx, A8XX_GMUCX_GFX_PWR_CLK_STATUS);
        ahb_ = word(r.ao, A8XX_GMUAO_AHB_FENCE_CTRL);
        status_ = word(r.gx, A8XX_RBBM_INT_0_STATUS);
        clear_ = word(r.gx, A8XX_RBBM_INT_CLEAR_CMD);
        if (!keep_ || !power_ || !ahb_ || !status_ || !clear_) return kIOReturnBadArgument;
        hooks_ = hooks;
        work_ = GpuCallAllocate(drain, this);
        if (!work_) return kIOReturnNoMemory;
        // From here on a refusal leaves the ring as it was, polled: the caller goes on
        // without this object, which a late handler may still name.
        rings_ = &rings;
        notified_ = retired_ = done();
        // GX is held and the ring is empty: an error the start left behind (round 36 read HANG_DETECT there) is about no job
        // to come, and as a level it would arrive inside attach().
        const uint32_t stale = *status_;
        if (stale && stale != UINT32_MAX) {
            *clear_ = stale;
            barrier();
            (void)*status_;
            barrier();
            seen_ |= stale & A8XX_INT_ERRORS;
        }
        // The guard wants a device-side mask for a level line. The GIC's is enough: no other line has these bits.
        const IOReturn rc = guard_.attach(spi, id, false, A830IrqOffGpu, A830_IRQ_STORM_GPU,
                                          dispatch, this, [](void *) {}, nullptr, true);
        if (!rc && !guard_.off()) return kIOReturnSuccess;
        if (guard_.attached()) guard_.trip();
        return rc ? rc : kIOReturnIOError;
    }

    // Masking a hang can suppress the next delivery. Keep CP faults seen
    // on the posted-clear readback, including an inaccessible (all ones) read.
    static constexpr uint32_t irqErrors(uint32_t status, uint32_t after) {
        if (status & A8XX_RBBM_INT_0_HANG_DETECT) status |= after & A8XX_RBBM_INT_0_CP_HW_ERROR;
        return status & A8XX_INT_ERRORS;
    }
    // A fatal bit was seen, the line is masked and the worker has not answered yet.
    bool hangCurrent(uint32_t done) const {
        return hangPending() && hangJob_ && hangDone_ == done;
    }
    bool hangPending() const { return __atomic_load_n(&hang_, __ATOMIC_ACQUIRE); }
    // The worker's answer when the work completed all the same. With reopen the line is unmasked again; without, or when
    // the GIC refuses, it stays masked and the waits poll. The bits stay in seen(). True: unmasked.
    bool forgive(bool reopen) {
        __atomic_fetch_and(&errors_, ~A8XX_INT_FATAL, __ATOMIC_ACQ_REL);   // before hang_: retire() reads them the other way
        __atomic_store_n(&hang_, false, __ATOMIC_RELEASE);
        if (!reopen || lost() || guard_.rearm()) return false;
        if (lost()) guard_.trip();
        check();
        return enabled();
    }
    // On, or masked for now: by a hang, by registers that did not answer, by too many errors or entries that led nowhere. What starts the
    // GPU anew opens it again.
    bool usable() const { return guard_.attached() && !lost(); }
    // A GIC mask alone cannot drain a previously dispatched handler or
    // queued retirement. Close both paths before touching the GX lease.
    // In a thread. False: nothing is changed.
    bool pause() {
        if (!usable() || !hooks_.live(hooks_.owner) ||
            (__atomic_fetch_or(&gate_, closed, __ATOMIC_ACQ_REL) & closed)) return false;
        if (drained() && !lost() && hooks_.live(hooks_.owner) &&
            (guard_.off() || (!(errors() & A8XX_INT_FATAL) && !guard_.suspend() && enabled()))) return true;
        (void)undo();
        return false;
    }
    // Back from a pause during which nothing was done: a hang or a masked line stays what it was, for whoever judges it.
    bool undo() {
        __atomic_fetch_and(&gate_, ~closed, __ATOMIC_ACQ_REL);
        if (!guard_.off() && guard_.resume()) stop();
        check();
        return !lost();
    }
    // The GPU was started anew: a hang is gone, and registers that did not answer do. A line that was masked for good, by too many errors or
    // entries that led nowhere, stays so, and whoever waits looks by himself as before.
    bool resume() {
        if (!usable() || !hooks_.live(hooks_.owner) || __atomic_load_n(&gate_, __ATOMIC_ACQUIRE) != closed) return false;
        // A level may already be pending inside enable().
        const bool hang = __atomic_exchange_n(&hang_, false, __ATOMIC_ACQ_REL), off = guard_.off();
        const bool deferred = __atomic_exchange_n(&deferred_, false, __ATOMIC_ACQ_REL);
        if (hang) __atomic_fetch_and(&errors_, ~A8XX_INT_FATAL, __ATOMIC_ACQ_REL);
        __atomic_store_n(&gate_, 0u, __ATOMIC_RELEASE);
        if (off && !hang && !deferred) {
            check();
            return !lost();
        }
        if ((off ? guard_.rearm() : guard_.resume()) || !enabled() || lost() || (errors() & A8XX_INT_FATAL)) {
            stop();
            return false;
        }
        if (off && !hang) __atomic_fetch_add(&restores_, 1u, __ATOMIC_RELAXED);
        check();
        return true;
    }
    // For good: the device is given up. Whoever waits is told by the core (GpuDevice::lose).
    void stop() {
        __atomic_store_n(&lost_, true, __ATOMIC_RELEASE);
        if (guard_.attached()) guard_.trip();
    }
    // Idle worker only, outside the power and submit locks. These are A840Irq's
    // sticky CPU copies, never live MMIO. With either y38 firmware fault
    // (a6xx_gmu.c:38-83) the platform refuses both retirement and restartCp.
    // Waiting for a CP interrupt or attributing the loss to a job cannot help.
    void checkFirmware(uint32_t ao, uint32_t hfi) {
        if (!lost() && ((ao & A830_GMU_AO_WDOG_BITE) || (hfi & A830_GMU2HOST_CM3_FAULT_LINUX)))
            hooks_.lost(A830ReasonGmuFault);
    }
    // Even the final completed submission can miss the interrupt. The
    // existing idle sample or a late waiter can kick the same retire work.
    void check() {
        if (!(__atomic_load_n(&gate_, __ATOMIC_ACQUIRE) & closed) &&
            !lost() && pending()) GpuCallEnter(work_);
    }
    uint32_t repairs() const { return __atomic_load_n(&repairs_, __ATOMIC_RELAXED); }
    uint32_t restores() const { return __atomic_load_n(&restores_, __ATOMIC_RELAXED); }
    bool enabled() const { return guard_.attached() && !guard_.off(); }
    // A completion that nobody was told of yet, or a switch between the rings.
    bool pending() const { return owed() || rings_->switching(); }
    // The interrupt says nothing now, or a completion came that it did not tell of (yet): whoever waits looks and drives by itself.
    bool behind() const { return !enabled() || pending(); }
    bool lost() const { return __atomic_load_n(&lost_, __ATOMIC_ACQUIRE); }
    uint64_t entries() const { return guard_.entries(); }
    uint32_t signals() const { return __atomic_load_n(&signals_, __ATOMIC_RELAXED); }
    uint32_t errors() const { return __atomic_load_n(&errors_, __ATOMIC_ACQUIRE); }
    uint32_t seen() const { return __atomic_load_n(&seen_, __ATOMIC_ACQUIRE); }     // every error bit of this boot
    uint32_t alarms() const { return __atomic_load_n(&alarms_, __ATOMIC_RELAXED); } // interrupts with a fatal one

private:
    uint32_t done() const { return rings_->completed(); }
    // Under a closed gate: nobody is inside. The handler is there for microseconds, a retirement for as long as it waits for the core's lock
    // or for its processor.
    bool drained() const {
        for (unsigned i = 0; __atomic_load_n(&gate_, __ATOMIC_ACQUIRE) != closed; ++i) {
            if (i >= 101000) return false;
            if (i >= 100000) GpuSleepUs(1000);
#if defined(__aarch64__)
            else __asm__ volatile("yield");
#endif
        }
        return true;
    }
    // For the interrupt, which has had them looked at. Also a line that was masked in the middle of a switch: its end is an
    // interrupt without a completion.
    bool owed() const {
        return done() != __atomic_load_n(&retired_, __ATOMIC_ACQUIRE) ||
               (__atomic_load_n(&deferred_, __ATOMIC_ACQUIRE) && rings_->switching());
    }
    template<class Mapping>
    static volatile uint32_t *word(const Mapping &m, uint32_t dw) {
        const uint64_t addr = A830_GPU_REG_PHYS(dw);
        if (!m.data || (reinterpret_cast<uintptr_t>(m.data) & 3) || (m.physical & 3) ||
            addr < m.physical || addr - m.physical + 4 > m.bytes) return nullptr;
        return m.data + (addr - m.physical) / 4;
    }
    static void barrier() {
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    }
    static constexpr uint32_t closed = 1u << 31;
    uint32_t gate_ = 0;
    template<class Work> void deliver(Work work) {
        uint32_t n = __atomic_load_n(&gate_, __ATOMIC_ACQUIRE);
        do {
            if (n & closed) return;
        } while (!__atomic_compare_exchange_n(&gate_, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
        work();
        __atomic_fetch_sub(&gate_, 1u, __ATOMIC_RELEASE);
    }
    static void dispatch(void *p) {
        auto &c = *static_cast<A840Completion *>(p);
        c.deliver([&] { c.primary(); });
    }
    static void drain(void *p, void *) {
        auto &c = *static_cast<A840Completion *>(p);
        c.deliver([&] { retire(c); });
    }
    static void retire(A840Completion &c) {
        // The bits are set after hang_ and cleared before it (forgive), so the second look tells a verdict from both.
        if ((c.errors() & A8XX_INT_FATAL) && !c.hangPending() && (c.errors() & A8XX_INT_FATAL)) {
            c.hooks_.lost(c.errors() & A8XX_RBBM_INT_0_CP_HW_ERROR ? A830ReasonCpFault : A830ReasonHang);
            return;
        }
        if (c.lost() || !c.hooks_.live(c.hooks_.owner) || !c.pending()) return;
        const uint32_t seq = c.done();
        // Real CP write, no IRQ. Never fabricate an IRQ count or a fence.
        if (c.note(seq)) __atomic_fetch_add(&c.repairs_, 1u, __ATOMIC_RELAXED);
        // Before the hook: what completes during it is told again.
        __atomic_store_n(&c.retired_, seq, __ATOMIC_RELEASE);
        c.hooks_.retire();
        // At most one unmask per actual advance. Only a power-window
        // timeout can set this bit. Never re-enable a storm or fatal fault.
        if (__atomic_load_n(&c.deferred_, __ATOMIC_ACQUIRE) && !c.lost() && !c.hangPending() &&
            c.hooks_.live(c.hooks_.owner) && c.open() &&
            __atomic_exchange_n(&c.deferred_, false, __ATOMIC_ACQ_REL)) {
            const auto rc = c.guard_.rearm();
            if (c.lost()) c.guard_.trip();
            else if (!rc && c.enabled()) __atomic_fetch_add(&c.restores_, 1u, __ATOMIC_RELAXED);
        }
    }
    bool note(uint32_t seq) {
        uint32_t old = __atomic_load_n(&notified_, __ATOMIC_ACQUIRE);
        while (int32_t(seq - old) > 0)
            if (__atomic_compare_exchange_n(&notified_, &old, seq, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return true;
        return false;
    }
    bool open() const {
        return *ahb_ == A830_AHB_FENCE_CTRL_ALLOW && !(*power_ & A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF);
    }
    bool accessible() const {
        for (unsigned poll = 0; ; ++poll) {
            if (open()) return hooks_.live(hooks_.owner);
            if (poll == A830_AHB_FENCE_POLLS) return false;
            GpuDelayUs(1);
        }
    }
    void primary() {
        if (guard_.off()) return;
        if (lost() || !hooks_.live(hooks_.owner)) { guard_.trip(); return; }
        // Snapshot before acknowledging or masking. The worker may first run several jobs later.
        const uint32_t issued = rings_->submitted(), done = this->done();
        *keep_ = 1;
        barrier();
        if (!accessible()) {
            *keep_ = 0;
            barrier();
            if (guard_.trip() && hooks_.live(hooks_.owner)) {
                __atomic_store_n(&deferred_, true, __ATOMIC_RELEASE);
                check();
            }
            return;
        }
        const uint32_t status = *status_;
        if (status == UINT32_MAX) {
            *keep_ = 0;
            barrier();
            guard_.trip();
            return;
        }
        if (status) *clear_ = status;
        barrier();
        const uint32_t after = *status_;
        barrier();
        *keep_ = 0;
        barrier();
        guard_.noteGpu(status, after);
        const uint32_t faults = irqErrors(status, after);
        // Only hand a fatal bit to the worker after masking succeeded.
        const bool hang = (faults & A8XX_INT_FATAL) && hooks_.hang && guard_.trip();
        if (hang) {
            hangJob_ = int32_t(issued - done) > 0;
            hangDone_ = done;
            __atomic_store_n(&hang_, true, __ATOMIC_RELEASE);
        }
        if (faults) {
            __atomic_fetch_or(&seen_, faults, __ATOMIC_RELEASE);
            __atomic_fetch_or(&errors_, faults, __ATOMIC_RELEASE);
        }
        if (faults & A8XX_INT_FATAL) {
            __atomic_fetch_add(&alarms_, 1u, __ATOMIC_RELAXED);
            if (hang && hooks_.hang()) {
                check();   // what completed by now retires as ever
                return;
            }
            __atomic_store_n(&hang_, false, __ATOMIC_RELEASE);
            guard_.trip();
            GpuCallEnter(work_);
        } else if (status & (A8XX_RBBM_INT_0_CP_CACHE_FLUSH_TS | A8XX_RBBM_INT_0_CP_SW)) {
            if (status & A8XX_RBBM_INT_0_CP_CACHE_FLUSH_TS) {
                note(this->done());
                __atomic_fetch_add(&signals_, 1u, __ATOMIC_RELAXED);
            }
            hooks_.completed();
            if (owed()) GpuCallEnter(work_);
        }
    }
    A830IrqGuard guard_;
    Hooks hooks_{};
    GpuCall *work_ = nullptr;
    volatile uint32_t *keep_ = nullptr, *power_ = nullptr, *ahb_ = nullptr;
    volatile uint32_t *status_ = nullptr, *clear_ = nullptr;
    uint32_t errors_ = 0, seen_ = 0, alarms_ = 0, notified_ = 0, repairs_ = 0, restores_ = 0;
    uint32_t signals_ = 0, retired_ = 0;   // fence interrupts; the fence that retire() was last told of
    A830Rings *rings_ = nullptr;
    uint32_t hangDone_ = 0;
    bool hangJob_ = false;
    bool deferred_ = false, hang_ = false, lost_ = false;
};
