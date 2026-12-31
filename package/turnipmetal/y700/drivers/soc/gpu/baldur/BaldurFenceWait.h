// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The waits of the frames' readers (BaldurGpuDisplay.cpp) for the GPU. GpuDevice wakes them and ends them when the device is given up;
// a long job with no progress by itself does not prove that. What is decided here is when such a wait is told of as late.
namespace BaldurFenceWait {

// The one moment in a wait at which the frame is getting late, for the
// row of an active GPU (baldur-gpu-active=1, baldur-gpu-top). 4 ms is a
// choice, half a refresh at 120 Hz. at 0: nobody asks. On a row above the
// start's 2.5 ms keep it there: the same frame waits less on it, and one that
// lost the row for that would be late again 300 ms later, and again.
constexpr uint32_t kLateUs = 4000, kLateAboveUs = 2500;
struct Late {
    uint64_t at;
    // No block goes past it.
    uint64_t until(uint64_t deadline) const { return at && at < deadline ? at : deadline; }
    // True once, from then on.
    bool due(uint64_t now) {
        if (!at || now < at) return false;
        at = 0;
        return true;
    }
};

// wait(deadline) until the late moment, tell(), and wait(deadline) on. Its answer is the last one; timeout is what it says for a
// deadline that passed.
template <class Now, class Tell, class Wait> int tellingLate(Late late, uint64_t deadline, int timeout, Now now, Tell tell, Wait wait) {
    const uint64_t first = late.until(deadline);
    const int status = wait(first);
    if (status != timeout || !late.due(now())) return status;
    tell();
    return first < deadline ? wait(deadline) : status;
}
} // namespace BaldurFenceWait
