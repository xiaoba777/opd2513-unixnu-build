// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840Survey.h"
#include "A840CxProbe.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <mach/mach_time.h>

// The boot-arg diagnostics BaldurGpu::start runs before anything else:
// baldur-gpu-survey=1 (A840Survey.h, read only), baldur-gpu-cx=1
// (A840CxProbe.h, the cold GPUCC power-up) and baldur-gpu-gmu=1 (the same
// power-up, then A840GmuProbe.h's CX-side reads). Each access maps its device
// page uncached, does one 32-bit load or store and unmaps it; a store is
// complete (DSB) before the page goes. No mapping is held.
namespace {
struct DeviceIo {
    template<class Access> static bool at(uint32_t pa, IOOptionBits flags, Access access) {
        IODeviceMemory *memory = IODeviceMemory::withRange(pa & ~4095u, 4096);
        if (!memory) return false;
        IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache | flags);
        memory->release();
        if (!map) return false;
        const auto va = map->getVirtualAddress();
        if (va) access(reinterpret_cast<volatile uint32_t *>(va + (pa & 4095)));
        map->release();
        return va != 0;
    }
    bool read(uint32_t pa, uint32_t &value) {
        return at(pa, kIOMapReadOnly, [&](volatile uint32_t *p) { value = *p; });
    }
    bool write(uint32_t pa, uint32_t value) {
        return at(pa, 0, [&](volatile uint32_t *p) {
            *p = value;
            __builtin_arm_dsb(0xf);
        });
    }
    void delay(uint32_t us) { IODelay(us); }
    uint64_t ticks() {
        uint64_t v;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
        return v;
    }
    uint32_t frequency() {
        uint64_t v;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
        return uint32_t(v);
    }
};

bool requested(const char *name) {
    int enabled = 0;
    return PE_parse_boot_argn(name, &enabled, sizeof enabled) && enabled == 1;
}
} // namespace

void baldurGpuSurvey() {
    if (!requested("baldur-gpu-survey")) return;
    DeviceIo io;
    const auto session = static_cast<uint32_t>(mach_absolute_time());
    const unsigned n = A840Survey::run(io, session, [](const char *line) { IOLog("%s", line); });
    IOLog("BaldurGpu: survey %08x %u records\n", session, n);
}

void baldurGpuCx() {
    const bool deep = requested("baldur-gpu-gmu");
    if (!deep && !requested("baldur-gpu-cx")) return;
    DeviceIo io;
    const auto session = static_cast<uint32_t>(mach_absolute_time());
    IOLog("BaldurGpu: cx %08x start\n", session);
    const unsigned n = A840CxProbe::run(io, session, [](const char *line) { IOLog("%s", line); }, deep);
    IOLog("BaldurGpu: cx %08x %u records\n", session, n);
}
