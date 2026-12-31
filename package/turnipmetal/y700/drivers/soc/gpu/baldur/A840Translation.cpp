// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840Translation.h"

namespace {
using namespace BaldurGpuBoard;
constexpr A840SmmuProfile profile{smmuBase, smmuBytes, streamGroups, contextBanks, vaBits, ipaBits,
    {gpuSid, lpacSid, gmuSid}, smmuGlobal, smmuContexts, sizeof(smmuContexts) / sizeof(smmuContexts[0])};
static_assert(profile.groups <= 32 && profile.banks <= 32 && profile.sid[2] <= UINT16_MAX);
constexpr unsigned budget = 65536;
// y38 arm-smmu-qcom.c:26-41,338-370. Deep prefetch, CPRE and CMTLB.
constexpr uint32_t requiredActlr = (3u << 8) | (1u << 1) | 1u;
// CPRE and CMTLB, the MMU-500 reset value. Every bank read it on the
// device before any owner ran (Y700.md test record #20).
constexpr uint32_t resetActlr = (1u << 1) | 1u;
}

bool A840Translation::stage(A840Buffers &buffers, A840Tables &tables) {
    if ((state_ != State::Idle && state_ != State::Stopped) ||
        !tables.audit(buffers) || tables.held_) return false;
    buffers_ = &buffers;
    tables_ = &tables;
    context_ = {};
    stream_ = {};
    report_ = {};
    error_ = ArmSmmu4KSuccess;
    state_ = State::Staged;
    return true;
}

bool A840Translation::permitted() const {
    return lease_.owner && lease_.held && lease_.quiet &&
           lease_.held(lease_.owner, route_) && lease_.quiet(lease_.owner);
}

bool A840Translation::inspect() {
    const auto &r = route_;
    const auto &p = profile;
    // Use only real ID inputs. Do not infer a stride from the old board.
    image_ = {};
    auto &s = image_;
    auto get = [&](size_t offset, uint32_t &value) {
        return permitted() && !io_.read32(io_.cookie, offset, &value);
    };
    // y38 arm-smmu-qcom.c:307-325 reserves CB0 for GPU page-table
    // switching. arm-smmu.c:793-805,2193-2203 uses CB index for ASID
    // and IRQ. An explicit platform lease remains mandatory.
    if (r.bank[0] != 0 || !r.bank[1] || r.bank[1] >= p.banks ||
        (r.reservedBanks & ((1u << r.bank[0]) | (1u << r.bank[1]))) ||
        r.irq[0] != p.contextIrqs[0] || r.irq[1] != p.contextIrqs[r.bank[1]] ||
        r.asid != r.bank[1] || r.actlr != requiredActlr || !permitted()) return false;
    if (!get(A830_SMMU_GR0_IDR0, s.id0) || !get(A830_SMMU_GR0_IDR1, s.id1) ||
        !get(A830_SMMU_GR0_IDR2, s.id2)) return false;
    const auto pages = A830_SMMU_GLOBAL_PAGES(s.id1);
    if (A830_SMMU_IDR0_NUMSMRG(s.id0) != p.groups || A830_SMMU_IDR1_NUMCB(s.id1) != p.banks ||
        A830_SMMU_IDR1_NUMS2CB(s.id1) || (s.id1 & A830_SMMU_IDR1_PAGESIZE_64K) ||
        pages < p.banks || 2 * pages * A830_SMMU_PAGE_BYTES != p.bytes) return false;

    if (!get(A830_SMMU_GR0_SCR0, s.scr0) || !get(A830_SMMU_GR0_SACR, s.sacr) ||
        !get(A830_SMMU_GR0_SGFSR, s.gfsr)) return false;
    for (unsigned i = 0; i < p.groups; ++i) {
        if (!get(A830_SMMU_GR0_SMR(i), s.slot[i].smr) ||
            !get(A830_SMMU_GR0_S2CR(i), s.slot[i].s2cr)) return false;
        s.observedSlots |= 1u << i;
    }
    for (unsigned bank : r.bank) {
        const auto base = A830_SMMU_CB_OFF(pages, bank);
        if (!get(base + A830_SMMU_CB_SCTLR, s.bank[bank].sctlr) ||
            !get(base + A830_SMMU_CB_FSR, s.bank[bank].fsr)) return false;
        s.observedBanks |= 1u << bank;
    }
    // Anything but the reset value or y38's own value means another owner.
    uint32_t actlr = 0;
    if (!get(A830_SMMU_CB_OFF(pages, r.bank[1]) + A830_SMMU_CB_ACTLR, actlr) ||
        (actlr != r.actlr && actlr != resetActlr) || !permitted() || io_.barrier(io_.cookie)) return false;
    const A840SmmuPlan proposed{{r.slot[0],r.slot[1],r.slot[2]}, {r.bank[0],r.bank[1]},
        {r.irq[0],r.irq[1]}, r.reservedSlots, r.reservedBanks, r.ram,
        {tables_->config_.table_physical, A840BootMap::bytes}, buffers_->ranges(),
        buffers_->count(), tables_->result()};
    report_ = a840Smmu(p, s, proposed);
    if (report_.issue != A840SmmuReport::Clear) return false;
    // y38 arm-smmu.c:645-661 delegates SCTLR to arm-smmu-qcom.c:108-123.
    // HUPCF is unconditional there. No request to stall the GMU on faults.
    ArmSmmu4KContextConfig config{};
    config.lower = &tables_->config_;
    config.lower_tables = tables_->result();
    config.coherent_walk = 1;
    config.continue_after_fault = 1;
    config.id0 = s.id0;
    config.id2 = s.id2;
    config.asid = r.asid;
    context_ = {{}, s.id0, s.id2, r.asid};
    error_ = ArmSmmu4KEncodeContext(&config, &context_.image);
    return error_ == ArmSmmu4KSuccess && tables_->audit(*buffers_) && permitted();
}

namespace {
// The programmer's registers of one owned bank and its stream slots.
bool owned(size_t reg, bool wide, size_t base, unsigned bank, const unsigned *slot, unsigned slots) {
    if (wide) return reg == base + A830_SMMU_CB_TTBR0 || reg == base + A830_SMMU_CB_TTBR1;
    for (unsigned i = 0; i < slots; ++i)
        if (reg == A830_SMMU_GR0_SMR(slot[i]) || reg == A830_SMMU_GR0_S2CR(slot[i])) return true;
    if (reg == A830_SMMU_GR1_CBAR(bank) || reg == A830_SMMU_GR1_CBA2R(bank)) return true;
    if (reg < base) return false;
    switch (reg - base) {
        case A830_SMMU_CB_SCTLR: case A830_SMMU_CB_ACTLR: case A830_SMMU_CB_TCR2: case A830_SMMU_CB_TCR:
        case A830_SMMU_CB_MAIR0: case A830_SMMU_CB_MAIR1: case A830_SMMU_CB_FSR:
        case A830_SMMU_CB_TLBIASID: case A830_SMMU_CB_TLBSYNC: return true;
        default: return false;
    }
}
}

// The GMU bank and slot; the GPU bank and both GPU slots only once
// gpuProgrammer has taken a context. That
// context's space also invalidates the bank's TLB by page (TLBIVAL, one
// 64-bit store) and whole (TLBIALL) (NativeAdrenoSmmuContext.h:26-30).
bool A840Translation::writable(size_t reg, bool wide) const {
    const auto pages = A830_SMMU_GLOBAL_PAGES(image_.id1);
    if (owned(reg, wide, A830_SMMU_CB_OFF(pages, route_.bank[1]), route_.bank[1], &route_.slot[2], 1))
        return true;
    const auto cb = A830_SMMU_CB_OFF(pages, route_.bank[0]);
    return ctx_ && (owned(reg, wide, cb, route_.bank[0], route_.slot, 2) ||
                    reg == cb + (wide ? A830_SMMU_CB_TLBIVAL : A830_SMMU_CB_TLBIALL));
}

void A840Translation::restrictIo() {
    // The common programmer derives offsets from a fresh IDR1 read on
    // every transaction. Reject a changed geometry before that calculation
    // and never allow its cleanup writes to reach a different bank.
    using T = A840Translation;
    raw_ = io_;
    io_ = {this, raw_.register_bytes,
        [](void *c, size_t reg, uint32_t *out) -> int {
            auto &s = *static_cast<T *>(c);
            if (!s.permitted() || s.raw_.read32(s.raw_.cookie, reg, out)) return 1;
            return (reg == A830_SMMU_GR0_IDR0 && *out != s.image_.id0) ||
                   (reg == A830_SMMU_GR0_IDR1 && *out != s.image_.id1) ||
                   (reg == A830_SMMU_GR0_IDR2 && *out != s.image_.id2) ||
                   (reg == A830_SMMU_GR0_SCR0 && *out != s.image_.scr0);
        },
        [](void *c, size_t reg, uint64_t *out) -> int {
            auto &s = *static_cast<T *>(c);
            return !s.permitted() || !s.writable(reg, true) || s.raw_.read64(s.raw_.cookie, reg, out);
        },
        [](void *c, size_t reg, uint32_t value) -> int {
            auto &s = *static_cast<T *>(c);
            return !s.permitted() || !s.writable(reg, false) || s.raw_.write32(s.raw_.cookie, reg, value);
        },
        [](void *c, size_t reg, uint64_t value) -> int {
            auto &s = *static_cast<T *>(c);
            return !s.permitted() || !s.writable(reg, true) || s.raw_.write64(s.raw_.cookie, reg, value);
        },
        [](void *c) -> int {
            auto &s = *static_cast<T *>(c);
            return !s.permitted() || s.raw_.barrier(s.raw_.cookie);
        }};
}

bool A840Translation::observe() {
    uint32_t id1, actlr;
    const auto addr = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), route_.bank[1]);
    return permitted() && !io_.read32(io_.cookie, A830_SMMU_GR0_IDR1, &id1) && id1 == image_.id1 &&
           !io_.read32(io_.cookie, addr + A830_SMMU_CB_ACTLR, &actlr) && actlr == route_.actlr &&
           tables_->verify(*buffers_, &io_, route_.bank[1], &context_) && permitted();
}

// A context's tables are its GpuSpace's.
bool A840Translation::observeGpu() {
    uint32_t actlr;
    const auto addr = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), route_.bank[0]);
    return ctx_ && permitted() && !io_.read32(io_.cookie, addr + A830_SMMU_CB_ACTLR, &actlr) &&
           actlr == route_.actlr && permitted();
}

bool A840Translation::retain(ArmSmmu4KStatus reason) {
    state_ = State::Retain;
    error_ = reason == ArmSmmu4KSuccess ? ArmSmmu4KStateMismatch : reason;
    return false;
}

bool A840Translation::unpin() {
    if (tables_->retireAfterQuiescence() || buffers_->retireAfterQuiescence())
        return retain(ArmSmmu4KIoError);
    state_ = State::Stopped;
    return true;
}

bool A840Translation::install(const A840Controller::Mapping &map, const Route &route, const Lease &lease) {
    if (state_ != State::Staged || !map.data || map.physical != profile.base || map.bytes != profile.bytes)
        return false;
    route_ = route;
    lease_ = lease;
    if (!permitted()) return false;
    aperture_ = {reinterpret_cast<volatile unsigned char *>(map.data), map.bytes};
    state_ = State::Inspect;
    if (A840KitBindMmio(&aperture_, &io_) || !inspect() || buffers_->holdForDevice()) {
        state_ = State::Stopped;
        return false;
    }
    if (tables_->holdForDevice()) {
        if (buffers_->retireAfterQuiescence()) return retain(ArmSmmu4KIoError);
        state_ = State::Stopped;
        return false;
    }
    restrictIo();
    return programGmu(false);
}

bool A840Translation::programGmu(bool retained) {
    const auto bank = route_.bank[1];
    const ArmSmmu4KStream gmu{route_.slot[2], uint16_t(profile.sid[2])};
    error_ = A840KitCheckFaultedStreams(&io_, &gmu, 1, bank, &transition_);
    if (error_ || !permitted() || transition_.scr0 != image_.scr0 || transition_.id0 != image_.id0) {
        if (retained) return retain(error_);
        (void)unpin(); // no device write attempted
        return false;
    }
    state_ = State::Program;
    // y38 writes the client's ACTLR in init_context (arm-smmu-qcom.c:338-370),
    // before arm-smmu.c writes the bank. Here the bank is disabled and no
    // stream reaches it, so a failed write changes nothing that translates.
    // Like the common programmer, read the geometry again first: the
    // restricted read refuses a changed IDR1 before any write.
    const auto actlr = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), bank) + A830_SMMU_CB_ACTLR;
    uint32_t id1 = 0;
    if (io_.read32(io_.cookie, A830_SMMU_GR0_IDR1, &id1) || io_.write32(io_.cookie, actlr, route_.actlr) ||
        io_.barrier(io_.cookie)) {
        if (retained) return retain(error_);
        (void)unpin();
        return false;
    }
    error_ = A840KitProgramDisabledContext(&io_, bank, &context_, budget, &program_);
    if (error_) {
        if (program_.must_retain_tables || !program_.disabled_verified || !program_.tlb_synchronized ||
            !permitted()) return retain(error_);
        if (retained) return retain(error_);
        (void)unpin();
        return false;
    }
    state_ = State::Check;
    if (program_.id0 != image_.id0 || program_.id1 != image_.id1 || program_.id2 != image_.id2 ||
        !program_.tlb_synchronized || !observe()) return retain(ArmSmmu4KStateMismatch);
    state_ = State::RouteStream;
    error_ = A840KitAttachStreams(&io_, &stream_, &gmu, 1, bank, &context_, &transition_);
    if (error_ || !observe()) return retain(error_);
    error_ = A840KitObserveStreams(&io_, &stream_, &context_, &transition_);
    if (error_ || !permitted()) return retain(error_);
    state_ = State::Active;
    return true;
}

bool A840Translation::stop(bool (*drained)(void *)) {
    if (canRelease()) {
        state_ = State::Stopped;
        return true;
    }
    if (state_ != State::Active) return false;
    // The SQE may still fetch through CB0. Keep every table and buffer.
    if (gpu_ != Gpu::None) return retain(ArmSmmu4KStateMismatch);
    // Busy is retryable. A revoked lease can never authorize reuse of
    // this translation, even if the provider later comes back online.
    if (!active()) return retain(ArmSmmu4KStateMismatch);
    if (!lease_.quiet(lease_.owner)) return false;
    if (!observe()) return retain(ArmSmmu4KStateMismatch);
    if (!block()) return false;
    if (drained && !drained(lease_.owner)) return retain(ArmSmmu4KStateMismatch);
    return unpin();
}

bool A840Translation::block() {
    state_ = State::Block;
    error_ = A840KitFaultStreams(&io_, &stream_, &transition_);
    if (error_ || !permitted() || transition_.streams_faulted != 1) return retain(error_);
    state_ = State::Disable;
    error_ = A840KitDisableOwnedContext(&io_, route_.bank[1], &context_, budget, &program_);
    if (error_ || !program_.disabled_verified || !program_.tlb_synchronized ||
        program_.must_retain_tables || !permitted()) return retain(error_);
    return true;
}

// A840Platform has stopped both DMA masters, and nobody else is at the banks (BaldurGpuCore.h BaldurGpuBanks).
// Keep the context, ASIDs and backing pages pinned across the power loss.
namespace {
// Record only: the fields that read back differently, in the report's
// bit order. The kit alone decides what its tolerance accepts.
uint32_t differing(const ArmSmmu4KContextImage &want, const ArmSmmu4KContextImage &got) {
    const uint64_t pairs[9][2] = {{want.cbar, got.cbar}, {want.cba2r, got.cba2r}, {want.tcr, got.tcr},
        {want.tcr2, got.tcr2}, {want.mair0, got.mair0}, {want.mair1, got.mair1}, {want.ttbr0, got.ttbr0},
        {want.ttbr1, got.ttbr1}, {want.sctlr, got.sctlr}};
    uint32_t bits = 0;
    for (unsigned i = 0; i < 9; ++i) bits |= uint32_t(pairs[i][0] != pairs[i][1]) << i;
    return bits;
}
}

bool A840Translation::parkable(uint32_t &differs) {
    differs = 0;
    if (!ctx_ || gpu_ != Gpu::Active || !active() || !observe()) return false;
    A840KitStreamResult seen{};
    const auto status = A840KitObserveStreams(&io_, &gpuStream_, &gpuContext_, &seen);
    if (seen.context.readback_valid) differs = differing(gpuContext_.image, seen.context.readback);
    return (status == ArmSmmu4KSuccess || status == ArmSmmu4KFault) && observeGpu();
}

bool A840Translation::park() {
    uint32_t route;
    if (!ctx_ || !gpuRouted(&route) || !observe() || faultGpu(route_.bank[0]) ||
        disableGpu(route_.bank[0])) return retain(ArmSmmu4KStateMismatch);
    if (!block()) return false;
    state_ = State::Parked;
    return true;
}

bool A840Translation::resume() {
    if (state_ != State::Parked || !ctx_ || !permitted()) return false;
    // Unlike first acquisition, our exact faulted SMRs can survive.
    // Recheck the old geometry and ownership before either bank is written.
    const auto cb = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), route_.bank[1]);
    uint32_t actlr, id1, id2, sctlr;
    const ArmSmmu4KStream streams[2] = {{route_.slot[0], uint16_t(profile.sid[0])},
                                        {route_.slot[1], uint16_t(profile.sid[1])}};
    if (io_.read32(io_.cookie, A830_SMMU_GR0_IDR1, &id1) || id1 != image_.id1 ||
        io_.read32(io_.cookie, A830_SMMU_GR0_IDR2, &id2) || id2 != image_.id2 || !gpuPrecheck(streams) ||
        io_.read32(io_.cookie, cb + A830_SMMU_CB_SCTLR, &sctlr) || (sctlr & A830_SMMU_SCTLR_M) ||
        io_.read32(io_.cookie, cb + A830_SMMU_CB_ACTLR, &actlr) ||
        (actlr != route_.actlr && actlr != resetActlr)) return retain(ArmSmmu4KStateMismatch);
    stream_ = {};
    program_ = {};
    gpuStream_ = {};
    if (!programGmu(true)) return false;
    gpu_ = Gpu::Program;
    if (!gpuPrecheck(streams) || gpuEnable() != Enable::Done ||
        routeGpu(route_.bank[0], streams) || verifyGpu(route_.bank[0], streams, 2))
        return retain(ArmSmmu4KStateMismatch);
    return true;
}

// Read-only, before CB0's first write: both GPU slots still fault, nothing
// else routes to the bank, the bank is disabled and carries no other
// owner's ACTLR.
bool A840Translation::gpuPrecheck(const ArmSmmu4KStream *streams) {
    const auto cb = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), route_.bank[0]);
    uint32_t sctlr = 0, actlr = 0;
    gpuError_ = A840KitCheckFaultedStreams(&io_, streams, 2, route_.bank[0], &gpuTransition_);
    return !gpuError_ && gpuTransition_.scr0 == image_.scr0 && gpuTransition_.id0 == image_.id0 &&
           !io_.read32(io_.cookie, cb + A830_SMMU_CB_SCTLR, &sctlr) && !(sctlr & A830_SMMU_SCTLR_M) &&
           !io_.read32(io_.cookie, cb + A830_SMMU_CB_ACTLR, &actlr) &&
           (actlr == route_.actlr || actlr == resetActlr) && permitted();
}

// The ACTLR first, as install does, then the kit programs and enables
// disabled CB0 from gpuContext_. Clean: the bank is disabled again (or was
// never written beyond its ACTLR) and nothing routes to it.
A840Translation::Enable A840Translation::gpuEnable() {
    const auto bank = route_.bank[0];
    const auto actlr = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), bank) + A830_SMMU_CB_ACTLR;
    gpuProgram_ = {};
    uint32_t id1 = 0;
    if (io_.read32(io_.cookie, A830_SMMU_GR0_IDR1, &id1) || io_.write32(io_.cookie, actlr, route_.actlr) ||
        io_.barrier(io_.cookie)) return Enable::Clean;
    gpuError_ = A840KitProgramDisabledContext(&io_, bank, &gpuContext_, budget, &gpuProgram_);
    if (gpuError_)
        return !gpuProgram_.must_retain_tables && gpuProgram_.disabled_verified && gpuProgram_.tlb_synchronized &&
               permitted() ? Enable::Clean : Enable::Retain;
    return gpuProgram_.id0 == image_.id0 && gpuProgram_.id1 == image_.id1 && gpuProgram_.id2 == image_.id2 &&
           gpuProgram_.tlb_synchronized ? Enable::Done : Enable::Retain;
}

namespace {
IOReturn ioReturn(ArmSmmu4KStatus status) {
    switch (status) {
        case ArmSmmu4KSuccess: return kIOReturnSuccess;
        case ArmSmmu4KArgument: case ArmSmmu4KBadRange: return kIOReturnBadArgument;
        case ArmSmmu4KUnsupported: return kIOReturnUnsupported;
        case ArmSmmu4KBusy: return kIOReturnBusy;
        case ArmSmmu4KTimeout: return kIOReturnTimeout;
        default: return kIOReturnIOError;
    }
}
}

const NativeAdrenoSmmuProgrammer *A840Translation::gpuProgrammer() {
    if (gpu_ != Gpu::None || ctx_ || !active()) return nullptr;
    using T = A840Translation;
    ctx_ = true;
    claimed_ = 0;
    gpuContext_ = {};
    gpuStream_ = {};
    gpuProgram_ = {};
    gpuError_ = ArmSmmu4KSuccess;
    programmer_ = {this, &io_, image_.id0, image_.id1, image_.id2,
        [](void *c, unsigned bank, const ArmSmmu4KStream *stream) {
            return static_cast<T *>(c)->claimGpu(bank, stream);
        },
        [](void *c, unsigned bank, const ArmSmmu4KContextImage *image, uint64_t ttbr1,
           NativeAdrenoSmmuProgramReport *report) {
            *report = {};
            return image ? static_cast<T *>(c)->programGpu(bank, *image, ttbr1, *report) : kIOReturnBadArgument;
        },
        [](void *c, unsigned bank, const ArmSmmu4KStream *stream) {
            return static_cast<T *>(c)->routeGpu(bank, stream);
        },
        [](void *c, unsigned bank, const ArmSmmu4KStream *streams, size_t count) {
            return static_cast<T *>(c)->verifyGpu(bank, streams, count);
        },
        [](void *c, unsigned bank, const ArmSmmu4KStream *, size_t) {
            return static_cast<T *>(c)->faultGpu(bank);
        },
        [](void *c, unsigned bank) { return static_cast<T *>(c)->disableGpu(bank); },
        [](void *, unsigned, uint64_t) -> IOReturn { return kIOReturnUnsupported; }};
    return &programmer_;
}

// 0 the GPU stream, 1 LPAC, 2 neither: the route's slots with the board's
// SIDs, on the route's GPU bank.
unsigned A840Translation::gpuStreamIndex(unsigned bank, const ArmSmmu4KStream *stream) const {
    if (!stream || bank != route_.bank[0]) return 2;
    for (unsigned i = 0; i < 2; ++i)
        if (stream->slot == route_.slot[i] && stream->sid == profile.sid[i]) return i;
    return 2;
}

// Bookkeeping only: the slots fault from reset (gpuPrecheck reads it before
// the bank's first write), and AttachStreams writes the exact SMRs.
IOReturn A840Translation::claimGpu(unsigned bank, const ArmSmmu4KStream *stream) {
    const unsigned i = gpuStreamIndex(bank, stream);
    if (i > 1 || (claimed_ & (1u << i)) || !active() ||
        (gpu_ != Gpu::None && !(gpu_ == Gpu::Active && i == 1))) return kIOReturnBadArgument;
    claimed_ |= 1u << i;
    return kIOReturnSuccess;
}

// ttbr1 is 0 or ASID<<48 | the guard page (NativeAdrenoSmmuContext::program).
IOReturn A840Translation::programGpu(unsigned bank, const ArmSmmu4KContextImage &image, uint64_t ttbr1,
                                     NativeAdrenoSmmuProgramReport &report) {
    if (gpu_ != Gpu::None || !ctx_ || bank != route_.bank[0] || !(claimed_ & 1) || !active())
        return kIOReturnBadArgument;
    // Upstream encoded the image from this lease's ID registers for the ASID it carries, and the GMU bank keeps its own:
    // SCTLR.ASIDPNE does not stick, so ASIDs are not private to a bank (NativeAdrenoSmmuContext.cpp:13).
    const uint64_t guard = ttbr1 & ((uint64_t(1) << 48) - 1);
    gpuContext_ = {image, image_.id0, image_.id2, unsigned(image.ttbr0 >> 48)};
    ArmSmmu4KContextImage &want = gpuContext_.image;
    if (gpuContext_.asid == route_.asid || (ttbr1 && (ttbr1 >> 48 != gpuContext_.asid || !guard)) ||
        image.ttbr1 != uint64_t(gpuContext_.asid) << 48 ||
        (guard && A840KitGuardUpper(&want, guard, profile.ipaBits))) return kIOReturnBadArgument;
    const ArmSmmu4KStream streams[2] = {{route_.slot[0], uint16_t(profile.sid[0])},
                                        {route_.slot[1], uint16_t(profile.sid[1])}};
    if (!gpuPrecheck(streams)) return ioReturn(gpuError_ ? gpuError_ : ArmSmmu4KStateMismatch);
    gpu_ = Gpu::Program;
    const auto result = gpuEnable();
    const auto cb = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), bank);
    report.want = want;
    report.got = gpuProgram_.readback;
    report.actlr = route_.actlr;
    (void)io_.read32(io_.cookie, cb + A830_SMMU_CB_ACTLR, &report.actlr_read);
    report.fsr = gpuProgram_.fault_status;
    report.mismatch = gpuProgram_.readback_valid ? differing(want, gpuProgram_.readback) : 0;
    report.step = gpuProgram_.phase;
    report.writes = gpuProgram_.writes + 1;
    if (result == Enable::Clean) {
        gpu_ = Gpu::None;
        return ioReturn(gpuError_ ? gpuError_ : ArmSmmu4KIoError);
    }
    if (result == Enable::Retain || !observeGpu()) {
        gpu_ = Gpu::Retain;
        return ioReturn(gpuError_ ? gpuError_ : ArmSmmu4KStateMismatch);
    }
    report.context_offset = gpuProgram_.context_offset;
    return kIOReturnSuccess;
}

A840Translation::Cb0 A840Translation::gpuSample() const {
    Cb0 out{};
    if (!ctx_ || !permitted()) return out;
    const auto cb = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), route_.bank[0]);
    out.read = !io_.read32(io_.cookie, cb + A830_SMMU_CB_SCTLR, &out.sctlr) &&
               !io_.read32(io_.cookie, cb + A830_SMMU_CB_TCR, &out.tcr) &&
               !io_.read32(io_.cookie, cb + A830_SMMU_CB_FSR, &out.fsr) &&
               !io_.read64(io_.cookie, cb + A830_SMMU_CB_TTBR0, &out.ttbr0) &&
               !io_.read64(io_.cookie, cb + A830_SMMU_CB_TTBR1, &out.ttbr1) && permitted();
    return out;
}

IOReturn A840Translation::routeGpu(unsigned bank, const ArmSmmu4KStream *stream) {
    const unsigned i = gpuStreamIndex(bank, stream);
    if (i > 1 || !(claimed_ & (1u << i)) || !ctx_ || !active()) return kIOReturnBadArgument;
    if (gpu_ == Gpu::Active) {
        // LPAC: routed with the GPU stream.
        A840KitStreamResult seen{};
        return i == 1 && !A840KitObserveStreams(&io_, &gpuStream_, &gpuContext_, &seen) && observeGpu()
                   ? kIOReturnSuccess : kIOReturnIOError;
    }
    if (gpu_ != Gpu::Program || i) return kIOReturnBadArgument;
    const ArmSmmu4KStream streams[2] = {{route_.slot[0], uint16_t(profile.sid[0])},
                                        {route_.slot[1], uint16_t(profile.sid[1])}};
    gpu_ = Gpu::Retain; // until the routes read back
    gpuError_ = A840KitAttachStreams(&io_, &gpuStream_, streams, 2, bank, &gpuContext_, &gpuTransition_);
    if (gpuError_ || !observeGpu()) return ioReturn(gpuError_ ? gpuError_ : ArmSmmu4KStateMismatch);
    gpuError_ = A840KitObserveStreams(&io_, &gpuStream_, &gpuContext_, &gpuTransition_);
    if (gpuError_ || !permitted()) return ioReturn(gpuError_ ? gpuError_ : ArmSmmu4KStateMismatch);
    gpu_ = Gpu::Active;
    return kIOReturnSuccess;
}

IOReturn A840Translation::verifyGpu(unsigned bank, const ArmSmmu4KStream *streams, size_t count) {
    if (gpu_ != Gpu::Active || !ctx_ || !streams || !count || count > 2 || !active()) return kIOReturnBadArgument;
    for (size_t n = 0; n < count; ++n) {
        const unsigned i = gpuStreamIndex(bank, &streams[n]);
        if (i > 1 || !(claimed_ & (1u << i))) return kIOReturnBadArgument;
    }
    A840KitStreamResult seen{};
    return !A840KitObserveStreams(&io_, &gpuStream_, &gpuContext_, &seen) && observeGpu()
               ? kIOReturnSuccess : kIOReturnIOError;
}

// Both owned routes, whichever streams upstream names: they were routed
// together. SMRs stay valid, so the SIDs stay blocked. The lease keeps
// everything after this: stop() retains while gpu_ is not None.
IOReturn A840Translation::faultGpu(unsigned bank) {
    if (!ctx_ || bank != route_.bank[0] || !gpuStream_.attached || !permitted()) return kIOReturnBadArgument;
    gpu_ = Gpu::Retain;
    A840KitStreamResult result{};
    const auto status = A840KitFaultStreams(&io_, &gpuStream_, &result);
    if (status || result.streams_faulted != 2) return ioReturn(status ? status : ArmSmmu4KStateMismatch);
    return kIOReturnSuccess;
}

// Only after faultGpu succeeded (the kit cleared attached without poisoning).
IOReturn A840Translation::disableGpu(unsigned bank) {
    if (!ctx_ || bank != route_.bank[0] || gpu_ != Gpu::Retain || !gpuStream_.attempted || gpuStream_.attached ||
        gpuStream_.poisoned || !permitted()) return kIOReturnBadArgument;
    gpuError_ = A840KitDisableOwnedContext(&io_, bank, &gpuContext_, budget, &gpuProgram_);
    if (gpuError_ || !gpuProgram_.disabled_verified || !gpuProgram_.tlb_synchronized ||
        gpuProgram_.must_retain_tables || !permitted()) return ioReturn(gpuError_ ? gpuError_ : ArmSmmu4KStateMismatch);
    return kIOReturnSuccess;
}

bool A840Translation::gpuRouted(uint32_t *s2cr) {
    *s2cr = 0;
    if (gpu_ != Gpu::Active || !active() ||
        io_.read32(io_.cookie, A830_SMMU_GR0_S2CR(route_.slot[1]), s2cr)) return false;
    A840KitStreamResult seen{};
    return A840KitObserveStreams(&io_, &gpuStream_, &gpuContext_, &seen) == ArmSmmu4KSuccess && observeGpu();
}

uint32_t A840Translation::takeGpuFault(uint64_t &far) {
    far = 0;
    if (gpu_ != Gpu::Active || !active()) return 0;
    const auto cb = A830_SMMU_CB_OFF(A830_SMMU_GLOBAL_PAGES(image_.id1), route_.bank[0]);
    uint32_t fsr = 0, low = 0, high = 0;
    if (io_.read32(io_.cookie, cb + A830_SMMU_CB_FSR, &fsr) || !(fsr &= A830_SMMU_FSR_FAULT_MASK)) return 0;
    if (!io_.read32(io_.cookie, cb + A830_SMMU_CB_FAR, &low) && !io_.read32(io_.cookie, cb + A830_SMMU_CB_FAR_HI, &high))
        far = uint64_t(high) << 32 | low;
    (void)(io_.write32(io_.cookie, cb + A830_SMMU_CB_FSR, fsr) || io_.barrier(io_.cookie));
    return fsr;
}

A840Translation::Sticky A840Translation::sticky() {
    Sticky s{};
    if (!active()) return s;
    const auto pages = A830_SMMU_GLOBAL_PAGES(image_.id1);
    s.valid = !io_.read32(io_.cookie, A830_SMMU_GR0_SGFSR, &s.gfsr) &&
              !io_.read32(io_.cookie, A830_SMMU_CB_OFF(pages, route_.bank[0]) + A830_SMMU_CB_FSR, &s.fsr[0]) &&
              !io_.read32(io_.cookie, A830_SMMU_CB_OFF(pages, route_.bank[1]) + A830_SMMU_CB_FSR, &s.fsr[1]);
    return s;
}
