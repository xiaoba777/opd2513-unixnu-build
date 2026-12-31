// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-wake-trace=1: how far the display's wake came, for the start after one that ended in a reset (docs/baldur-reset-forensics.md
// "The display's wake"). Each step is a line of the kernel's console as it is reached, before the access it names:
//   wake-trace: <uptime in us> <step> <detail in hex>
// and then an A840Trace record {'WAKE', step, detail, the time's low word}, seven copies with a CRC, for a console that lost bits.
// IOLog's text is in the pstore ring when it returns in a thread that holds no spin lock, every caller here, or is being put there by
// the processor that prints at the same moment. The ring is DRAM: a watchdog's bite left it readable, orderly restarts did not.
// The next start reads it back with erhai-prev-console=1; nothing else is written, no PMIC byte and no IMEM.
//
// For three kexts, each with its own session number. After the kernel's own headers: IOLog, PE_parse_boot_argn and the clock.
#pragma once
#include <stdint.h>
#include "A840Trace.h"

namespace baldur_wake {

enum class Step : uint32_t {
    asked,        // Sm8750Dpu's panelOn; detail: which one of the boot
    gpuTold,      // BaldurGpu answered that its bandwidth vote counts the display; detail: its IOReturn
    kernelTold,   // sm8750_display_power returned
    waiting,      // a wait of the panel's sleep or wake begins; detail: ms (20 the hosts' reset, 105 sleep-out sent, 40 display-on sent)
    pulse,        // the reset pin's four levels begin
    pulsed,       // detail: 1 all of them read back
    panelAwake,   // detail: 1 the wake went out
    engines,      // the timing engines are started next; detail: BaldurGpu's last answer
    running,      // detail: 1 both are seen moving
    flips,        // the flips are served again: panelOn returns
    touchBus,     // the touch's bus votes for the wake; detail: 1 asked for, 0 given back
    touchLoads,   // its firmware is loaded next
    touchReady,   // detail: 1 it runs
    gpuHost,      // BaldurGpu's host bandwidth vote in the second after gpuTold; detail: 2 sent next, 3 done, + 4 the launch's, + 8 refused
    gpuRow,       // the same for the GMU's vote; detail: the row, + 0x100 done, + 0x200 failed
};
constexpr const char *kSteps[] = {"asked", "gpu-told", "kernel-told", "waiting", "pulse", "pulsed", "panel-awake", "engines", "running",
                                  "flips", "touch-bus", "touch-loads", "touch-ready", "gpu-host", "gpu-row"};
static_assert(sizeof kSteps / sizeof kSteps[0] == unsigned(Step::gpuRow) + 1, "a name for each step");

constexpr uint32_t kTag = 0x57414b45;   // "WAKE"
struct Trace { uint32_t asked, on, session, index; };
inline Trace gTrace;

inline void mark(Step step, uint32_t detail = 0)
{
    Trace &t = gTrace;
    if (!t.asked) {   // two threads may both read the same argument
        uint32_t on = 0;
        t.on = PE_parse_boot_argn("baldur-wake-trace", &on, sizeof on) && on == 1;
        t.asked = 1;
    }
    if (!t.on) return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t us = ns / 1000;
    IOLog("wake-trace: %llu %s %x\n", static_cast<unsigned long long>(us), kSteps[unsigned(step)], detail);
    if (!t.session) t.session = uint32_t(us) | 1;
    const uint32_t words[4] = {kTag, uint32_t(step), detail, uint32_t(us)};
    A840Trace::emit(t.session, __atomic_fetch_add(&t.index, 1u, __ATOMIC_RELAXED), words, [](const char *line) { IOLog("%s", line); });
}

}  // namespace baldur_wake
