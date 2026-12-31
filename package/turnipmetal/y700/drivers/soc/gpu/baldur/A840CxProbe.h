// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "A840Cx.h"
#include "A840GmuProbe.h"
#include "A840Trace.h"
#include "BaldurGpuBoard.h"
#include "../Sm8750Gpu/adreno830/A830Regs.h"

// baldur-gpu-cx=1: A840Cx::start on the cold GPUCC with every access
// traced, then, only if it reports every clock running, a few GMU CX words.
// A diagnostic for a kernel with no other GPU user (bare boot, no firmware
// loader): it holds no lease and never stops; the next reset clears what it
// set. Nothing outside GCC's GPU votes, GPUCC and those GMU reads.
//
// Records (A840Trace, tools/baldur-gpu-trace.py) from index 0: two accesses
// each, {address, value, address, value}. Bit 1 of an address marks a
// write, bit 0 an access the adapter refused, address 0 an empty slot. A
// read equal to the previous access (a poll that has not changed) is not
// traced again. The last record is the summary {'CXUP', version, result,
// accesses}: result bit 0 start returned true, bit 1 ready, bit 2
// retained, bit 3 the GMU words were read, bit 4 A840GmuProbe ran (asked
// for with deep, only when ready) without a refused access.
namespace A840CxProbe {
constexpr uint32_t magic = 0x50555843, version = 2;   // "CXUP"
constexpr uint32_t stored = 2, refused = 1;
// GPU-relative dwords (A830Regs.h): CM3 reset, GX power and clock status,
// then the 19.2 MHz always-on counter twice, 100 us apart.
constexpr uint32_t gmu[] = {A8XX_GMUCX_CM3_SYSRESET, A8XX_GMUCX_GFX_PWR_CLK_STATUS,
                            A8XX_GMUCX_AO_COUNTER_LO, A8XX_GMUCX_AO_COUNTER_HI};
constexpr uint32_t gmuPa(uint32_t dw) { return uint32_t(BaldurGpuBoard::gpuBase + 4ull * dw); }
static_assert(gmuPa(A8XX_GMUCX_CM3_SYSRESET) >= BaldurGpuBoard::gmuBase &&
              gmuPa(A8XX_GMUCX_AO_COUNTER_HI) < BaldurGpuBoard::gpuccBase);

// Raw: bool read(uint32_t pa, uint32_t &), bool write(uint32_t pa, uint32_t),
// void delay(uint32_t us). Each a single completed 32-bit device access.
// And for A840GmuProbe, instantiated even when deep is false: uint64_t
// ticks() and uint32_t frequency().
template<class Raw, class Sink> class Recorder {
public:
    Recorder(Raw &raw, uint32_t session, Sink sink) : raw_(raw), sink_(sink), session_(session) {}
    // A840Cx's Io.
    bool held() const { return true; }
    bool read(A840Cx::Space s, uint32_t offset, uint32_t &v) { return load(pa(s, offset), v); }
    bool write(A840Cx::Space s, uint32_t offset, uint32_t v) {
        const uint32_t a = pa(s, offset);
        const bool ok = raw_.write(a, v);
        put(a | stored | (ok ? 0 : refused), v);
        last_ = 0;
        return ok;
    }
    bool delay(uint32_t us) { raw_.delay(us); return true; }

    bool load(uint32_t a, uint32_t &v) {
        v = 0;
        const bool ok = raw_.read(a, v);
        if (!ok) put(a | refused, 0);
        else if (a != last_ || v != lastValue_) put(a, v);
        last_ = ok ? a : 0;
        lastValue_ = v;
        return ok;
    }
    // A840GmuProbe's Io: a traced store at a physical address, a whole
    // record of its own, and a read traced only if it is nonzero and asked.
    bool store(uint32_t a, uint32_t v) {
        const bool ok = raw_.write(a, v);
        put(a | stored | (ok ? 0 : refused), v);
        last_ = 0;
        return ok;
    }
    void record(const uint32_t (&words)[4]) {
        flush();
        A840Trace::emit(session_, index_++, words, sink_);
    }
    enum Quiet { Refused, Read, Traced };
    Quiet quiet(uint32_t a, uint32_t &v, bool trace) {
        v = 0;
        last_ = 0;
        if (!raw_.read(a, v)) { put(a | refused, 0); return Refused; }
        if (!v || !trace) return Read;
        put(a, v);
        return Traced;
    }

    unsigned finish(uint32_t result) {
        flush();
        const uint32_t summary[4] = {magic, version, result, accesses_};
        A840Trace::emit(session_, index_++, summary, sink_);
        return index_;
    }

private:
    static uint32_t pa(A840Cx::Space s, uint32_t offset) {
        return uint32_t(s == A840Cx::Space::Gcc ? BaldurGpuBoard::gccBase : BaldurGpuBoard::gpuccBase) + offset;
    }
    void put(uint32_t a, uint32_t v) {
        ++accesses_;
        if (!half_) {
            pending_[0] = a;
            pending_[1] = v;
            half_ = true;
            return;
        }
        emit(pending_[0], pending_[1], a, v);
        half_ = false;
    }
    void flush() {
        if (half_) emit(pending_[0], pending_[1], 0, 0);
        half_ = false;
    }
    void emit(uint32_t a0, uint32_t v0, uint32_t a1, uint32_t v1) {
        const uint32_t words[4] = {a0, v0, a1, v1};
        A840Trace::emit(session_, index_++, words, sink_);
    }
    Raw &raw_;
    Sink sink_;
    uint32_t session_, index_ = 0, accesses_ = 0, pending_[2] = {}, last_ = 0, lastValue_ = 0;
    bool half_ = false;
};

// Returns the number of records emitted.
template<class Raw, class Sink>
unsigned run(Raw &raw, uint32_t session, Sink sink, bool deep = false)
{
    Recorder<Raw, Sink> io(raw, session, sink);
    A840Cx cx;
    const bool started = cx.start(io);
    uint32_t result = (started ? 1 : 0) | (cx.ready() ? 2 : 0) | (cx.retained() ? 4 : 0);
    if (started && cx.ready()) {
        uint32_t v;
        bool ok = true;
        for (auto dw : gmu) ok = io.load(gmuPa(dw), v) && ok;
        raw.delay(100);
        ok = io.load(gmuPa(A8XX_GMUCX_AO_COUNTER_LO), v) && io.load(gmuPa(A8XX_GMUCX_AO_COUNTER_HI), v) && ok;
        if (ok) result |= 8;
        if (deep && A840GmuProbe::run(io, raw)) result |= 16;
    }
    return io.finish(result);
}
}
