// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A830Regs.h"
#include "A830SelfTest.h"
#include "AdrenoPM4.h"
#include "../../../common/include/Sm8750Observe.h"

// Does the GPU see what the CPUs hold in their caches, and they what it writes? Asked of the hardware in every start, before the GPU
// is published (BaldurGpuCoherence.cpp). Upstream's GPU core takes it for granted: every surface and every page of a program is
// mapped write-back and Inner Shareable, and a changed page table is published with a dsb alone. There is no other way in it, so a
// GPU that does not pass is not published; erhai refuses in the same case (A830SelfTest::coherence).
//
// Why it should hold here: Linux's kaanapali.dtsi marks adreno_smmu dma-coherent, its Adreno 840 has
// ADRENO_QUIRK_HAS_CACHED_COHERENT, and the SMMU's walks of our tables, write-back from the start, are right.
namespace BaldurGpuCoherence {
// The first of the four is upstream's V9a (A830SelfTest::checkV9a), whose class wants erhai's interrupt and fence objects: 64 lines
// of a page written through the kernel's cacheable view and left dirty, read by the CP through a write-back mapping
// into non-cacheable memory, eight times with other values.
constexpr unsigned kLines = 64, kLineWords = 16, kRounds = 8;
constexpr size_t kStreamWords = kLines * 6 + 8;
static_assert(kLines * kLineWords * 4 == 4096);

// Never 0, what the output holds before each round, and no two rounds or lines alike.
constexpr uint32_t pattern(unsigned round, unsigned line, unsigned word) {
    return 0x84000000u | round << 16 | line << 8 | word << 4 | 5;
}

struct Result {
    unsigned rounds;   // that matched
    unsigned stale;    // words of the first round that did not
    bool ran;          // every submission completed
    bool coherent() const { return ran && rounds == kRounds; }
};

// page: the 4 KiB through a cacheable view, pageIova its write-back read-only mapping; out: kLines words of
// non-cacheable memory at outIova. run(words, count) submits and waits, false when that fails; barrier() orders the
// CPU's accesses.
template <class Run, class Barrier>
Result check(volatile uint32_t *page, uint64_t pageIova, volatile uint32_t *out, uint64_t outIova, Run &&run,
             Barrier &&barrier) {
    static uint32_t stream[kStreamWords];
    uint64_t from[kLines], to[kLines];
    for (unsigned line = 0; line < kLines; ++line) {
        from[line] = pageIova + line * kLineWords * 4;
        to[line] = outIova + line * 4;
    }
    Result result{};
    // The GPU's own caches are invalidated first: a line of the last round there would be ours, not the CPU's.
    const size_t count = A830SelfTest::copyWords(from, to, kLines, true, stream, kStreamWords);
    if (!count) return result;
    for (unsigned round = 0; round < kRounds; ++round) {
        for (unsigned line = 0; line < kLines; ++line) {
            for (unsigned word = 0; word < kLineWords; ++word) page[line * kLineWords + word] = pattern(round, line, word);
            out[line] = 0;
        }
        barrier();
        if (!run(stream, count)) return result;
        barrier();
        for (unsigned line = 0; line < kLines; ++line) result.stale += out[line] != pattern(round, line, 0);
        if (result.stale) break;
        ++result.rounds;
    }
    result.ran = true;
    return result;
}

// All four run, whatever the one before said.
//   V4   a new leaf that is left in the CPU's cache is there for the SMMU's walk
//   V9a  the CP reads what the CPUs hold dirty (check() above)
//   V9b  the CPUs read what the CP wrote over lines they hold, with no maintenance
//   V9c  the same of the 2D engine, whose way to memory is the color cache; the clean behind it is where an A740 once hung
// Upstream runs one round of V4, V9b and V9c, and in V9c drops the CPUs' lines before it looks. Eight rounds with other values here,
// for a line may have left the cache by itself, and V9c looks both ways: wrong is what the CPUs read first, lost what is still
// wrong in memory behind their caches.
//
// V9c runs as A840CpStart::fill does, whose pass over non-cacheable memory works in every start of this board: from an indirect
// buffer, with that packet for its first one. The target's attributes are the one thing that is new. Upstream sends the stream
// in the ring itself, which nobody has tried here.
enum Which : uint8_t { V4, V9a, V9b, V9c, kChecks };
enum class Verdict : uint8_t { NotRun, Running, Pass, Wrong, NotSetUp, NoEnd };
enum class Page : uint8_t { NewLeaf, ReadOnly, Writable };
struct Check {
    Verdict verdict;
    uint8_t rounds;    // that matched
    uint16_t wrong;    // words of the first round that did not
    uint16_t lost;     // of those, the ones wrong in memory too (V9b, V9c)
};
struct Report {
    Check check[kChecks];
    uint32_t fsr;       // the first fault of the GPU's context bank, 0: none
    uint64_t far;
    Which faultIn;      // the check it was found behind; kChecks: before the first
    const char *gpu;    // null until the checks are over; then what became of the GPU
    bool pass() const {
        for (const Check &c : check) if (c.verdict != Verdict::Pass) return false;
        return !fsr;
    }
};
constexpr const char *name(Which w) {
    constexpr const char *names[kChecks] = {"V4", "V9a", "V9b", "V9c"};
    return names[w];
}
constexpr const char *name(Verdict v) {
    constexpr const char *names[] = {"not run", "running", "pass", "wrong", "not set up", "did not end"};
    return names[unsigned(v)];
}

// "baldur-gpu-coherence", one line. False: cut.
constexpr size_t kTextMax = 512;
inline bool text(const Report &r, char (&out)[kTextMax]) {
    sm8750observe::Text text{out, kTextMax};
    for (unsigned i = 0; i < kChecks; ++i) {
        const Check &c = r.check[i];
        text.add("%s: %s, rounds %u of %u, wrong %u, lost %u; ", name(Which(i)), name(c.verdict), unsigned(c.rounds), kRounds,
            unsigned(c.wrong), unsigned(c.lost));
    }
    if (r.fsr) text.add("fault: %s, FSR %#x, FAR %#llx; ", r.faultIn == kChecks ? "earlier" : name(r.faultIn), r.fsr,
                   (unsigned long long)r.far);
    text.add("all: %s; GPU: %s", r.pass() ? "pass" : r.gpu ? "not passed" : "open", r.gpu ? r.gpu : "not published yet");
    return !text.truncated;
}

constexpr unsigned kPageWords = kLines * kLineWords, kTableWords = 16;
// The 2D pass leaves the last lines of the page alone, as fill's does.
constexpr unsigned kFillWords = kPageWords - 4 * kLineWords;
constexpr uint32_t kFill = 0xc9c9c9c9;
constexpr size_t kIbWords = 64;

// What the four need of the kernel. The page is one of ordinary cacheable memory at pageIova.
struct Buffers {
    uint64_t pageIova;
    volatile uint32_t *out;   // kLines words, non-cacheable
    uint64_t outIova;
    volatile uint32_t *ib;    // kIbWords, non-cacheable, which the GPU may read without privilege
    uint64_t ibIova;
    uint32_t ccu;             // the board's RB_CCU_CACHE_CNTL without GMEM
};

// Peer:
//   volatile uint32_t *map(Page)   the page's cacheable view once the GPU has it, null: not; NewLeaf non-cacheable and its table
//                                  page only ordered, the others write-back
//   bool unmap()
//   void clean(), drop()           the CPUs' lines of the page written back; and invalidated too
//   bool run(words, count)         submits and waits, for a bounded time; false: it did not end
//   void barrier()
//   uint32_t fault(uint64_t &far)  the GPU's context bank's fault since the last call, cleared: a latched one stops the publish
//   void told(Which, const Check &)
// False: a submission did not end. The page then stays mapped, nothing more was submitted, and the ring is of no use to a client.
template <class Peer> bool checkAll(Peer &p, const Buffers &b, Report &r) {
    static uint32_t stream[kStreamWords];
    static uint64_t from[kLines], to[kLines];
    static uint32_t values[kLines];
    const auto old = [](unsigned round, unsigned word) { return 0xb0000000u | round << 16 | word; };
    const auto fault = [&](Which w) {
        uint64_t far = 0;
        const uint32_t fsr = p.fault(far);
        if (!fsr || r.fsr) return fsr != 0;
        r.faultIn = w;
        r.far = far;
        r.fsr = fsr;
        return true;
    };
    // The page as the CPUs left it, every line of it in their caches and clean.
    const auto held = [&](volatile uint32_t *page, unsigned round) {
        for (unsigned i = 0; i < kPageWords; ++i) page[i] = old(round, i);
        p.barrier();
        p.clean();
        for (unsigned i = 0; i < kPageWords; ++i) (void)page[i];
        p.barrier();
    };
    // wrong as the CPUs read, then behind their caches if any is.
    const auto look = [&](volatile uint32_t *page, Check &c, auto want) {
        p.barrier();
        const auto count = [&] {
            uint16_t n = 0;
            for (unsigned i = 0; i < kPageWords; ++i) n += page[i] != want(i);
            return n;
        };
        if (!(c.wrong = count())) return true;
        p.drop();
        c.lost = count();
        return false;
    };

    // Every stream starts as a submission does: what the GPU's own caches kept of the last round is forgotten.
    const size_t head = A830SelfTest::copyWords(nullptr, nullptr, 0, true, stream, kStreamWords);

    const auto table = [&](Check &c) {
        for (unsigned word = 0; word < kTableWords; ++word) {
            from[word] = b.pageIova + 4 * word;
            to[word] = b.outIova + 4 * word;
        }
        const size_t count = A830SelfTest::copyWords(from, to, kTableWords, true, stream, kStreamWords);
        for (; c.rounds < kRounds; ++c.rounds) {
            volatile uint32_t *page = p.map(Page::NewLeaf);
            if (!page) return Verdict::NotSetUp;
            for (unsigned word = 0; word < kTableWords; ++word) {
                page[word] = pattern(c.rounds, 0, word);
                b.out[word] = 0;
            }
            p.barrier();
            p.clean();   // the data: the walk alone is asked
            if (!p.run(stream, count)) return Verdict::NoEnd;
            p.barrier();
            for (unsigned word = 0; word < kTableWords; ++word) c.wrong += b.out[word] != pattern(c.rounds, 0, word);
            const bool faulted = fault(V4);
            if (!p.unmap()) return Verdict::NotSetUp;
            if (c.wrong || faulted) return Verdict::Wrong;
        }
        return Verdict::Pass;
    };
    const auto reads = [&](Check &c) {
        volatile uint32_t *page = p.map(Page::ReadOnly);
        if (!page) return Verdict::NotSetUp;
        const Result read = BaldurGpuCoherence::check(
            page, b.pageIova, b.out, b.outIova, [&](const uint32_t *words, size_t n) { return p.run(words, n); },
            [&] { p.barrier(); });
        c.rounds = uint8_t(read.rounds);
        c.wrong = uint16_t(read.stale);
        if (!read.ran) return Verdict::NoEnd;
        if (!p.unmap()) return Verdict::NotSetUp;
        return read.coherent() ? Verdict::Pass : Verdict::Wrong;
    };
    const auto writes = [&](Check &c) {
        volatile uint32_t *page = p.map(Page::Writable);
        if (!page) return Verdict::NotSetUp;
        bool good = true;
        (void)A830SelfTest::copyWords(nullptr, nullptr, 0, true, stream, kStreamWords);
        for (unsigned line = 0; line < kLines; ++line) to[line] = b.pageIova + 4 * kLineWords * line;
        while (good && c.rounds < kRounds) {
            const unsigned round = c.rounds;
            held(page, round);
            for (unsigned line = 0; line < kLines; ++line) values[line] = pattern(round, line, 0);
            const size_t count = A830SelfTest::fillWords(to, values, kLines, stream + head, kStreamWords - head);
            if (!count) return Verdict::NotSetUp;
            if (!p.run(stream, head + count)) return Verdict::NoEnd;
            good = look(page, c, [&](unsigned i) {
                return i % kLineWords ? old(round, i) : pattern(round, i / kLineWords, 0);
            });
            c.rounds += good;
        }
        if (!p.unmap()) return Verdict::NotSetUp;
        return good ? Verdict::Pass : Verdict::Wrong;
    };
    const auto blits = [&](Check &c) {
        uint32_t ib[kIbWords];
        const size_t words = A830SelfTest::blitWords(b.pageIova, 4 * kFillWords, kFill, b.ccu, ib, kIbWords);
        // BV never enters an indirect buffer here, and BR would wait for it at the sync point (A840CpStart.h, step 13).
        size_t count = A830SelfTest::copyWords(nullptr, nullptr, 0, true, stream, kStreamWords);
        if (!words || count != head || ib[1] != (A8XX_CP_THREAD_SYNC | A8XX_CP_THREAD_BR) ||
            AdrenoPM4Type7(A8XX_PM4_CP_INDIRECT_BUFFER, 3, &stream[count]) != AdrenoPM4Success) return Verdict::NotSetUp;
        ib[1] = A8XX_CP_THREAD_BR | A8XX_CP_THREAD_CONCURRENT_BIN_DISABLE;
        for (size_t i = 0; i < words; ++i) b.ib[i] = ib[i];
        stream[count + 1] = uint32_t(b.ibIova);
        stream[count + 2] = uint32_t(b.ibIova >> 32);
        stream[count + 3] = uint32_t(words);
        count += 4;
        volatile uint32_t *page = p.map(Page::Writable);
        if (!page) return Verdict::NotSetUp;
        bool good = true;
        while (good && c.rounds < kRounds) {
            const unsigned round = c.rounds;
            held(page, round);
            if (!p.run(stream, count)) return Verdict::NoEnd;
            good = look(page, c, [&](unsigned i) { return i < kFillWords ? kFill : old(round, i); });
            c.rounds += good;
        }
        if (!p.unmap()) return Verdict::NotSetUp;
        return good ? Verdict::Pass : Verdict::Wrong;
    };

    r = {};
    (void)fault(kChecks);
    for (unsigned i = 0; i < kChecks; ++i) {
        const Which w = Which(i);
        Check &c = r.check[w];
        c.verdict = Verdict::Running;
        c.verdict = w == V4 ? table(c) : w == V9a ? reads(c) : w == V9b ? writes(c) : blits(c);
        (void)fault(w);   // also behind one that did not end: the way back from it looks at the bank as well
        p.told(w, c);
        if (c.verdict == Verdict::NoEnd) return false;
    }
    return true;
}
} // namespace BaldurGpuCoherence

// What baldurGpuCoherence() (BaldurGpuCoherence.cpp) gets of the start.
struct BaldurGpuCoherenceEnv {
    volatile uint32_t *out;   // a page of non-cacheable memory
    uint64_t outIova;
    volatile uint32_t *ib;    // kIbWords the GPU reads without privilege, non-cacheable
    uint64_t ibIova;
    uint32_t ccu;
    void *context;            // of both calls
    IOReturn (*run)(void *, const uint32_t *, size_t);   // submits and waits, a bounded time
    uint32_t (*fault)(void *, uint64_t &far);            // Peer::fault
    IOReturn rc;              // run's last answer
};
