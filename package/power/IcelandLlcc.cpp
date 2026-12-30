// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in one-shot LLCC v6 system cache slice probe/activator for OPD2513 (SM8850P).
// Boot arg: iceland-llcc=0 (default, off / zero MMIO)
//           iceland-llcc=1 (read-only audit log of bank count and 7 slices)
//           iceland-llcc=2 (program + activate CPU slices)
//           iceland-llcc=3 (program + activate CPU + GPU slices)
// Adapted from bobsixsixsix-boop/legion-y700-macos (BaldurCache.cpp).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include "IcelandLlccPolicy.h"

extern "C" {
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_llcc_probe(void);
}

namespace {
using namespace iceland_llcc;

struct LlccWin {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0;

    bool open(uint64_t pa, uint32_t bytes) {
        IODeviceMemory *mem = IODeviceMemory::withRange(pa, bytes);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        if (!map) return false;
        va = static_cast<uintptr_t>(map->getVirtualAddress());
        return va != 0;
    }

    void close() {
        if (map) {
            map->release();
            map = nullptr;
            va = 0;
        }
    }
};

struct LlccHw {
    LlccWin bank0, any, all;

    bool map() {
        if (!bank0.open(kBank0Status0PagePa, 0x1000u) ||
            !any.open(kBcastOrPa, kOrBytes) ||
            !all.open(kBcastAndPa, kAndBytes)) {
            unmap();
            return false;
        }
        return true;
    }

    void unmap() {
        all.close();
        any.close();
        bank0.close();
    }

    static uint32_t load(uintptr_t at) {
        uint32_t v;
        __asm__ volatile("ldr %w0, [%1]\n dsb sy" : "=r"(v) : "r"(at) : "memory");
        return v;
    }

    uint32_t banks() const { return load(bank0.va + kStatus0Offset) >> 28; }
    uint32_t read(uint32_t off) const { return load(any.va + off); }
    uint32_t every(uint32_t off) const { return load(all.va + off); }
    void write(uint32_t off, uint32_t v) const {
        __asm__ volatile("dsb sy\n str %w0, [%1]\n dsb sy" :: "r"(v), "r"(any.va + off) : "memory");
    }
    void pause() const { IODelay(1); }
};

bool gLlccProbed = false;
} // namespace

extern "C" void iceland_llcc_probe(void) {
    if (__atomic_exchange_n(&gLlccProbed, true, __ATOMIC_ACQ_REL)) return;
    uint32_t mode = 0u;
    if (!PE_parse_boot_argn("iceland-llcc", &mode, sizeof mode) || mode == 0u || mode > 3u) return;

    LlccHw hw;
    if (!hw.map()) {
        iceland_power_log("[llcc] MMIO map failed; left untouched\n");
        return;
    }
    const uint32_t banks = hw.banks();
    iceland_power_log("[llcc] mode=%u banks=%u (expected %u)\n", mode, banks, kExpectedBanks);
    if (banks != kExpectedBanks) {
        iceland_power_log("[llcc] unexpected bank count %u; left untouched\n", banks);
        hw.unmap();
        return;
    }

    Cache<LlccHw> cache{ hw, banks };
    for (const Slice &s : kSlices) {
        const uint32_t st = hw.read(status(s.id));
        const uint32_t at = attributes(s.id);
        iceland_power_log("[llcc] %s id=%u st=0x%x res=0x%x bonus=0x%x mode=0x%x lines=0x%x\n",
                          s.name, s.id, st,
                          hw.read(at + kAttribute[0]),
                          hw.read(at + kAttribute[1]),
                          hw.read(at + kAttribute[2]),
                          hw.read(at + kAttribute[3]));
    }

    if (mode >= 2u) {
        const uint32_t whose = (mode == 3u) ? kEverybody : kCpu;
        for (const Slice &s : kSlices) {
            if ((s.whose & whose) == 0u) continue;
            if (cache.active(s)) {
                iceland_power_log("[llcc] %s (%u) already active\n", s.name, s.id);
                continue;
            }
            if (!cache.program(s)) {
                iceland_power_log("[llcc] %s (%u) NOT activated: attribute readback mismatch\n", s.name, s.id);
                continue;
            }
            uint32_t us = 0u;
            const bool ok = cache.turn(s, true, us);
            iceland_power_log("[llcc] %s (%u) %s in %u us\n",
                              s.name, s.id, ok ? "active" : "TIMEOUT", us);
        }
    }
    hw.unmap();
}
