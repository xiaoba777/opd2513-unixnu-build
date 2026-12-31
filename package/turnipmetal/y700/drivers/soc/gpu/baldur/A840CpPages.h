// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Firmware.h"
#include "../Sm8750Gpu/adreno830/NativeAdrenoFirmware.h"
#include "ArmSmmu4K.h"

// The pages A840CpStart runs on, in upstream's GPU address space (A840GpuSpace): the first five are its kernel buffers, at their
// addresses and with their attributes (NativeAdrenoGpuContext.h, NativeAdrenoGpuContext.cpp). No AQE: y38 a8xx_gpu.c programs it
// only when the file is present and nothing here starts LPAC. All of it is write-combined, so A830Cp and NativeAdrenoRing need
// only barriers.
// Two more pages for the first indirect buffer (A840CpStart::submitIb): 0x306000 the IB, read-only, and 0x307000 the page it
// writes, read-write, both without privilege like a client's buffers. Ring packets run with APRIV and user IBs without it, so an
// IB can reach none of the privileged pages. Two more for the 2D engine's pass (A840CpStart::fill): 0x308000 its IB, read-only,
// and 0x309000 the page it fills, read-write, the same way. Between them and the first five lie the pages of upstream's second ring.
struct A840CpPages {
    enum Index { Sqe, Ring, Memptrs, Pwrup, Scratch, Ib, Result, Blit, Target, Count };
    struct Buffer { uint64_t iova; size_t bytes; volatile uint32_t *cpu; };   // without a CPU view: missing
    static constexpr size_t page = 4096;
    static constexpr unsigned bits = BaldurGpuBoard::ipaBits;
    // Linux adreno_fw_create_bo: the file less its first word, page aligned.
    static constexpr size_t sqeFile = kFiles[NativeAdrenoFirmwareSqe].length;
    static constexpr size_t sqeBytes = (sqeFile - A830_FW_HEADER_BYTES + page - 1) / page * page;
    static constexpr uint64_t iova[Count] = {0x100000, 0x200000, 0x310000, 0x301000, 0x302000,
                                             0x306000, 0x307000, 0x308000, 0x309000};
    static constexpr size_t bytes[Count] = {sqeBytes, 0x8000, page, page, page, page, page, page, page};
    static constexpr unsigned rights[Count] = {
        ArmSmmu4KRead | ArmSmmu4KExecute, ArmSmmu4KRead | ArmSmmu4KPrivileged,
        ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged,
        ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged,
        ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged,
        ArmSmmu4KRead, ArmSmmu4KRead | ArmSmmu4KWrite, ArmSmmu4KRead, ArmSmmu4KRead | ArmSmmu4KWrite};
    // The image stays below the AQE slot at 0x180000.
    static_assert(sqeFile > A830_FW_HEADER_BYTES && !(sqeFile & 3) && iova[Sqe] + sqeBytes <= 0x180000);
    static_assert(iova[Ring] % bytes[Ring] == 0 && iova[Target] + page <= 0x400000);
    // baldur-gpu-rings=2: what the CP keeps of a ring it leaves, y38 a6xx_catalog.c:2564 (the A830's is smaller), and where that of the
    // second ring is, behind the first.
    static constexpr size_t recordBytes = 19708 * 1024;
    static constexpr uint64_t lowRecordIova = 0x2400000;

    struct Pages {
        Buffer page[Count];
        const Buffer &operator[](Index i) const { return page[i]; }
    };
};
