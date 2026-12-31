// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Windows.h"

// One bring-up interval. Caller has exclusive control of a running GMU.
// y38 a6xx_gmu.c:144-158,374-381,442-500 and a8xx_gpu.c:631-644,831-840.
// hold() keeps the interval past its work: the OOB stays set, and the GMU
// starts no power management (IFPC) until release() clears it (y38
// a8xx_gpu.c:836-839; a6xx_gmu.c:2189-2194 blocks IFPC with an OOB vote).
// The acknowledgement and release both use bit 31 on DIFFERENT registers.
// No retries after a failed request. The platform owns reset and recovery.
class A840Gx {
public:
    enum class State { Idle, Pending, Acknowledged, Held, Released, Recovery };
    enum class Error { None, Stale, Fault, Access, Timeout, Off, Work, Release };
    State state() const { return state_; }
    Error error() const { return error_; }

    template<class Io, class Work>
    bool run(Io &io, Work work) { return interval(io, work, false); }
    // As run(), but a clean interval stays Held after its work. Any failure
    // releases as run() does.
    template<class Io, class Work>
    bool hold(Io &io, Work work) { return interval(io, work, true); }
    template<class Io>
    bool release(Io &io) {
        using W = A840Windows;
        if (state_ != State::Held) return false;
        W::Address request{};
        if (!W::gmu(A8XX_GMUCX_HOST2GMU_INTR_SET, request)) return fail(Error::Access);
        if (!io.write(request, A830_OOB_GPU_CLEAR) || !io.barrier()) return fail(Error::Release);
        state_ = State::Released;
        if (io.faulted()) error_ = Error::Fault;
        return error_ == Error::None;
    }
private:
    template<class Io, class Work>
    bool interval(Io &io, Work work, bool keep) {
        using W = A840Windows;
        if (state_ != State::Idle) return false;
        W::Address info{}, request{}, ack{}, status{};
        if (!W::gmu(A8XX_GMUCX_GMU2HOST_INTR_INFO, info) ||
            !W::gmu(A8XX_GMUCX_HOST2GMU_INTR_SET, request) ||
            !W::gmu(A8XX_GMUCX_GMU2HOST_INTR_CLR, ack) ||
            !W::gmu(A8XX_GMUCX_GFX_PWR_CLK_STATUS, status)) return fail(Error::Access);
        constexpr unsigned faults = A830_GMU2HOST_CM3_FAULT | A830_GMU2HOST_CM3_FAULT_LINUX;
        uint32_t value = 0;
        if (io.faulted()) return fail(Error::Fault);
        if (!io.read(info, value)) return fail(Error::Access);
        if (value & faults) return fail(Error::Fault);
        if (value & A830_OOB_GPU_ACK) return fail(Error::Stale);

        state_ = State::Pending;
        if (!io.write(request, A830_OOB_GPU_SET) || !io.barrier()) return fail(Error::Access);
        const uint64_t start = io.nowUs();
        for (unsigned poll = 0; ; ++poll) {
            const uint64_t elapsed = io.nowUs() - start;   // before the read: the one that gives up comes after the time
            if (!io.read(info, value)) return fail(Error::Access);
            const bool fault = (value & faults) || io.faulted();
            // An acknowledgement read is an acknowledgement, however late this thread came to read it: y38 waits with
            // gmu_poll_timeout (readl_poll_timeout), which reads once more after its deadline. Round 70, the governor
            // running during boot: the request was counted as timed out and the GPU never started.
            if (!fault && (value & A830_OOB_GPU_ACK)) break;
            if (fault || elapsed >= 10000 || poll == 100) {
                // Clear the response latch on exit, as on y38. Only the
                // recovery owner may act on an ambiguous request afterwards.
                if (!io.write(ack, A830_OOB_GPU_ACK) || !io.barrier()) return fail(Error::Access);
                return fail(fault ? Error::Fault : Error::Timeout);
            }
            if (!io.delay(100)) return fail(Error::Access);
        }
        state_ = State::Acknowledged;
        if (!io.write(ack, A830_OOB_GPU_ACK) || !io.barrier()) return fail(Error::Access);
        // Read CX, never GX, to confirm both power and clocks. Always release
        // after a clean ACK, including a refused or failed initialization.
        if (!io.read(status, value)) error_ = Error::Access;
        else if (value & A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF) error_ = Error::Off;
        else if (io.faulted()) error_ = Error::Fault;
        else {
            state_ = State::Held;
            if (!work()) error_ = Error::Work;
            else if (io.faulted()) error_ = Error::Fault;
            else if (keep) return true;
        }
        if (!io.write(request, A830_OOB_GPU_CLEAR) || !io.barrier()) return fail(Error::Release);
        state_ = State::Released;
        // An IRQ can latch a CM3 error while the final write drains.
        if (io.faulted()) error_ = Error::Fault;
        return error_ == Error::None;
    }
    bool fail(Error reason) {
        error_ = reason;
        state_ = State::Recovery;
        return false;
    }
    State state_ = State::Idle;
    Error error_ = Error::None;
};
