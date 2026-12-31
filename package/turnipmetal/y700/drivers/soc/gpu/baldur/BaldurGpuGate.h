// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Whether jobs may go on the ring now, for GpuServices::acquire of the GPU core (../Sm8750Gpu/core/GpuDevice.h).
//
// Nobody waits here. GpuDevice::drive() finds the gate shut, the job stays in the line, and what shut the gate opens it and calls
// GpuDevice::retired(), which puts the line on the ring. Every opening must do so: a job that was refused is asked for by nobody else.
// A caller that waited here instead would hang a recovery, which waits for the callers to leave.
class BaldurGpuGate {
public:
    enum Why : uint32_t {
        Dark = 1,         // the GPU is off, or on its way off or back (baldur-gpu-dark-off)
        Recovering = 2    // stopped for a recovery from a hang; stays when the device was given up
    };

    // Whoever got in keeps the power as it is until leave(). False: refused, and remembered for knocked().
    bool enter() {
        __atomic_fetch_add(&inside_, 1u, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);   // after the job went into the line: open() below, then retired(), or this
        if (!__atomic_load_n(&shut_, __ATOMIC_SEQ_CST)) return true;
        __atomic_store_n(&knocked_, true, __ATOMIC_SEQ_CST);
        leave();
        return false;
    }
    void leave() { __atomic_fetch_sub(&inside_, 1u, __ATOMIC_SEQ_CST); }
    // From here on nobody gets in; who is in already is seen by empty().
    void shut(Why why) { __atomic_fetch_or(&shut_, uint32_t(why), __ATOMIC_SEQ_CST); }
    bool empty() const { return !__atomic_load_n(&inside_, __ATOMIC_SEQ_CST); }
    // The caller then calls GpuDevice::retired().
    void open(Why why) {
        __atomic_fetch_and(&shut_, ~uint32_t(why), __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    uint32_t why() const { return __atomic_load_n(&shut_, __ATOMIC_SEQ_CST); }
    // Whether somebody was refused since the last call.
    bool knocked() { return __atomic_exchange_n(&knocked_, false, __ATOMIC_SEQ_CST); }

private:
    uint32_t shut_ = 0, inside_ = 0;
    bool knocked_ = false;
};
