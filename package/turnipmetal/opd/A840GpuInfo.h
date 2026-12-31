// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hardware values for OPD2513's Adreno 840. Sources: the stock OPD2513 live.dts GPU node
// (qcom,chipid = 0x44050a01; qcom,ubwc-mode = 6), OPD's A840 gDeviceInfo and boot log
// (runtime chip 0x44050a31 from the slice/popcount encoding; gmem/trap/bank/UBWC), and the Y700
// A840 platform for the still-provisional cores, memory budget and render reserve. The checkout
// did not contain the referenced evidence/phase0/HARDWARE_BASELINE.md; recheck these before a
// bootable image is enabled.
#pragma once
#include "GpuHardware.h"
#include "GpuMemory.h"

namespace a840 {

inline constexpr uint32_t kChipId = 0x44050a31u;
inline constexpr uint32_t kGmemBytes = 18u << 20;
inline constexpr uint64_t kGmemBase = 0x04000000ull;
inline constexpr uint64_t kUcheTrapBase = 0x1fffffffff000ull;
inline constexpr uint32_t kHighestBankBit = 16u;
inline constexpr uint32_t kUbwcSwizzle = 6u;
inline constexpr uint32_t kUbwcVersion = 6u;
inline constexpr uint32_t kMacrotileMode = 1u;
inline constexpr uint32_t kCores = 6u;                    /* Y700 A840 value; confirm with OPD fuse/GPU probe before boot */
inline constexpr unsigned kOutputBits = 36u;              /* OPD boot log "va=48b/36b" */
inline constexpr uint64_t kRenderReserveBytes = uint64_t(1536) << 20; /* Y700 value until OPD policy is confirmed */

// C2's software address space (chosen default): a 39-bit input space of 512 GiB, with the
// client pool starting above the GPU's kernel buffers and GMEM window, as Y700's A840 does.
inline constexpr unsigned kInputBits = 39u;
inline constexpr uint64_t kApertureBytes = uint64_t(1) << kInputBits;
inline constexpr uint64_t kPoolStart = 0x20000000ull;
inline constexpr uint64_t kPoolEnd = kApertureBytes;
static_assert(kApertureBytes == (uint64_t(1) << 39), "512 GiB input space");
static_assert(kPoolStart >= kGmemBase + kGmemBytes, "kernel and GMEM windows stay below the client pool");
static_assert(kPoolStart % GpuPageSize == 0 && kPoolEnd % GpuPageSize == 0, "page-aligned pool");

// OPD's A840 bring-up reads a slice-enable mask and encodes the runtime chip id as
// 0x44050a01 | (popcount(mask & 0xff) << 4); zero slices fall back to kChipId.
constexpr uint32_t ChipIdFromSlices(uint32_t sliceMask)
{
    unsigned slices = 0;
    for (uint32_t bits = sliceMask & 0xffu; bits; bits &= bits - 1) ++slices;
    return slices ? (0x44050a01u | (slices << 4)) : kChipId;
}
static_assert(ChipIdFromSlices(0x7u) == kChipId, "OPD2513's observed slice mask");

// What the GPU may hold wired, in MiB: 75% of physical RAM leaving at least 2 GiB for XNU, rounded
// down to 256 MiB and floored at 4 GiB (7168 MiB fallback when RAM is unknown). This is Y700's
// sm8750_a830_memory_default; confirm it against OPD's memory policy before relying on it.
constexpr uint32_t GpuBudgetMiB(uint64_t ram_bytes)
{
    const uint64_t phys_mib = ram_bytes >> 20;
    if (!phys_mib) return 7168u;
    const uint64_t three_quarters = (phys_mib * 3u) / 4u;
    const uint64_t headroom_cap = phys_mib > 2048u ? phys_mib - 2048u : 0u;
    uint64_t cap = three_quarters < headroom_cap ? three_quarters : headroom_cap;
    cap = (cap / 256u) * 256u;
    return cap < 4096u ? 4096u : static_cast<uint32_t>(cap);
}

static_assert(GpuBudgetMiB(0) == 7168, "unknown RAM fallback");
static_assert(GpuBudgetMiB(uint64_t(16) << 30) == 12288, "16 GiB budget");
static_assert(GpuBudgetMiB(uint64_t(15144) << 20) == 11264, "OPD usable-RAM budget");

inline GpuInfo MakeGpuInfo(uint64_t ram_bytes, uint32_t chip_id = kChipId)
{
    GpuInfo info{};
    info.chip_id = chip_id;
    info.flags = GpuInfoCached;
    info.gmem_base = kGmemBase;
    info.gmem_bytes = kGmemBytes;
    info.uche_trap_base = kUcheTrapBase;
    info.highest_bank_bit = kHighestBankBit;
    info.ubwc_swizzle = kUbwcSwizzle;
    info.ubwc_version = kUbwcVersion;
    info.macrotile_mode = kMacrotileMode;
    info.cores = kCores;
    info.max_bo_bytes = GpuMemoryMaxBytes;
    info.budget_bytes = static_cast<uint64_t>(GpuBudgetMiB(ram_bytes)) << 20;
    return info;
}

} // namespace a840
