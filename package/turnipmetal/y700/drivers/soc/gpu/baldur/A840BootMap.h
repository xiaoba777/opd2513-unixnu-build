// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Memory.h"
#include "smmu/A840Kit.h"

// A sealed 32-bit TTBR0 layout for the GMU. Keep the full dynamic VM
// separate. A physically fragmented object can use many ranges, but a
// range cannot straddle two objects or fill the reserved gaps.
struct A840BootMap {
    // One root, two L2s. Eight L3s for cache, one for dummy/log/HFI,
    // one for debug. Page count depends only on IOVA placement.
    static constexpr size_t pages = 1 + 2 + 8 + 1 + 1, bytes = pages * 4096;
    static constexpr size_t leaves = 4092 + 4 + 7 + 4 + 4;
    static bool covers(const A840KitRange *ranges, unsigned count) {
        A840Memory::Plan m{};
        if (!ranges || !count || count > 4096 ||
            !A840Memory::plan(4096, A840Memory::defaultLog, A840Memory::defaultHfi, m)) return false;
        const A840Memory::Region order[]{m.icache, m.dummy, m.log, m.hfi, m.debug};
        unsigned next = 0;
        for (const auto &object : order) {
            uint64_t cursor = object.iova, end = cursor + object.bytes;
            constexpr unsigned data = ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged;
            const unsigned flags = object.iova == m.icache.iova ? data | ArmSmmu4KExecute : data;
            while (cursor < end) {
                if (next == count) return false;
                const auto &r = ranges[next++];
                if (r.iova != cursor || !r.bytes || r.bytes > end - cursor || (r.bytes & 4095) ||
                    r.permissions != flags || r.writeback || r.shareability != 2) return false;
                cursor += r.bytes;
            }
        }
        return next == count;
    }

    static bool shape(const ArmSmmu4KResult &r, uint64_t physical) {
        return physical && r.root_physical == physical && r.table_pages == pages && r.leaf_pages == leaves &&
               r.start_level == 1 && !r.upper_region && r.mair == 0xff44;
    }
};
