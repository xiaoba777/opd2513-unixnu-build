// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840BootMap.h"
#include "../Sm8750Gpu/adreno830/A830Regs.h"
#include "smmu/A840Kit.h"

// Compare an immutable SMMUv2 register snapshot with a proposed layout.
// No MMIO adapter, allocation, table generation, IRQ attachment or ownership
// transfer. Even a clean snapshot cannot establish exclusive access.
struct A840SmmuProfile {
    uint64_t base, bytes;
    unsigned groups, banks, vaBits, ipaBits;
    uint32_t sid[3]; // GPU, LPAC, GMU
    uint32_t globalIrq;
    const uint32_t *contextIrqs;
    unsigned irqCount;
};

struct A840SmmuSnapshot {
    uint32_t id0, id1, id2, scr0, sacr, gfsr;
    uint32_t observedSlots, observedBanks; // Missing entries are unknown, never free.
    struct { uint32_t smr, s2cr; } slot[32];
    struct { uint32_t sctlr, fsr; } bank[32];
};

struct A840SmmuSpan { uint64_t base, bytes; };
struct A840SmmuPlan {
    unsigned slot[3]; // GPU, LPAC, GMU
    unsigned bank[2], irq[2]; // GPU and GMU. Explicit INTIDs, never inferred from a bank.
    uint32_t reservedSlots, reservedBanks;
    A840SmmuSpan ram, tables; // caller-approved contiguous RAM extent and GMU table pool
    const A840KitRange *gmu;
    unsigned count;
    // Explicitly request a fixed lower-region boot map. The caller must
    // separately audit the actual descriptors while holding the pool.
    const ArmSmmu4KResult *fixedBoot = nullptr;
};

struct A840SmmuReport {
    enum Issue { Clear, Geometry, Interrupt, Incomplete, Locked, Bank, Slot, Stream, Memory } issue;
    unsigned index = ~0u; // conflicting bank, slot or range when known
    ArmSmmu4KStatus detail = ArmSmmu4KSuccess;
};

inline A840SmmuReport a840Smmu(const A840SmmuProfile &p, const A840SmmuSnapshot &s, const A840SmmuPlan &q)
{
    using R = A840SmmuReport;
    constexpr unsigned caps = A830_SMMU_IDR0_S1TS | A830_SMMU_IDR0_SMS | A830_SMMU_IDR0_CTTW;
    // Linux arm-smmu.c:732-738,1863-1874,1891-1918. ID1.PAGESIZE
    // selects the register stride, independently of ID2.PTFS_4K.
    // Stage 1 translates UBS -> IAS. OAS describes downstream PA reach.
    const unsigned pages = A830_SMMU_GLOBAL_PAGES(s.id1);
    const unsigned va = A830_SMMU_IDR2_UBS(s.id2), ipa = A830_SMMU_IDR2_IAS(s.id2);
    const unsigned pa = A830_SMMU_IDR2_OAS(s.id2);
    if (p.groups < 3 || p.groups > 32 || p.banks < 2 || p.banks > 32 ||
        (s.id0 & caps) != caps || A830_SMMU_IDR0_NUMSMRG(s.id0) != p.groups ||
        (s.id1 & A830_SMMU_IDR1_PAGESIZE_64K) || A830_SMMU_IDR1_NUMS2CB(s.id1) ||
        A830_SMMU_IDR1_NUMCB(s.id1) != p.banks || p.banks > pages ||
        !(s.id2 & A830_SMMU_IDR2_PTFS_4K) || va > 5 || ipa > 5 || pa > 5 ||
        A830_SMMU_OAS_BITS(va) != p.vaBits || A830_SMMU_OAS_BITS(ipa) != p.ipaBits ||
        !p.base || ((p.base | p.bytes) & 4095) || p.bytes > UINT64_MAX - p.base ||
        p.bytes < A830_SMMU_CB_OFF(pages, p.banks)) return {R::Geometry};

    // The DT can list more IRQs than there are banks. Membership verifies
    // only that a proposed line exists, not the actual hardware routing.
    auto spi = [](uint32_t id) { return id >= 32 && id < 1020; };
    if (!spi(p.globalIrq) || !p.contextIrqs || p.irqCount < p.banks || p.irqCount > 988 ||
        q.irq[0] == q.irq[1]) return {R::Interrupt};
    unsigned found = 0;
    for (unsigned i = 0; i < p.irqCount; ++i) {
        const unsigned id = p.contextIrqs[i];
        if (!spi(id) || id == p.globalIrq) return {R::Interrupt, i};
        for (unsigned j = 0; j < i; ++j) if (p.contextIrqs[j] == id) return {R::Interrupt, i};
        if (id == q.irq[0] || id == q.irq[1]) ++found;
    }
    if (found != 2) return {R::Interrupt};
    if (s.sacr & A830_SMMU_SACR_CACHE_LOCK) return {R::Locked};
    for (unsigned cb : q.bank) {
        if (cb >= p.banks || q.bank[0] == q.bank[1] || (q.reservedBanks & (1u << cb))) return {R::Bank, cb};
        if (!(s.observedBanks & (1u << cb))) return {R::Incomplete, cb};
        if ((s.bank[cb].sctlr & 1) || s.bank[cb].fsr) return {R::Bank, cb};
    }
    if (s.observedSlots != (UINT32_MAX >> (32 - p.groups))) return {R::Incomplete};
    ArmSmmu4KStream streams[3];
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned n = q.slot[i];
        if (n >= p.groups || (q.reservedSlots & (1u << n))) return {R::Slot, n};
        const auto &m = s.slot[n];
        // Even an exact, faulted match may be a preserved firmware mapping.
        if ((s.id0 & (1u << 8)) ? (m.s2cr & (1u << 10)) : (m.smr & A830_SMMU_SMR_VALID))
            return {R::Slot, n};
        if (p.sid[i] > UINT16_MAX) return {R::Stream, n, ArmSmmu4KArgument};
        for (unsigned j = 0; j < i; ++j)
            if (n == q.slot[j] || p.sid[i] == p.sid[j]) return {R::Stream, n, ArmSmmu4KOverlap};
        streams[i] = {n, uint16_t(p.sid[i])};
    }

    // The kit checks CLIENTPD, global fault policy, EXIDS, masked matches
    // and other SIDs routed to a target bank. Its shared ABI requires
    // non-null write/barrier callbacks; both refuse unconditionally.
    struct Reader { const A840SmmuSnapshot &s; unsigned groups, last; bool denied; };
    Reader reader{s, p.groups, ~0u, false};
    ArmSmmu4KIo io{&reader, size_t(p.bytes),
        [](void *ptr, size_t off, uint32_t *v) {
            auto &r = *static_cast<Reader *>(ptr);
            if (off == A830_SMMU_GR0_IDR0) *v = r.s.id0;
            else if (off == A830_SMMU_GR0_SCR0) *v = r.s.scr0;
            else if (off == A830_SMMU_GR0_SGFSR) *v = r.s.gfsr;
            else {
                const bool route = off >= A830_SMMU_GR0_S2CR(0);
                const size_t base = route ? A830_SMMU_GR0_S2CR(0) : A830_SMMU_GR0_SMR(0);
                if ((off & 3) || off < base || (off - base) / 4 >= r.groups) return 1;
                r.last = unsigned((off - base) / 4);
                *v = route ? r.s.slot[r.last].s2cr : r.s.slot[r.last].smr;
            }
            return 0;
        }, nullptr,
        [](void *ptr, size_t, uint32_t) { static_cast<Reader *>(ptr)->denied = true; return 1; }, nullptr,
        [](void *ptr) { static_cast<Reader *>(ptr)->denied = true; return 1; }};
    for (unsigned i = 0; i < 2; ++i) {
        A840KitStreamResult result{};
        reader.last = ~0u;
        const auto rc = A840KitCheckFaultedStreams(&io, streams + 2*i, i ? 1 : 2, q.bank[i], &result);
        if (reader.denied || result.writes) return {R::Stream, reader.last, ArmSmmu4KIoError};
        if (rc != ArmSmmu4KSuccess) return {R::Stream, reader.last, rc};
    }

    // NativeAdrenoGmuContext uses 1027 table pages and up to 4096 spans
    // (a fragmented region may take one per page). Validate the proposed
    // spans here; PREALLOC coverage is the firmware planner's responsibility.
    // With S2 bypass, keep the proposed RAM in reach of both the S1
    // output and the physical bus (including the page-table walker).
    const unsigned paBits = A830_SMMU_OAS_BITS(pa);
    const uint64_t limit = 1ull << (p.ipaBits < paBits ? p.ipaBits : paBits);
    auto fits = [](A840SmmuSpan a, uint64_t lo, uint64_t hi) {
        return a.bytes && !((a.base | a.bytes) & 4095) && a.base >= lo && a.base < hi && a.bytes <= hi - a.base;
    };
    if (!fits(q.ram, 0, limit) || (q.ram.base < p.base + p.bytes && p.base < q.ram.base + q.ram.bytes) ||
        !fits(q.tables, q.ram.base, q.ram.base + q.ram.bytes) ||
        !q.gmu || !q.count || q.count > 4096)
        return {R::Memory};
    if (q.fixedBoot) {
        if (p.vaBits < 32 || p.ipaBits != 36 || paBits < p.ipaBits || q.tables.bytes != A840BootMap::bytes ||
            !A840BootMap::shape(*q.fixedBoot, q.tables.base) || !A840BootMap::covers(q.gmu, q.count))
            return {R::Memory};
    } else if (q.tables.bytes < 1027u * 4096) return {R::Memory};
    uint64_t end = 0;
    for (unsigned i = 0; i < q.count; ++i) {
        const auto &a = q.gmu[i];
        if (!fits({a.iova, a.bytes}, end, 1ull << 31) ||
            !fits({a.physical, a.bytes}, q.ram.base, q.ram.base + q.ram.bytes)) return {R::Memory, i};
        // NativeAdrenoGmuMemory.h:25-33,88-100. TCM does not go through
        // this SMMU. Only CACHE may execute. Data and CACHE are privileged.
        const bool cache = a.iova >= 0x4000 && a.iova + a.bytes <= 0x1000000;
        constexpr unsigned data = ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged;
        if ((!cache && a.iova < 0x60000000) || a.writeback || a.shareability != 2 ||
            a.permissions != (cache ? data | ArmSmmu4KExecute : data)) return {R::Memory, i};
        if (a.physical < q.tables.base + q.tables.bytes && q.tables.base < a.physical + a.bytes)
            return {R::Memory, i, ArmSmmu4KOverlap};
        for (unsigned j = 0; j < i; ++j) {
            const auto &b = q.gmu[j];
            if (a.physical < b.physical + b.bytes && b.physical < a.physical + a.bytes)
                return {R::Memory, i, ArmSmmu4KOverlap};
        }
        end = a.iova + a.bytes;
    }
    return {R::Clear};
}
