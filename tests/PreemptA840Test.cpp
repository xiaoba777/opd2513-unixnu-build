// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeAdrenoPreempt.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

struct MockRegs {
    std::vector<std::pair<uint32_t, uint32_t>> gpuWrites;
    std::vector<std::pair<uint32_t, uint32_t>> gmuWrites;
    uint32_t cntl = 0;
    uint32_t rbbmStatus = 0;
    uint32_t rptr = 0;
    uint32_t wptr = 0;
    uint64_t nowUs = 1000;
};

static int gpuWr(void *cookie, uint32_t reg, uint32_t val) {
    auto *m = static_cast<MockRegs *>(cookie);
    m->gpuWrites.emplace_back(reg, val);
    if (reg == 0x08c0u) m->cntl = val;
    return 0;
}
static int gpuRd(void *cookie, uint32_t reg, uint32_t *val) {
    auto *m = static_cast<MockRegs *>(cookie);
    if (reg == 0x08c0u) *val = m->cntl;
    else if (reg == 0x0012u) *val = m->rbbmStatus;
    else if (reg == 0x0806u) *val = m->rptr;
    else if (reg == 0x0807u) *val = m->wptr;
    else *val = 0;
    return 0;
}
static int barrierFn(void *) { return 0; }
static int gmuWr(void *cookie, uint32_t dw, uint32_t val) {
    auto *m = static_cast<MockRegs *>(cookie);
    m->gmuWrites.emplace_back(dw, val);
    return 0;
}
static uint64_t clockNow(void *cookie) { return static_cast<MockRegs *>(cookie)->nowUs; }

int main() {
    alignas(64) uint8_t rec0[64] = {}, rec1[64] = {}, info0[64] = {}, info1[64] = {};
    MockRegs m;
    NativeAdrenoPreemptIo io{&m, gpuWr, gpuRd, barrierFn, &m, gmuWr};
    NativeAdrenoPreemptRings rings{
        {0x10000000ull, 0x11400000ull},
        {0x20000000ull, 0x20001000ull},
        {rec0, rec1},
        {info0, info1},
    };
    NativeAdrenoPreempt p;

    // 1. attach(): aperture PIPE_BR -> RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE=1 -> aperture NONE -> SMMU_INFO=0
    assert(p.attach(&io, rings, 0, clockNow, &m) == kIOReturnSuccess);
    assert(p.attached());
    assert(m.gpuWrites.size() == 5);
    assert(m.gpuWrites[0].first == 0x081cu && m.gpuWrites[0].second == 0x1000u);
    assert(m.gpuWrites[1].first == 0x8e50u && m.gpuWrites[1].second == 1u);
    assert(m.gpuWrites[2].first == 0x081cu && m.gpuWrites[2].second == 0u);
    assert(m.gpuWrites[3].first == 0x08c1u && m.gpuWrites[3].second == 0u);
    assert(m.gpuWrites[4].first == 0x08c2u && m.gpuWrites[4].second == 0u);

    // 2. trigger(): GMU keepalive 0x1f7e5=1, SMMU info (0x08c1/2), restore addr (0x08c3/4), CNTL (0x08c0=0x341)
    m.gpuWrites.clear();
    m.gmuWrites.clear();
    assert(p.trigger(1, true));
    assert(p.inFlight() && p.next() == 1 && p.loaded() == 0);
    assert(m.gmuWrites.size() == 1 && m.gmuWrites[0].first == 0x1f7e5u && m.gmuWrites[0].second == 1u);
    assert(m.gpuWrites.size() == 5);
    assert(m.gpuWrites[0].first == 0x08c1u && m.gpuWrites[0].second == 0x20001000u);
    assert(m.gpuWrites[1].first == 0x08c2u && m.gpuWrites[1].second == 0u);
    assert(m.gpuWrites[2].first == 0x08c3u && m.gpuWrites[2].second == 0x11400000u);
    assert(m.gpuWrites[3].first == 0x08c4u && m.gpuWrites[3].second == 0u);
    assert(m.gpuWrites[4].first == 0x08c0u && m.gpuWrites[4].second == 0x341u);

    // 3. Gen8 complete(): STOP (0x341), BUSY saving (0x10), BUSY|STOP restoring (0x11) must stay pending.
    m.nowUs = 1250;
    m.cntl = 0x341u;
    assert(!p.complete() && p.inFlight());
    m.cntl = 0x10u;
    assert(!p.complete() && p.inFlight());
    m.cntl = 0x11u;
    assert(!p.complete() && p.inFlight());

    // 4. idleStuck(): false while BUSY is set; true only when STOP set, BUSY clear, idle, RPTR == WPTR.
    uint32_t hwWptr = 0;
    m.rbbmStatus = 1u; // CP_AHB_BUSY_CX_MASTER ignored
    m.rptr = 42u;
    m.wptr = 42u;
    m.cntl = 0x11u;
    assert(!p.idleStuck(&hwWptr));
    m.cntl = 0x341u;
    assert(p.idleStuck(&hwWptr) && hwWptr == 42u);
    m.rbbmStatus = 0x4u;
    assert(!p.idleStuck(&hwWptr));
    m.rbbmStatus = 0u;
    m.wptr = 43u;
    assert(!p.idleStuck(&hwWptr));

    // Only CNTL == 0x00 completes the Gen8 switch.
    m.cntl = 0x00u;
    assert(p.complete());
    assert(!p.inFlight() && p.loaded() == 1);
    assert(p.stats().triggers == 1 && p.stats().completed == 1 && p.stats().last_us == 250);

    // 5. releaseKeepalive(): clears GMU keepalive 0x1f7e5=0
    m.gmuWrites.clear();
    assert(p.releaseKeepalive());
    assert(m.gmuWrites.size() == 1 && m.gmuWrites[0].first == 0x1f7e5u && m.gmuWrites[0].second == 0u);
    assert(p.detach() == kIOReturnSuccess);
    std::puts("PreemptA840Test passed");
    return 0;
}
