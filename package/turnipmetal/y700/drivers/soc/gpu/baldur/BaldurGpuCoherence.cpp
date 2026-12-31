// SPDX-License-Identifier: BSD-2-Clause-Patent
// The four checks of BaldurGpuCoherence.h, once in every start, before the publish. The log has a line for each as it ends and one for
// all; "baldur-gpu-coherence" on BaldurGpu has the same for the whole boot (ioreg -rc BaldurGpu -d1 -w0), there from before the first
// check on and made when it is read: a check that takes the thread with it is seen as "running". A submission is waited for two
// seconds. Anything but four passes, and publishGpu publishes no GPU this boot.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include "BaldurGpuCoherence.h"
#include "GpuSpace.h"

namespace {
constexpr uint64_t kProbeIova = 0x00320000;   // below GMEM/record windows, past GpuMemptrsIova (0x310000..0x314000)

namespace G = BaldurGpuCoherence;
G::Report report;   // for the boot, as the registry reads it

bool serializeReport(void *, void *, OSSerialize *serializer) {
    char text[G::kTextMax];
    (void)G::text(report, text);
    OSString *s = OSString::withCString(text);
    const bool ok = s && s->serialize(serializer);
    if (s) s->release();
    return ok;
}

// The checks' page at kProbeIova, one mapping at a time.
struct Peer {
    GpuSpace &space;
    BaldurGpuCoherenceEnv &env;
    GpuMemory &memory;
    GpuRange &range;

    volatile uint32_t *map(G::Page how) {
        IOReturn rc = space.reserveAt(&range, kProbeIova, GpuPageSize);
        if (!rc) rc = space.map(&range, memory, {ArmSmmu4KRead | (how == G::Page::Writable ? unsigned(ArmSmmu4KWrite) : 0u),
                                                 how != G::Page::NewLeaf});
        if (!rc) return static_cast<volatile uint32_t *>(memory.mapping());
        IOLog("BaldurGpu: coherence: the page was not mapped (%#x)\n", rc);
        space.release(&range);
        return nullptr;
    }
    bool unmap() {
        space.release(&range);
        if (space.dead()) IOLog("BaldurGpu: coherence: the page was not unmapped\n");
        return !space.dead();
    }
    void clean() { (void)GpuCacheMaintain(memory.mapping(), GpuPageSize, GpuCacheClean); }
    void drop() { (void)GpuCacheMaintain(memory.mapping(), GpuPageSize, GpuCacheCleanInvalidate); }
    bool run(const uint32_t *words, size_t count) { return !(env.rc = env.run(env.context, words, count)); }
    void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
    uint32_t fault(uint64_t &far) { return env.fault(env.context, far); }
    void told(G::Which w, const G::Check &c) {
        IOLog("BaldurGpu: coherence %s: %s, %u of %u rounds, %u words wrong, %u of them in memory too\n", G::name(w),
              G::name(c.verdict), c.rounds, G::kRounds, c.wrong, c.lost);
    }
};
} // namespace

// BaldurGpu.cpp, before the platform's steps.
void baldurGpuCoherenceProperty(IOService *service) {
    if (OSSerializer *live = OSSerializer::forTarget(&report, serializeReport)) {
        service->setProperty("baldur-gpu-coherence", live);
        live->release();
    }
}

// publishGpu, once it is known: what became of the GPU. what lives for the boot.
void baldurGpuCoherenceAfter(const char *what) { report.gpu = what; }

// Before the publish, while the start holds GX and no client can reach the ring. kIOReturnSuccess: all four pass.
IOReturn baldurGpuCoherence(GpuSpace &space, unsigned outputBits, BaldurGpuCoherenceEnv &env) {
    // For the boot: a check that did not end leaves its page to a GPU that may still write it.
    static GpuMemory page;
    static GpuRange range;
    if (const IOReturn rc = page.allocate(GpuPageSize, outputBits, true)) {
        IOLog("BaldurGpu: coherence not checked: no page (%#x)\n", rc);
        return rc;
    }
    Peer peer{space, env, page, range};
    const bool ended = G::checkAll(peer, G::Buffers{kProbeIova, env.out, env.outIova, env.ib, env.ibIova, env.ccu}, report);
    if (!range.bytes) page.release();
    if (report.fsr)
        IOLog("BaldurGpu: coherence: a fault of the GPU's context bank, %s: FSR %#x, FAR %#llx\n",
              report.faultIn == G::kChecks ? "before the first check" : G::name(report.faultIn), report.fsr,
              (unsigned long long)report.far);
    IOLog("BaldurGpu: coherence: %s\n", report.pass() ? "all four pass" : ended ? "not all four pass" : "a check did not end");
    if (report.pass()) return kIOReturnSuccess;
    return ended ? kIOReturnUnsupported : env.rc ? env.rc : kIOReturnTimeout;
}
