// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Level 13's channel from userland/baldur-gpu-probe to BaldurGpu's PREP
// records (tools/baldur-gpu-trace.py): the only text of a full boot that
// survives into Linux's pstore is the kernel's 7-copy records, the console
// around them wraps and loses bits. The probe, run by the firmware loader
// after the stage GpuPublished, writes {step, value, detail} to the root-only
// sysctl machdep.baldur_gpu_probe; BaldurGpuPlatform.cpp registers it only at
// baldur-gpu-platform=13 and only after the publish. Steps 105-139 are the
// probe's, and a boot takes at most kMaxRecords of them, so a runaway writer
// cannot push the platform's records out of the console zone.
namespace A840ProbeReport {
constexpr uint32_t kFirst = 105, kLast = 139, kMaxRecords = 48;
struct Record {
    uint32_t step, value, detail;
};
static_assert(sizeof(Record) == 12, "the sysctl takes exactly three words");

// Whether the next record may be noted after `taken` others.
constexpr bool accepts(uint32_t step, uint32_t taken) {
    return step >= kFirst && step <= kLast && taken < kMaxRecords;
}
static_assert(accepts(kFirst, 0) && accepts(kLast, kMaxRecords - 1), "the probe's range and budget");
static_assert(!accepts(kFirst - 1, 0) && !accepts(kLast + 1, 0) && !accepts(kFirst, kMaxRecords),
              "the platform's records and a spent budget are refused");
} // namespace A840ProbeReport
