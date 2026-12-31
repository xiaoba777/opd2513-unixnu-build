// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840Controller.h"

namespace {
using C = A840Controller;
using M = C::Mapping;
using W = C::W;
using namespace BaldurGpuBoard;
// A6XX_CX_MISC dwords, local Mesa a6xx.xml:5162,5167. Linux y38
// a8xx_gpu.c:85-114, a6xx_catalog.c:2548 and a6xx_gmu.c:1393-1397.
constexpr unsigned retention = 0x39, sliceEnable = 0x87;
static_assert((sliceEnable + 1) * 4 <= cxMiscBytes && gpuSlices == 3);

// Apertures are inclusive GPU dword ranges, not whole DT resources.
constexpr M gpuWords(uint32_t first, uint32_t last) {
    return {gpuBase + 4ull * first, nullptr, 4u * (last - first + 1)};
}

struct Extent { const volatile void *p; size_t bytes; };
template<unsigned N>
bool separate(const Extent (&v)[N]) {
    for (unsigned i = 0; i < N; ++i) {
        const auto a = reinterpret_cast<uintptr_t>(v[i].p);
        if (!a || !v[i].bytes || v[i].bytes > UINTPTR_MAX - a) return false;
        for (unsigned j = 0; j < i; ++j) {
            const auto b = reinterpret_cast<uintptr_t>(v[j].p);
            if (a < b + v[j].bytes && b < a + v[i].bytes) return false;
        }
    }
    return true;
}
bool matches(M m, M expected) {
    return m.data && !(reinterpret_cast<uintptr_t>(m.data) & 3) &&
           m.physical == expected.physical && m.bytes == expected.bytes;
}
inline void syncDevice() {
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
uint32_t load(volatile uint32_t *p) {
    const uint32_t value = *p;
    syncDevice();
    return value;
}
void store(volatile uint32_t *p, uint32_t v) {
    *p = v;
    syncDevice();
}
} // namespace

bool C::recovery = false;
bool C::switching = false;

C::Registers C::layout() {
    using namespace A840ClockPlan;
    static_assert(hub.cmdOffset + 8 <= gpuccBytes);
    // The new last word shares the last 4 KiB page already held for ENABLE.
    static_assert(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0 / 1024 == A8XX_GMUCX_POWER_COUNTER_ENABLE / 1024);
    return {gpuWords(A8XX_GMU_CM3_ITCM_START, A8XX_GMU_CM3_DTCM_START + A8XX_GMU_TCM_DWORDS - 1),
            gpuWords(A8XX_GMUCX_ICACHE_CONFIG, A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0),
            gpuWords(A8XX_GMUAO_AO_HOST_INTERRUPT_CLR, A8XX_GMUAO_RBBM_INT_UNMASKED_STATUS_SHADOW),
            gpuWords(A8XX_GBIF_CX_CONFIG, A8XX_GBIF_HALT_ACK),
            {rsccBase + 4 * A8XX_RSCC_RSC_STATUS0_DRV0, nullptr,
             recovery ? 4 * (A8XX_RSCC_TCS_DRV0_STATUS(A8XX_RSCC_TCS_COUNT - 1) - A8XX_RSCC_RSC_STATUS0_DRV0 + 1) : 4},
            {gpuccBase + cxControl, nullptr, hub.cmdOffset + 8 - cxControl},
            {cxMiscBase + retention * 4, nullptr, (sliceEnable - retention + 1) * 4},
            gpuWords(W::gxFirst, W::gxLast), gpuWords(W::gxHighFirst, W::gxHighLast),
            recovery ? M{A830_GX_GDSCR_PHYS, nullptr, 8} : M{}};
}

bool C::Io::held(Arena area) const {
    // Faults during upload must block the next store, including CM3 release.
    // Once running, the OOB and slumber protocols perform their own cleanup.
    return !failed && svc.held && svc.held(svc.context, area) && (live || !faulted());
}
bool C::Io::faulted() const {
    return failed || !svc.faulted || svc.faulted(svc.context);
}
bool C::Io::delay(unsigned us) {
    svc.delay(svc.context, us);
    return true;
}
uint64_t C::Io::nowUs() const { return svc.nowUs(svc.context); }
bool C::Io::barrier() const {
    syncDevice();
    return !failed && (live || !faulted());
}
bool C::Io::disableIrq(uint32_t id) {
    // Disabling a CPU interrupt must remain possible after an upload fault.
    bool &active = id == gmuIrq ? aoEnabled : hfiEnabled;
    if ((id != gmuIrq && id != hfiIrq) || !active || !svc.changeIrq(svc.context, id, false)) return false;
    active = false;
    return true;
}
bool C::Io::enableIrq(uint32_t id) {
    bool &active = id == gmuIrq ? aoEnabled : hfiEnabled;
    if ((id != gmuIrq && id != hfiIrq) || active || !held(Arena::Gpu) ||
        !svc.changeIrq(svc.context, id, true)) return false;
    active = true;
    return true;
}
bool C::Io::armInterrupts() {
    // y38 a6xx_gmu.c:1383-1392. Keep HFI replies masked until START.
    W::Address a{};
    return W::gmu(A8XX_GMUCX_GMU2HOST_INTR_MASK, a) && write(a, UINT32_MAX) &&
           W::gmu(A8XX_GMUAO_AO_HOST_INTERRUPT_CLR, a) && write(a, UINT32_MAX) &&
           W::gmu(A8XX_GMUAO_AO_HOST_INTERRUPT_MASK, a) && write(a, A830_GMU_AO_MASK_RUN) &&
           enableIrq(gmuIrq);
}
bool C::Io::cold(const Registers &r, Arena area, A840ClockPlan::Sample (&out)[6]) {
    if (!clocks(r.clocks, area, out) || !held(area)) return false;
    const uint32_t slices = load(r.misc.data + (sliceEnable - retention));
    constexpr unsigned mask = (1u << gpuSlices) - 1;
    if (slices == UINT32_MAX || (slices & mask) != mask || !held(area)) return false;
    // 1 says that the TCM was kept, and y38 then does not load the image (a6xx_gmu.c:1398-1400). launch() always does, with
    // CM3 in reset: a GMU that ran before may leave either value. The very first start has seen none and takes 0 alone.
    const uint32_t word = load(r.misc.data);
    if (sleeping) kept.after = word;
    return word <= uint32_t(sleeping) && held(area);
}

bool C::preflight(const Registers &r) {
    if (boot_.stage() != A840ColdBoot::Stage::Platform || io_.bound || io_.faulted()) return false;
    const auto want = layout();
    const Extent all[] = {{this, sizeof *this}, {r.clocks.data, r.clocks.bytes}, {r.misc.data, r.misc.bytes}};
    A840ClockPlan::Sample samples[6]{};
    return matches(r.clocks, want.clocks) && matches(r.misc, want.misc) && separate(all) &&
           io_.cold(r, Arena::ColdRead, samples);
}

bool C::Io::read(uint32_t offset, uint32_t &value) {
    if (!held(Arena::Mailbox) || (offset & 3) || offset >= qmpBytes) return false;
    value = load(mail.qmp.data + offset / 4);
    return true;
}
bool C::Io::write(uint32_t offset, uint32_t value) {
    if (!held(Arena::Mailbox) || (offset & 3) || offset >= qmpBytes) return false;
    store(mail.qmp.data + offset / 4, value);
    return true;
}
bool C::Io::kick(uint32_t offset, uint32_t value) {
    if (!held(Arena::Mailbox) || offset != Sm8750AossQmpIpccSendId ||
        offset > ipccBytes - 4 || value) return false;
    store(mail.ipcc.data + offset / 4, value);
    return true;
}

volatile uint32_t *C::Io::word(W::Address a) {
    if (!bound || !held(Arena::Gpu) || (a.physical & 3) || a.physical < gpuBase ||
        a.physical >= gpuccBase) return nullptr;
    W::Address decoded{};
    const uint32_t dw = (a.physical - gpuBase) / 4;
    const M *m;
    if (a.kind == W::Rscc) {
        if (a.physical < rsccBase || !W::rscc((a.physical - rsccBase) / 4, decoded)) return nullptr;
        m = &regs.rscc;
    } else if (a.kind == W::Gbif) {
        if (!W::gbif(dw, decoded)) return nullptr;
        m = &regs.gbif;
    } else if (a.kind == W::Gx) {
        if (!core || !W::gx(dw, decoded)) return nullptr;
        m = dw <= W::gxLast ? &regs.gx : &regs.gxHigh;
    } else {
        if (!W::gmu(dw, decoded)) return nullptr;
        m = a.kind == W::GmuAo ? &regs.ao : a.kind == W::GmuCx ? &regs.cx : &regs.tcm;
    }
    if (decoded.kind != a.kind || decoded.offset != a.offset || decoded.physical != a.physical ||
        a.physical < m->physical || a.physical - m->physical > m->bytes - 4) return nullptr;
    return m->data + (a.physical - m->physical) / 4;
}

bool C::Io::read(W::Address addr, uint32_t &value) {
    auto *p = word(addr);
    if (!p) return false;
    value = load(p);
    return true;
}
bool C::Io::write(W::Address addr, uint32_t value) {
    auto *p = word(addr);
    if (!p || addr.kind == W::Rscc || (addr.kind == W::Gx && !(cp && W::cp(addr.offset / 4)))) return false;
    store(p, value);
    return true;
}
bool C::Io::poll(W::Address a, uint32_t expected, uint32_t mask, uint32_t step, uint32_t timeout) {
    const auto start = nowUs();
    if (!step || !timeout) return false;
    for (unsigned i = 0; i <= timeout / step; ++i) {
        uint32_t word;
        // The value read is the answer, however late this thread came to read it (A840Gx.h, readl_poll_timeout). The clock comes first: a
        // thread that loses its processor between the two then looks once more, or with the time over has looked after it.
        const bool over = nowUs() - start >= timeout;
        if (faulted() || !read(a, word) || word == UINT32_MAX) return false;
        if ((word & mask) == expected) return true;
        if (over || i == timeout / step || !delay(step)) return false;
    }
    return false;
}
bool C::Io::clocks(const Mapping &m, Arena area, A840ClockPlan::Sample (&out)[6]) {
    using namespace A840ClockPlan;
    auto sample = [&](uint32_t reg, uint32_t &v) {
        const uint64_t off = gpuccBase + reg - m.physical;
        if (!held(area) || off > m.bytes - 4 || (off & 3)) return false;
        v = load(m.data + off / 4);
        return true;
    };
    uint32_t ctl, status;
    if (!sample(cxControl, ctl) || !sample(cxStatus, status) || !cxReady(ctl, status)) return false;
    const uint32_t offsets[] = {gmu.branchOffset, gmu.cmdOffset, gmu.cfgOffset(),
                                hub.branchOffset, hub.cmdOffset, hub.cfgOffset()};
    for (unsigned i = 0; i < 6; ++i) {
        out[i].offset = offsets[i];
        if (!sample(offsets[i], out[i].value)) return false;
    }
    return compare(gmu, out, 6) == Result::Match && compare(hub, out, 6) == Result::Match;
}

A830HfiIo C::Io::channel() {
    return {
        this,
        [](void *p, uint32_t reg) {
            auto &io = *static_cast<Io *>(p);
            W::Address a{};
            uint32_t v = UINT32_MAX;
            if (!W::gmu(reg, a) || a.kind != W::GmuCx || !io.read(a, v)) io.failed = true;
            return v;
        },
        [](void *p, uint32_t reg, uint32_t v) {
            auto &io = *static_cast<Io *>(p);
            W::Address a{};
            if ((reg != A8XX_GMUCX_GMU2HOST_INTR_CLR && reg != A8XX_GMUCX_HOST2GMU_INTR_SET) ||
                !W::gmu(reg, a) || !io.write(a, v)) io.failed = true;
        },
        [](void *p, uint32_t n) { static_cast<Io *>(p)->delay(n); },
        [](void *p) { return static_cast<Io *>(p)->nowUs(); },
        [](void *p) { auto &s = static_cast<Io *>(p)->svc; s.lock(s.context); },
        [](void *p) { auto &s = static_cast<Io *>(p)->svc; s.unlock(s.context); },
        [](void *p) { return static_cast<Io *>(p)->faulted(); }
    };
}

bool C::Io::cpRead(uint32_t dw, uint32_t &value) {
    W::Address a{};
    return cp && (W::gx(dw, a) || W::gbif(dw, a) || W::gmu(dw, a)) && read(a, value);
}
bool C::Io::cpWrite(uint32_t dw, uint32_t value) {
    W::Address a{};
    return cp && ((W::cp(dw) && W::gx(dw, a)) || (W::gbifCp(dw) && W::gbif(dw, a)) ||
                  ((W::cgc(dw) || W::busyConfig(dw) || dw == A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE) && W::gmu(dw, a))) &&
           write(a, value);
}
volatile uint32_t *C::Io::heldWord(uint32_t dw) {
    W::Address a{};
    return cp && (W::gx(dw, a) || W::gmu(dw, a)) ? word(a) : nullptr;
}
volatile uint32_t *C::Io::ringWord(uint32_t dw) const {
    if (dw == A8XX_CP_RB_WPTR) return wptr;
    if (!change) return nullptr;
    return W::contextSwitch(dw) ? change + (dw - A8XX_CP_CONTEXT_SWITCH_CNTL)
         : dw == A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE ? awake : nullptr;
}
C::CpIo C::Io::cpChannel() {
    CpIo io{};
    io.cp.cookie = io.ring.cookie = io.ring.fence_cookie = this;
    io.cp.write32 = [](void *p, uint32_t dw, uint32_t v) {
        return static_cast<Io *>(p)->cpWrite(dw, v) ? 0 : -1;
    };
    io.ring.write32 = [](void *p, uint32_t dw, uint32_t v) {
        auto &self = *static_cast<Io *>(p);
        if (self.cp) return self.cpWrite(dw, v) ? 0 : -1;
        // y38 a8xx_gpu.c:168-186. NativeAdrenoRing::writeFenced checks
        // the AO fence after the write, including when it wakes GX.
        auto *at = self.ringWord(dw);
        if (!at || !self.ringLive()) return -1;
        store(at, v);
        return 0;
    };
    io.cp.read32 = [](void *p, uint32_t dw, uint32_t *v) {
        return v && static_cast<Io *>(p)->cpRead(dw, *v) ? 0 : -1;
    };
    io.ring.read32 = [](void *p, uint32_t dw, uint32_t *v) {
        auto &self = *static_cast<Io *>(p);
        if (!v || self.cp) return v && self.cpRead(dw, *v) ? 0 : -1;
        // Only in the middle of a switch, for which the keepalive has GX on (A830Rings::arrived).
        if (dw != A8XX_CP_CONTEXT_SWITCH_CNTL || !self.change || !self.ringLive()) return -1;
        *v = load(self.change);
        return *v == UINT32_MAX ? -1 : 0;
    };
    io.cp.barrier = [](void *p) {
        auto &self = *static_cast<Io *>(p);
        return self.cp && self.barrier() ? 0 : -1;
    };
    io.ring.barrier = [](void *p) {
        auto &self = *static_cast<Io *>(p);
        return (self.cp || self.ringLive()) && self.barrier() ? 0 : -1;
    };
    io.cp.sleep_us = io.cp.delay_us = io.ring.delay_us = [](void *p, uint32_t us) {
        static_cast<Io *>(p)->delay(us);
    };
    io.cp.now_us = [](void *p) { return static_cast<Io *>(p)->nowUs(); };
    io.ring.fence_status = [](void *p, int clear, uint32_t *v) {
        if (clear || !v) return -1;
        auto &self = *static_cast<Io *>(p);
        if (self.cp) return self.cpRead(A8XX_GMUAO_AHB_FENCE_STATUS, *v) ? 0 : -1;
        W::Address a{};
        return self.ringLive() && W::gmu(A8XX_GMUAO_AHB_FENCE_STATUS, a) &&
               self.read(a, *v) && *v != UINT32_MAX && !self.faulted() ? 0 : -1;
    };
    return io;
}

bool C::prepare(const Services &s, const Mailbox &mail, const Sm8750CmdDb &db,
                const A840Profile &profile, const A840ClxInput &clx, A840HostBandwidth &out) {
    const Extent all[] = {{this, sizeof *this}, {mail.qmp.data, mail.qmp.bytes},
                          {mail.ipcc.data, mail.ipcc.bytes}};
    if (boot_.stage() != A840ColdBoot::Stage::Idle || !s.held || !s.changeIrq || !s.faulted ||
        !matches(mail.qmp, {qmpBase, nullptr, qmpBytes}) ||
        !matches(mail.ipcc, {ipccBase, nullptr, ipccBytes}) || !separate(all)) return false;
    io_.svc = s;
#ifndef ADRENO830_HOST_TEST
    A830HfiIo services{};
    if (A830HfiKernelServices(&services) != kIOReturnSuccess) return false;
    io_.svc.delay = services.sleep;
    io_.svc.nowUs = services.now;
    io_.svc.lock = services.lock;
    io_.svc.unlock = services.unlock;
#endif
    if (!io_.svc.delay || !io_.svc.nowUs || !io_.svc.lock || !io_.svc.unlock ||
        !io_.held(Arena::Mailbox) || io_.faulted()) return false;
    io_.mail = mail;
    return boot_.prepare(db, profile, clx, io_, qmpBytes, ipccBytes, out);
}

IOReturn C::launch(const Registers &r, const Memory &mem) {
    if (boot_.stage() != A840ColdBoot::Stage::Platform || io_.bound || io_.faulted() ||
        !io_.held(Arena::Gpu)) return kIOReturnNotReady;
    const auto want = layout();
    const Extent all[] = {{this, sizeof *this}, {mem.image, mem.length},
                          {mem.queue.cpu, mem.queue.capacity}, {mem.cache.cpu, mem.cache.capacity},
                          {mem.dummy.cpu, mem.dummy.capacity}, {r.tcm.data, r.tcm.bytes},
                          {r.cx.data, r.cx.bytes}, {r.ao.data, r.ao.bytes}, {r.gbif.data, r.gbif.bytes},
                          {r.rscc.data, r.rscc.bytes}, {r.clocks.data, r.clocks.bytes}, {r.misc.data, r.misc.bytes},
                          {r.gx.data, r.gx.bytes}, {r.gxHigh.data, r.gxHigh.bytes},
                          {io_.mail.qmp.data, io_.mail.qmp.bytes}, {io_.mail.ipcc.data, io_.mail.ipcc.bytes}};
    A840Memory::Plan plan{};
    if (!separate(all) || !matches(r.tcm, want.tcm) || !matches(r.cx, want.cx) ||
        !matches(r.ao, want.ao) || !matches(r.gbif, want.gbif) || !matches(r.rscc, want.rscc) ||
        !matches(r.clocks, want.clocks) || !matches(r.misc, want.misc) || !matches(r.gx, want.gx) ||
        !matches(r.gxHigh, want.gxHigh) || (recovery && !matches(r.gdsc, want.gdsc)) ||
        !A840Memory::plan(mem.pageBytes, mem.logIova, mem.hfiIova, plan) ||
        mem.cache.capacity < plan.icache.bytes || mem.dummy.capacity < plan.dummy.bytes ||
        mem.queue.capacity < plan.hfi.bytes || (reinterpret_cast<uintptr_t>(mem.queue.cpu) & 3))
        return kIOReturnBadArgument;
    io_.regs = r;
    A840ClockPlan::Sample samples[6]{};
    if (!io_.cold(r, Arena::Gpu, samples)) return kIOReturnNotReady;
    io_.bound = true;
    W::Address reset{};
    uint32_t value;
    if (!W::gmu(A8XX_GMUCX_CM3_SYSRESET, reset) || !io_.read(reset, value) ||
        value != A830_GMU_CM3_SYSRESET_ASSERT || io_.faulted()) return kIOReturnNotReady;

    const A840Firmware::Bus bus{
        &io_,
        [](void *p, W::Address a, uint32_t v) { return static_cast<Io *>(p)->write(a, v); },
        [](void *p, W::Address a, uint32_t &v) { return static_cast<Io *>(p)->read(a, v); },
        [](void *p) { return static_cast<Io *>(p)->barrier(); }
    };
    const A840Startup::FaultIo irq{
        &io_, bus.write,
        [](void *p, uint32_t id) {
            auto &io = *static_cast<Io *>(p);
            return io.enableIrq(id);
        }
    };
    const A840ColdBoot::Image image{mem.image, mem.length, mem.cache, mem.dummy,
                                    bus, mem.pageBytes, mem.logIova, mem.hfiIova};
    hfi_.setIo(io_.channel());
    const auto rc = hfi_.init(reinterpret_cast<volatile uint32_t *>(mem.queue.cpu), mem.hfiIova);
    if (rc != kIOReturnSuccess) return rc;
    if (!io_.armInterrupts()) return kIOReturnIOError;
    if (io_.sleeping) {
        if (!io_.rscc(true)) {
            io_.disableIrq(gmuIrq);
            return kIOReturnIOError;
        }
        io_.sleeping = false;
    }
    const auto result = boot_.launch(samples, 6, image, io_, hfi_, irq);
    if (result != kIOReturnSuccess || io_.faulted()) {
        // Never assume the failed boot released its resources. The caller
        // must retain all mappings and recover the platform before reuse.
        if (io_.aoEnabled) io_.disableIrq(gmuIrq);
        if (io_.hfiEnabled) io_.disableIrq(hfiIrq);
        return result != kIOReturnSuccess ? result : kIOReturnIOError;
    }
    io_.live = true;
    return kIOReturnSuccess;
}

bool C::withCore(bool (*work)(void *), void *context) {
    return work && io_.live && io_.held(Arena::Gpu) &&
           boot_.withCore(io_, [&] { return work(context); });
}

bool C::probeCore(const uint32_t *dw, unsigned count, uint32_t *out) {
    if (!dw || !out || !count || !io_.live || !io_.held(Arena::Gpu)) return false;
    bool read = true;
    // A840Gx calls this only after a clean ACK and with GX_OFF clear.
    const bool held = boot_.withCore(io_, [&] {
        io_.core = true;
        for (unsigned i = 0; read && i < count; ++i) {
            W::Address a{};
            read = (W::gx(dw[i], a) || W::gbif(dw[i], a) || W::gmu(dw[i], a)) && io_.read(a, out[i]);
        }
        io_.core = false;
        return read;
    });
    return held && read;
}

bool C::withCp(bool (*work)(void *, const CpIo &), void *context, bool hold) {
    if (!work || !io_.live || !io_.held(Arena::Gpu)) return false;
    bool done = false;
    // A840Gx runs the work only after a clean ACK and with GX_OFF clear.
    const auto interval = [&] {
        io_.core = io_.cp = true;
        cp_ = io_.cpChannel();
        done = work(context, cp_);
        if (!hold || !done) io_.core = io_.cp = false;
        return done;
    };
    const bool held = hold ? boot_.holdCore(io_, interval) : boot_.withCore(io_, interval);
    // A fault latched after a good work: A840Gx released, so close the channel.
    if (!held || !cpHeld()) io_.core = io_.cp = false;
    return held && done;
}

bool C::releaseCp() {
    if (!cpHeld()) return false;
    io_.core = io_.cp = false;
    return boot_.releaseCore(io_);
}

bool C::handoff() {
    // Resolve under the hold. Never reopen the general GX window.
    auto *wptr = io_.heldWord(A8XX_CP_RB_WPTR);
    auto *change = switching ? io_.heldWord(A8XX_CP_CONTEXT_SWITCH_CNTL) : nullptr;
    auto *awake = switching ? io_.heldWord(A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE) : nullptr;
    if (!wptr || (switching && (!change || !awake)) || io_.faulted() || !releaseCp() || !io_.held(Arena::Gpu) || io_.faulted())
        return false;
    io_.wptr = wptr;
    io_.change = change;
    io_.awake = awake;
    return true;
}

IOReturn C::vote(uint32_t level) {
    if (!io_.live || !io_.held(Arena::Gpu)) return kIOReturnNotReady;
    return boot_.vote(hfi_, level);
}

bool C::busyTicks(uint64_t &ticks) {
    if (!io_.live || (!cpHeld() && !managed())) return false;
    auto get = [&](uint32_t dw, uint32_t &word) {
        W::Address a{};
        return !io_.faulted() && W::gmu(dw, a) && io_.read(a, word);
    };
    uint64_t value;
    if (!sampleBusy(get, value) || !io_.held(Arena::Gpu) || io_.faulted()) return false;
    ticks = value;
    return true;
}

bool C::busyCounter(bool on) {
    W::Address a{};
    return io_.live && managed() && !io_.faulted() && W::gmu(A8XX_GMUCX_POWER_COUNTER_ENABLE, a) &&
           io_.write(a, on ? A830_GMU_POWER_COUNTER_ENABLE_VALUE : 0);
}

// Sequential CX reads, as in y38 a6xx_gmu.c:144-158,288-296. No OOB request or GX access.
bool C::gxPower(uint32_t &rpmh, uint32_t &pwrClk) {
    uint32_t state, status;
    W::Address a{};
    if (!io_.live || (!cpHeld() && !managed()) || io_.faulted() ||
        !W::gmu(A8XX_GMUCX_RPMH_POWER_STATE, a) || !io_.read(a, state) || state == UINT32_MAX || io_.faulted() ||
        !W::gmu(A8XX_GMUCX_GFX_PWR_CLK_STATUS, a) || !io_.read(a, status) || status == UINT32_MAX ||
        !io_.held(Arena::Gpu) || io_.faulted()) return false;
    rpmh = state;
    pwrClk = status;
    return true;
}

bool C::Io::signal(uint32_t dw, uint32_t v) {
    W::Address a{};
    return W::gmu(dw, a) && write(a, v);
}

// y38 a6xx_gmu.c, a6xx_rpmh_start/stop. Never leave a request
// asserted on timeout while we still have the lease.
bool C::Io::rscc(bool wake) {
    W::Address a{}, busy{};
    const uint32_t req = wake ? A830_GMU_RSCC_CONTROL_WAKE : A830_GMU_RSCC_CONTROL_SLEEP;
    if (wake && (!signal(A8XX_GMUCX_CX_FALNEXT_INTF, A830_GMU_CX_FAL_VETO) ||
                 !signal(A8XX_GMUCX_CX_FAL_INTF, A830_GMU_CX_FAL_VETO))) return false;
    if (!signal(A8XX_GMUAO_RSCC_CONTROL_REQ, req)) return false;
    const bool done = wake
        ? W::gmu(A8XX_GMUAO_RSCC_CONTROL_ACK, a) && poll(a, req, req, 100, 10000) &&
          W::rscc(A8XX_RSCC_SEQ_BUSY_DRV0, busy) && poll(busy, 0, UINT32_MAX, 100, 10000)
        : W::rscc(A8XX_RSCC_RSC_STATUS0_DRV0, a) && poll(a, 1u << 30, 1u << 30, 100, 10000);
    return signal(A8XX_GMUAO_RSCC_CONTROL_REQ, 0) && done && !faulted();
}

// The GX power switch by hand, y38 a6xx_gmu.c:1303-1328 ("GX GDSC collapse should be triggered only when it is stuck ON") and
// gdsc.c gdsc_gx_disable: the GMU owns this domain, and its recovery is the one time the host turns it off. Linux holds a GX
// rail vote of its own meanwhile (gxclkctl's power domain); this board has none, so it is done as A830Gmu::forceOff does it,
// before the GMU's RSC is put to sleep: until then the GMU's last votes hold the rail. The switch is read and written with GX
// on alone. SW_COLLAPSE stays set, as Linux leaves it: the power cycle of CX that follows and the GMU's next start own it.
bool C::Io::collapseGx() {
    constexpr uint32_t off = A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    W::Address power{};
    uint32_t status;
    if (!W::gmu(A8XX_GMUCX_GFX_PWR_CLK_STATUS, power) || !read(power, status) || status == UINT32_MAX) return false;
    if ((status & off) == off) return true;
    if (status & A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_GDSC_OFF) return true;   // the switch is open, its clock bit lags
    if (!held(Arena::Gpu) || regs.gdsc.bytes != 8) return false;
    const uint32_t control = load(regs.gdsc.data);
    if (control == UINT32_MAX) return false;
    store(regs.gdsc.data, control | SM8750_GDSC_SW_COLLAPSE);
    const auto start = nowUs();
    for (unsigned i = 0;; ++i) {
        report.gdsc = load(regs.gdsc.data + 1);
        if (report.gdsc == UINT32_MAX) return false;
        if (report.gdsc & SM8750_GDSC_CFG_POWER_DOWN_COMPLETE) break;
        if (nowUs() - start >= A830_T_GX_GDSC_OFF_US || i == A830_T_GX_GDSC_OFF_US / A830_POLL_STEP_US ||
            !delay(A830_POLL_STEP_US)) return false;
    }
    report.collapsed = true;
    return held(Arena::Gpu);
}

// y38 a8xx_recover, a6xx_gmu_force_off, a8xx_bus_clear_pending_transactions.
// Recovery-only accesses stay private. Neither the managed ring
// nor the normal CP channel acquires a new register permission.
bool C::Io::forceOff(A830Hfi &hfi) {
    report = {};
    report.step = Halt::Gate;
    W::Address a{}, power{}, fence{};
    static_assert(W::gxFirst <= A8XX_RBBM_GBIF_HALT && A8XX_RBBM_GBIF_HALT_ACK <= W::gxLast &&
                  A8XX_CP_SQE_CNTL >= W::gxFirst && A8XX_CP_SQE_CNTL <= W::gxLast);
    constexpr auto keep = A8XX_GMUCX_PWR_COL_KEEPALIVE - A8XX_GMUCX_ICACHE_CONFIG;
    constexpr auto clr = A8XX_GMUAO_AHB_FENCE_STATUS_CLR - A8XX_GMUAO_AO_HOST_INTERRUPT_CLR;
    if (!recovery || !bound || live || cp || core || !held(Arena::Gpu) || keep >= regs.cx.bytes / 4 ||
        clr >= regs.ao.bytes / 4 || !W::gmu(A8XX_GMUCX_GFX_PWR_CLK_STATUS, power) ||
        !W::gmu(A8XX_GMUAO_AHB_FENCE_CTRL, fence)) return false;
    auto on = [&] {
        uint32_t status, ctrl;
        return read(power, status) && !(status & A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF) &&
               read(fence, ctrl) && ctrl == A830_AHB_FENCE_CTRL_ALLOW && held(Arena::Gpu);
    };
    if (!read(power, report.before) || report.before == UINT32_MAX) return false;
    // y38 stops the SQE only if GX is on (gx_is_on), and goes on either way. With GX off, or the GMU in between with its
    // fence closed, nothing on the GX side is touched before the GMU is out of the way.
    store(regs.cx.data + keep, 1);
    bool awake = on();
    if (awake) {
        // y38 a8xx_fault_detect_irq: a stalled SMMU fault has a different owner.
        static_assert(W::gxFirst <= A8XX_RBBM_MISC_STATUS && A8XX_RBBM_MISC_STATUS <= W::gxLast);
        const uint32_t misc = load(regs.gx.data + (A8XX_RBBM_MISC_STATUS - W::gxFirst));
        awake = on();
        if (awake && (misc & A8XX_RBBM_MISC_STATUS_SMMU_STALLED_ON_FAULT)) {
            store(regs.cx.data + keep, 0);
            return false;
        }
        if (awake) store(regs.gx.data + (A8XX_CP_SQE_CNTL - W::gxFirst), A830_CP_SQE_CNTL_HALT);
    }
    if (!held(Arena::Gpu)) return false;
    store(regs.cx.data + keep, 0);
    report.step = Halt::Queues;
    hfi.stop();
    if (!hfi.retireLinuxQueue()) return false;
    report.step = Halt::Interrupts;
    if (!disableIrq(gmuIrq) || !disableIrq(hfiIrq) ||
        !signal(A8XX_GMUAO_AO_HOST_INTERRUPT_MASK, UINT32_MAX) ||
        !signal(A8XX_GMUCX_GMU2HOST_INTR_MASK, UINT32_MAX) ||
        !signal(A8XX_GMUCX_CX_FALNEXT_INTF, A830_GMU_CX_FAL_VETO)) return false;
    report.step = Halt::Firmware;
    uint32_t ao, info;
    if (!W::gmu(A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS, a) || !read(a, ao) ||
        (ao & A830_GMU_AO_WDOG_BITE) || !W::gmu(A8XX_GMUCX_GMU2HOST_INTR_INFO, a) ||
        !read(a, info) || (info & (A830_GMU2HOST_CM3_FAULT | A830_GMU2HOST_CM3_FAULT_LINUX))) return false;
    report.step = Halt::Votes;
    for (unsigned i = 0; i < A8XX_RSCC_TCS_COUNT; ++i) {
        const unsigned limit = i == 3 || i == 7 || i == 9 ? 1000 : 10000;
        if (!W::rscc(A8XX_RSCC_TCS_DRV0_STATUS(i), a) ||
            !poll(a, A8XX_RSCC_TCS_IDLE, A8XX_RSCC_TCS_IDLE, 100, limit)) return false;
    }
    if (!held(Arena::Gpu)) return false;
    report.step = Halt::Reset;
    store(regs.ao.data + clr, A830_AHB_FENCE_STATUS_CLR_VALUE);
    if (!write(fence, A830_AHB_FENCE_CTRL_ALLOW) ||
        !signal(A8XX_GMUCX_CM3_SYSRESET, A830_GMU_CM3_SYSRESET_ASSERT) ||
        !W::gmu(A8XX_GMUCX_CM3_SYSRESET, a)) return false;
    uint32_t reset, status;
    if (!read(a, reset) || reset != A830_GMU_CM3_SYSRESET_ASSERT || !read(power, status) || status == UINT32_MAX) return false;

    // y38 adreno_gpu.h:267-279, spin_until uses ADRENO_IDLE_TIMEOUT.
    constexpr unsigned haltUs = 1000 * 1000;
    // Off by the GMU's own hand: its side of the bus is off with it. Nobody turns it on again, the CM3 is in reset.
    report.wasOff = (status & A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF) == A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    if (!report.wasOff) {
        report.step = Halt::GxBus;
        if (!on()) return false;
        store(regs.gx.data + (A8XX_RBBM_GBIF_HALT - W::gxFirst), A8XX_RBBM_GBIF_HALT_GX);
        const auto start = nowUs();
        for (unsigned i = 0; ; ++i) {
            if (!on()) return false;
            const uint32_t ack = load(regs.gx.data + (A8XX_RBBM_GBIF_HALT_ACK - W::gxFirst));
            if (ack == UINT32_MAX) return false;
            if (ack & A8XX_RBBM_GBIF_HALT_GX) break;
            if (nowUs() - start >= haltUs || i == haltUs / A830_POLL_STEP_US || !delay(A830_POLL_STEP_US))
                return false;
        }
    }
    report.step = Halt::CxBus;
    W::Address halt{}, ack{};
    if (!W::gbif(A8XX_GBIF_HALT, halt) || !W::gbif(A8XX_GBIF_HALT_ACK, ack)) return false;
    auto drain = [&](uint32_t mask) {
        return write(halt, mask) && poll(ack, mask, mask, A830_POLL_STEP_US, haltUs);
    };
    if (!drain(A8XX_GBIF_HALT_CLIENT) || !drain(A8XX_GBIF_HALT_ARB) || !write(halt, 0)) return false;
    report.step = Halt::GxPower;
    if (!collapseGx()) return false;
    // a6xx_gpu_sw_reset returns immediately on A8xx. Demand a real collapse: the switch's own word, or both bits of the
    // GMU's view of GX.
    report.step = Halt::Sleep;
    constexpr uint32_t off = A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    if (!rscc(false) || !read(power, report.after) || report.after == UINT32_MAX || !held(Arena::Gpu)) return false;
    if (!report.collapsed && (report.after & off) != off) return false;
    report.step = Halt::Done;
    return true;
}

bool C::halt() {
    if (!recovery || !managed() || !io_.live || cpHeld() || !io_.held(Arena::Gpu) || io_.faulted()) return false;
    io_.revoke();
    io_.live = false;
    return io_.forceOff(hfi_) && retire();
}

bool C::rest() {
    if (!recovery || !managed() || !io_.live || cpHeld() || !io_.held(Arena::Gpu) || io_.faulted()) return false;
    io_.revoke();
    const bool slept = boot_.sleep(io_, hfi_);
    slumbered_ = boot_.stopStep();
    io_.live = false;
    // AO may keep a diagnostic through the power cycle, the HFI's word one through a CX that stays on, and the next start
    // refuses one it did not see come: y38 clears them all there (a6xx_gmu.c:1393,1424).
    return (slept || io_.forceOff(hfi_)) && io_.signal(A8XX_GMUAO_AO_HOST_INTERRUPT_CLR, UINT32_MAX) &&
           io_.signal(A8XX_GMUCX_GMU2HOST_INTR_CLR, UINT32_MAX) && retire();
}

// The RSC sleeps and CM3 is in reset: the next launch() is a first one again.
bool C::retire() {
    if (!io_.held(Arena::Gpu)) return false;
    io_.kept = {load(io_.regs.misc.data), UINT32_MAX};
    io_.sleeping = true;
    io_.bound = false;
    boot_.retired();
    hfi_ = {};
    return true;
}

bool C::sleep() {
    if (managed() || !io_.live || !io_.held(Arena::Gpu) || !boot_.sleep(io_, hfi_)) return false;
    io_.live = false;
    return true;
}
