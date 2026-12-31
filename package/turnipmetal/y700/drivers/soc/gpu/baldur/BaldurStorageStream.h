// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// When the memory should run fast for the storage (baldur-gpu-storage=1). NativeUfs tells when commands begin and when there have been
// none for 10 ms (UfsCpuQos.h). A thread that waits for each of its reads keeps no core busy, so the CPUs' own answer (BaldurCpuBusy.h)
// stays at idle and the reads wait for a DDR at its idle clock.
// Only commands that follow each other without that gap for kStreamMs are a stream. Measured with fs_usage: a program that starts with
// nothing cached reads for 140 to 375 ms on end; a lit desktop left alone is told of commands 233 times a minute, half of them for less
// than 11 ms, 28 for more than 12 ms and 7 for more than 30. The answer stays for kAfterMs after a stream, so that a program that reads,
// works and reads again costs one switch of the DDR's clock and not one for each.
struct BaldurStorageStream {
    static constexpr uint32_t kStreamMs = 30, kAfterMs = 50;
    bool commands = false;   // what the driver told last
    bool dark = false;       // what the display told last: then nobody waits for the storage, and no timer is set for it
    bool stream = false;     // the answer

    // From the driver, whose calls do not overlap: in how many ms look() is due, in place of an earlier date. 0: not at all.
    uint32_t told(bool begin) {
        __atomic_store_n(&commands, begin, __ATOMIC_SEQ_CST);
        return __atomic_load_n(&dark, __ATOMIC_SEQ_CST) ? 0 : begin ? kStreamMs : kAfterMs;
    }
    // From the display, whose calls do not overlap either, the same way. Commands that began in the dark are looked at from here on; one
    // look follows every darkening, also for a look that was under way and writes the answer it had before.
    uint32_t display(bool lit) {
        __atomic_store_n(&dark, !lit, __ATOMIC_SEQ_CST);
        if (!lit) return 1;
        return __atomic_load_n(&commands, __ATOMIC_SEQ_CST) ? kStreamMs : 0;
    }
    // True when the answer changed.
    bool look() {
        const bool now = __atomic_load_n(&commands, __ATOMIC_SEQ_CST) && !__atomic_load_n(&dark, __ATOMIC_SEQ_CST);
        return __atomic_exchange_n(&stream, now, __ATOMIC_SEQ_CST) != now;
    }
};
