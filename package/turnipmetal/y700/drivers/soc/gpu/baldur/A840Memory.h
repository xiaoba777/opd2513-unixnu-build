// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Windows.h"

// GMU address space only. No CPU physical addresses, allocations or MMIO.
// y38 a6xx_gmu.c:1583-1633,2405-2471. mapPriv records MSM_BO_MAP_PRIV
// on fixed BOs. It says nothing about a host's effective SMMU permissions.
struct A840Memory {
    struct Region {
        uint32_t iova, bytes;
        bool mapPriv;

        constexpr bool contains(uint32_t addr, uint32_t size) const {
            return size && size <= bytes && addr >= iova && addr - iova <= bytes - size;
        }
    };
    // Offsets into a BO for DDR, into the baldur GMU window for TCM.
    enum Kind { Invalid, Itcm, Dtcm, Icache, Dummy };
    struct Destination { Kind kind; uint32_t offset; };

    struct Plan {
        Region debug, dummy, icache, log, hfi;

        // GENERAL_8 counts 4 KiB units even with larger host pages.
        // GENERAL_10 uses the A840 catalog chip ID. QTBL_ADDR is hfi.iova.
        // y38 a6xx_gmu.c:994-996,1035-1039.
        constexpr uint32_t logConfig() const {
            return log.iova | (log.bytes / 0x1000 - 1);
        }

        // Parsed payloads only (y38 a6xx_gmu.c:894-938). The Gen8 parser
        // has already skipped short capability records. Check the whole
        // payload before using its destination. A840 has no dcache BO.
        constexpr bool resolve(uint32_t addr, uint32_t size, Destination &out) const {
            A840Windows::Address tcm{};
            if (A840Windows::tcm(addr, size, tcm))
                out = {tcm.kind == A840Windows::Itcm ? Itcm : Dtcm, tcm.offset};
            else if (icache.contains(addr, size))
                out = {Icache, addr - icache.iova};
            else if (dummy.contains(addr, size))
                out = {Dummy, addr - dummy.iova};
            else return false;
            return true;
        }
    };

    // Place the two relocatable buffers immediately after dummy.
    static constexpr uint32_t uncached = 0x60000000, slot = 0x4000;
    static constexpr uint32_t defaultLog = uncached + slot, defaultHfi = defaultLog + slot;

    // Linux pins debug, dummy and the full I-cache first. The log and HFI
    // addresses are caller-selected, subject to the remaining uncached
    // aperture. Keep the inputs wide until after the 2 GiB and overlap checks.
    static constexpr bool plan(uint32_t pageBytes, uint64_t logIova, uint64_t hfiIova, Plan &out) {
        constexpr uint32_t limit = 0x80000000, size = slot;
        if (pageBytes != 0x1000 && pageBytes != 0x4000) return false;
        const uint32_t mask = pageBytes - 1;
        const Region debug{0x60400000, (7 * 0x1000 + mask) & ~mask, true};
        const Region dummy{uncached, size, true};
        const Region icache{0x4000, 0x1000000 - 0x4000, true};
        const auto fits = [&](uint64_t addr) {
            return !(addr & mask) && addr >= dummy.iova + dummy.bytes && addr <= limit - size &&
                   (addr + size <= debug.iova || addr >= debug.iova + debug.bytes);
        };
        if (!fits(logIova) || !fits(hfiIova)) return false;
        if (logIova < hfiIova + size && hfiIova < logIova + size) return false;
        out = {debug, dummy, icache, {uint32_t(logIova), size, false}, {uint32_t(hfiIova), size, false}};
        return true;
    }
};
