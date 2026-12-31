// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840CpStart.h"
#include "A830SelfTest.h"
#include "NativeAdrenoPwrup.h"
#include "AdrenoPM4.h"

IOReturn A840CpStart::run(const A840Controller::CpIo &io, const A840CpPages::Pages &memory, const A830CpSmmu &smmu,
                          Init init, Sm8750Scm *scm) {
    if (used_) return kIOReturnBusy;
    used_ = true;
    result_.init = init;
    return program(io, memory, &smmu, scm);
}

void A840CpStart::two(const NativeAdrenoGpuBuffer (&buffers)[GpuBufferCount], uint64_t ttbr0, unsigned bank) {
    for (unsigned i = 0; i < GpuBufferCount; ++i) buffers_[i] = buffers[i];
    ttbr0_ = ttbr0;
    bank_ = bank;
}

IOReturn A840CpStart::program(const A840Controller::CpIo &io, const A840CpPages::Pages &memory,
                              const A830CpSmmu *cold, Sm8750Scm *scm) {
    const auto init = result_.init;
    using M = A840CpPages;
    const auto sqe = memory[M::Sqe], ring = memory[M::Ring];
    const auto memptrs = memory[M::Memptrs], pwrup = memory[M::Pwrup];
    const auto &c = io.cp;
    if (!sqe.cpu || !ring.cpu || !memptrs.cpu || !pwrup.cpu ||
        pwrup.iova != M::iova[M::Pwrup] || pwrup.bytes != M::page ||
        !c.write32 || !c.read32 || !c.barrier) return stop(Step::Refused, kIOReturnNotReady);
    io_ = &io;
    if (cold) retained_ = memory;
    restorePage_ = pwrup.cpu;
    auto write = [&](uint32_t dw, uint32_t v) { return !c.write32(c.cookie, dw, v); };
    auto read = [&](uint32_t dw, uint32_t &v) { return !c.read32(c.cookie, dw, &v); };
    auto barrier = [&] { return !c.barrier(c.cookie); };
    auto aperture = [&](uint32_t pipe) {
        return write(A8XX_CP_APERTURE_CNTL_HOST, A8XX_CP_APERTURE_CNTL_HOST_PIPE(pipe)) && barrier();
    };

    // y38 a8xx_llc_activate, in every start and with the bus still halted. The slice itself is BaldurCache's (drivers/soc/thermal/baldur):
    // while it is inactive the traffic goes to the DRAM, as it does without a number.
    if (cacheSlice && (!write(A8XX_GBIF_SCACHE_CNTL1, A8XX_GBIF_SCACHE_CNTL1_SCID(cacheSlice)) ||
                       !write(A8XX_GBIF_SCACHE_CNTL0, A8XX_GBIF_SCACHE_CNTL0_SCID(cacheSlice)) || !barrier()))
        return stop(Step::Halt, kIOReturnIOError);
    if (!aperture(A8XX_PIPE_NONE) ||
        !write(A8XX_GBIF_HALT, 0) || !read(A8XX_GBIF_HALT, result_.halt[0]) ||
        !write(A8XX_RBBM_GBIF_HALT, 0) || !read(A8XX_RBBM_GBIF_HALT, result_.halt[1]))
        return stop(Step::Halt, kIOReturnIOError);
    if (!cold && (result_.halt[0] || result_.halt[1])) return stop(Step::Halt, kIOReturnIOError);
    if (init == Init::Full) {
        if (!hwInit(write, read, aperture)) {
            (void)aperture(A8XX_PIPE_NONE); // never leave a pipe selected
            return stop(Step::HwInit, kIOReturnIOError);
        }
    } else {
        for (uint32_t pipe : pipes) {
            const uint32_t value = pipe == A8XX_PIPE_BR ? A830_CP_APRIV_BR_VALUE : A830_CP_APRIV_VALUE;
            if (!aperture(pipe) || !write(A8XX_CP_APRIV_CNTL_PIPE, value)) {
                (void)aperture(A8XX_PIPE_NONE);
                return stop(Step::Apriv, kIOReturnIOError);
            }
        }
        if (!aperture(A8XX_PIPE_NONE)) return stop(Step::Apriv, kIOReturnIOError);
    }

    // y38 adreno_hw_init, in every start: a power cycle takes the aperture with it.
    if (buffers_[GpuBufferRing + 1].cpu) {
        Sm8750SmcResult answer{};
        aperture_ = scm ? Sm8750ScmSetGpuSmmuAperture(scm, bank_, &answer) : Sm8750ScmArgument;
        if (aperture_ != Sm8750ScmOk) {
            if (!cold) return stop(Step::Aperture, kIOReturnNotPermitted);
            buffers_[GpuBufferRing + 1] = {};
        }
    }
    IOReturn rc;
    if (cold) {
        buffers_[GpuBufferRing] = {0, ring.bytes, ring.iova, ring.cpu};
        buffers_[GpuBufferMemptrs] = {0, memptrs.bytes, memptrs.iova, memptrs.cpu};
        if ((rc = rings_.attach(io.ring, buffers_, ttbr0_))) return stop(Step::Ring, rc);
        if ((rc = cp_.attach(&c, &this->ring(), cold))) return stop(Step::Attach, rc);
    } else {
        // No attach: the fences count on, and the
        // original controller's SMMU callbacks stay. No stale IFPC restore list.
        for (unsigned i = 0; i < pwrup.bytes / 4; ++i) pwrup.cpu[i] = 0;
    }
    rings_.restart();
    if ((rc = cp_.loadMicrocode(sqe.iova, 0))) return stop(Step::Microcode, rc);
    if ((rc = cp_.startRing(ring.iova, ring.bytes, memptrs.iova))) return stop(Step::Start, rc);
    // y38 a8xx_preempt_hw_init: 0 until somebody asks for a switch. Its other register hwInit() has written.
    if (rings_.count() > 1 && (!write(A8XX_CP_CONTEXT_SWITCH_SMMU_INFO, 0) || !write(A8XX_CP_CONTEXT_SWITCH_SMMU_INFO + 1, 0)))
        return stop(Step::Start, kIOReturnIOError);
    if ((rc = cp_.startCp(pwrup.iova, &result_.fence))) {
        cp_.dumpStall(nullptr);
        result_.dumped = cp_.stall().valid;
        return stop(Step::Cp, rc);
    }
    return stop(Step::Done, kIOReturnSuccess);
}

// Step 1 with Init::Full after the halts: y38 a8xx_gpu.c:646-750 in order,
// each pipe register written with the aperture at its pipe, the aperture
// cleared where y38 clears it. Counts the register writes.
template<class Write, class Read, class Aperture>
bool A840CpStart::hwInit(Write &write, Read &read, Aperture &aperture) {
    using namespace A840HwInit;
    namespace B = BaldurGpuBoard;
    static constexpr Ubwc u = ubwc(B::ubwcVersion, B::ubwcFlags, B::highestBankBit);
    auto put = [&](uint32_t dw, uint32_t v) { return write(dw, v) && (++result_.writes, true); };
    auto put64 = [&](uint32_t dw, uint64_t v) { return put(dw, uint32_t(v)) && put(dw + 1, uint32_t(v >> 32)); };
    // y38's cached aperture (a8xx_gpu.c:19-33): written only when it changes;
    // run() left it at 0.
    uint32_t current = A8XX_PIPE_NONE;
    auto sel = [&](uint32_t pipe) {
        if (pipe == current) return true;
        if (!aperture(pipe)) return false;
        current = pipe;
        return true;
    };
    auto on = [&](uint32_t pipe, uint32_t dw, uint32_t v) { return sel(pipe) && put(dw, v); };
    if (!put(A8XX_RBBM_SECVID_TSB_CNTL, 0) || !put64(A8XX_RBBM_SECVID_TSB_TRUSTED_BASE, 0) ||
        !put(A8XX_RBBM_SECVID_TSB_TRUSTED_SIZE, 0) || !put(A8XX_RBBM_PERFCTR_GPU_BUSY_MASKED, busyMasked) ||
        !put64(A8XX_UCHE_CCHE_GC_GMEM_RANGE_MIN, gmemRangeMin) || !put64(A8XX_SP_HLSQ_GC_GMEM_RANGE_MIN, gmemRangeMin) ||
        !put64(A8XX_UCHE_TRAP_BASE, A830_UCHE_TRAP_ADDR) || !put64(A8XX_UCHE_WRITE_THRU_BASE, A830_UCHE_TRAP_ADDR) ||
        !put64(A8XX_UCHE_CCHE_TRAP_BASE, A830_UCHE_TRAP_ADDR) ||
        !put64(A8XX_UCHE_CCHE_WRITE_THRU_BASE, A830_UCHE_TRAP_ADDR) ||
        !put(A8XX_RBBM_PERFCTR_CNTL, perfctrCntl) || !put(A8XX_RBBM_SLICE_PERFCTR_CNTL, slicePerfctrCntl) ||
        !put(A8XX_CP_PERFCTR_CP_SEL(0), cpPerfctrSel0))
        return false;
    if (!on(A8XX_PIPE_BV, A8XX_GRAS_NC_MODE_CNTL, u.gras) || !on(A8XX_PIPE_BR, A8XX_GRAS_NC_MODE_CNTL, u.gras) ||
        !on(A8XX_PIPE_BR, A8XX_RB_CCU_NC_MODE_CNTL, u.rbCcu) || !on(A8XX_PIPE_BR, A8XX_RB_CMP_NC_MODE_CNTL, u.rbCmp) ||
        !sel(A8XX_PIPE_NONE) || !put(A8XX_SP_NC_MODE_CNTL, u.sp) || !put(A8XX_TPL1_NC_MODE_CNTL, u.tpl1))
        return false;
    for (unsigned i = 0; i < sizeof bicubic / 4; ++i)
        if (!put(A8XX_TPL1_BICUBIC_WEIGHTS_TABLE(i), bicubic[i])) return false;
    if (!put(A8XX_UCHE_CLIENT_PF, ucheClientPf)) return false;
    for (uint32_t pipe = A8XX_PIPE_NONE; pipe <= A8XX_PIPE_DDE_BV; ++pipe) {
        if (pipe == A8XX_PIPE_LPAC) continue;
        if (!sel(pipe)) return false;
        for (const auto &r : nonctxt)
            if ((r.pipes >> pipe & 1) && !put(r.offset, r.value)) return false;
    }
    if (!sel(A8XX_PIPE_NONE) || !put(A8XX_RBBM_INTERFACE_HANG_INT_CNTL, hangIntCntl) ||
        !put(A8XX_RBBM_SLICE_INTERFACE_HANG_INT_CNTL, sliceHangIntCntl))
        return false;
    // y38 a8xx_gpu.c:714-721. The low byte selects busy time on XOCLK_0.
    // Slumber already disables the power counters (A840Slumber.h).
    uint32_t select;
    if (busyCounter && (!put(A8XX_GMUAO_GPU_CX_BUSY_MASK, A830_GMU_CX_BUSY_MASK_VALUE) ||
        !read(A8XX_GMUCX_POWER_COUNTER_SELECT_XOCLK_0, select) ||
        !put(A8XX_GMUCX_POWER_COUNTER_SELECT_XOCLK_0,
             (select & ~A830_GMU_PWRCNT_SELECT_MASK) | A830_GMU_PWRCNT_XOCLK0_GPU_BUSY) ||
        !put(A8XX_GMUCX_POWER_COUNTER_ENABLE, A830_GMU_POWER_COUNTER_ENABLE_VALUE)))
        return false;
    if (!on(A8XX_PIPE_BR, A8XX_CP_PROTECT_CNTL_PIPE, protectCntl) ||
        !on(A8XX_PIPE_BV, A8XX_CP_PROTECT_CNTL_PIPE, protectCntl) || !sel(A8XX_PIPE_NONE))
        return false;
    static_assert(sizeof protect / 4 <= A8XX_CP_PROTECT_GLOBAL_COUNT);
    for (unsigned i = 0; i < sizeof protect / 4; ++i)
        if (!put(A8XX_CP_PROTECT_GLOBAL(i), protect[i])) return false;
    constexpr uint32_t last = protect[sizeof protect / 4 - 1];
    if (!on(A8XX_PIPE_BR, A8XX_CP_PROTECT_PIPE(15), last) || !on(A8XX_PIPE_BV, A8XX_CP_PROTECT_PIPE(15), last) ||
        !sel(A8XX_PIPE_NONE) ||
        !on(A8XX_PIPE_BR, A8XX_RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE, A830_RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_VALUE))
        return false;
    for (uint32_t pipe : pipes)
        if (!sel(pipe) || !put(A8XX_CP_APRIV_CNTL_PIPE, pipe == A8XX_PIPE_BR ? aprivBr : apriv) ||
            !put(A8XX_CP_INTERRUPT_STATUS_MASK_PIPE, cpPipeIntMask) ||
            !put(A8XX_CP_HW_FAULT_STATUS_MASK_PIPE, cpHwFaultMask))
            return false;
    return sel(A8XX_PIPE_NONE) && put(A8XX_CP_INTERRUPT_STATUS_MASK_GLOBAL, cpGlobalIntMask) &&
           put(A8XX_RBBM_INT_0_MASK, intMask);
}

// CP_MEM_WRITE {lo, hi, value} and CP_WAIT_MEM_WRITES as raw ring words
// (A830SelfTest::memWriteWords, A830SelfTest.cpp:48-66), then the 4.9 idle
// check. The CPU first stores the complement, so only the GPU's write can
// make the word match; the barrier orders the read after the idle.
IOReturn A840CpStart::memWrite(const A840CpPages::Buffer &scratch, unsigned word, uint32_t value, uint32_t &seen) {
    const auto &c = io_->cp;
    const uint64_t iova = scratch.iova + 4 * word;
    scratch.cpu[word] = ~value;
    if (c.barrier(c.cookie)) return kIOReturnIOError;
    uint32_t words[5]{};
    if (AdrenoPM4Type7(A8XX_PM4_CP_MEM_WRITE, 3, &words[0]) != AdrenoPM4Success ||
        AdrenoPM4Type7(A8XX_PM4_CP_WAIT_MEM_WRITES, 0, &words[4]) != AdrenoPM4Success) return kIOReturnIOError;
    words[1] = uint32_t(iova);
    words[2] = uint32_t(iova >> 32);
    words[3] = value;
    uint32_t wptr = 0;
    IOReturn rc = ring().submitRaw(words, 5, &wptr);
    if (!rc && (rc = cp_.waitIdle(A830_T_CP_IDLE_US))) {
        cp_.dumpStall(nullptr);
        secure_.dumped = cp_.stall().valid;
    }
    if (rc) return rc;
    if (c.barrier(c.cookie)) return kIOReturnIOError;
    seen = scratch.cpu[word];
    return seen == value ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn A840CpStart::leaveSecure(const A840CpPages::Pages &memory, Sm8750Scm *scm, const A830ZapMemoryOps *ops,
                                  const uint8_t *zap, size_t length, uint64_t region, uint64_t bytes) {
    if (left_) return kIOReturnBusy;
    left_ = true;
    const auto scratch = memory[A840CpPages::Scratch];
    if (result_.step != Step::Done || !io_ || !scratch.cpu || !zap || !length)
        return leave(Leave::Refused, kIOReturnNotReady);
    IOReturn rc = zap_.init(scm, ops);
    if (rc) return leave(Leave::Refused, rc);

    if ((rc = memWrite(scratch, 0, secureWord, secure_.seen[0]))) return leave(Leave::SecureWrite, rc);
    // Baldur's initial firmware load can still be making progress at the default one-second deadline.
    // This channel is exclusive here. Preserve explicit budgets and restore the original on either result.
    const uint32_t savedBudget = scm->budget_us;
    if (!savedBudget || savedBudget == Sm8750ScmDefaultBudgetUs) scm->budget_us = 2000000;
    rc = zap_.load(zap, length, region, bytes);
    scm->budget_us = savedBudget;
    if (rc) return leave(Leave::Zap, rc);
    retained_.page[A840CpPages::Scratch] = scratch;
    return open(scratch);
}

// y38 a8xx_gpu.c:621-840,933. Restore from the retained SQE image
// and resident ZAP. Every bootstrap command is raw, never a user fence.
// The ring comes back empty behind the last fence it issued: what the
// GPU did not get to is the scheduler's to send again.
IOReturn A840CpStart::restart(Sm8750Scm *scm) {
    // A transfer that was not reported in time left the clocks forced on, and no more (y38 a8xx_gpu.c:219-223): this start tries again.
    const bool missed = hwcg_.step == Gate::Transfer && hwcg_.rc == kIOReturnTimeout;
    if (result_.init != Init::Full || result_.step != Step::Done || secure_.step != Leave::Done ||
        (hwcg_.step != Gate::None && hwcg_.step != Gate::Done && !missed) ||
        !io_ || !ring().attached()) return kIOReturnNotReady;
    const auto &c = io_->cp;
    uint32_t rd, wr;
    if (c.read32(c.cookie, A8XX_CP_RB_RPTR, &rd) || c.read32(c.cookie, A8XX_CP_RB_WPTR, &wr) || rd || wr)
        return kIOReturnNotReady;

    const bool gate = hwcg_.step != Gate::None;
    hwcg_ = {};
    config_ = {};
    result_ = {};
    result_.init = Init::Full;
    secure_ = {};
    IOReturn rc = program(*io_, retained_, nullptr, scm);
    if (rc) return rc;
    const auto &scratch = retained_[A840CpPages::Scratch];
    if ((rc = memWrite(scratch, 0, secureWord, secure_.seen[0]))) return leave(Leave::SecureWrite, rc);
    if ((rc = open(scratch))) return rc;
    if (gate && (rc = gateClocks()) && rc != kIOReturnTimeout) return rc;
    return begin();
}

// y38 a8xx_gpu.c:473-489,832: protection off, the ring's record, and a chance to leave it.
IOReturn A840CpStart::begin() {
    if (secure_.step != Leave::Done) return kIOReturnNotReady;
    if (rings_.count() == 1) return kIOReturnSuccess;
    IOReturn rc = ring().begin();
    if (!rc && (rc = cp_.waitIdle(A830_T_CP_IDLE_US))) {
        cp_.dumpStall(nullptr);
        secure_.dumped = cp_.stall().valid;
    }
    return rc ? leave(Leave::Switching, rc) : kIOReturnSuccess;
}

IOReturn A840CpStart::open(const A840CpPages::Buffer &scratch) {
    IOReturn rc;
    if ((rc = cp_.exitSecure(A830_T_CP_IDLE_US))) {
        cp_.dumpStall(nullptr);
        secure_.dumped = cp_.stall().valid;
        return leave(Leave::Exit, rc);
    }
    if ((rc = memWrite(scratch, 1, openWord, secure_.seen[1]))) return leave(Leave::OpenWrite, rc);
    if (result_.init == Init::Full) {
        // A830Cp's cached aperture is 0 between its steps; this ends at 0 too.
        const auto &c = io_->cp;
        auto aperture = [&](uint32_t pipe) {
            return !c.write32(c.cookie, A8XX_CP_APERTURE_CNTL_HOST, A8XX_CP_APERTURE_CNTL_HOST_PIPE(pipe)) &&
                   !c.barrier(c.cookie);
        };
        const bool set = aperture(A8XX_PIPE_BR) && !c.write32(c.cookie, A8XX_RB_GC_GMEM_PROTECT, A840HwInit::gmemProtect);
        if (!aperture(A8XX_PIPE_NONE) || !set) return leave(Leave::Gmem, kIOReturnIOError);
        if ((rc = buildRestorePage())) return leave(Leave::Pwrup, rc);
    }
    return leave(Leave::Done, kIOReturnSuccess);
}

// y38 a8xx_gpu.c:395-471,820-830. Aperture is zero after GMEM. The first enabled slice is
// zero (the controller requires every slice). LPAC participates here even though hwInit skips it.
IOReturn A840CpStart::buildRestorePage() {
    using namespace A840HwInit;
    constexpr unsigned nIfpc = sizeof ifpc / sizeof(uint32_t), nPwrup = sizeof pwrup / sizeof(uint32_t);
    static_assert(nIfpc == 84 && nPwrup == 48 && triplets == 65);
    static_assert(NativeAdrenoPwrup::HeaderBytes + (nIfpc + nPwrup) * NativeAdrenoPwrup::PairBytes +
                  triplets * NativeAdrenoPwrup::TripletBytes <= A840CpPages::page);
    const auto &c = io_->cp;
    for (unsigned i = 0; i < nIfpc; ++i)
        if (c.read32(c.cookie, ifpc[i], &ifpcValues_[i])) return kIOReturnIOError;
    for (unsigned i = 0; i < nPwrup; ++i)
        if (c.read32(c.cookie, pwrup[i], &pwrupValues_[i])) return kIOReturnIOError;
    auto select = [&](uint32_t value) {
        return !c.write32(c.cookie, A8XX_CP_APERTURE_CNTL_HOST, value) && !c.barrier(c.cookie);
    };
    unsigned n = 0;
    bool ok = true;
    for (unsigned pipe = A8XX_PIPE_BR; ok && pipe <= A8XX_PIPE_DDE_BV; ++pipe) {
        const uint32_t aperture = A8XX_CP_APERTURE_CNTL_HOST_PIPE(pipe);
        ok = select(aperture);
        for (const auto &r : dynamic) {
            if (!ok) break;
            if (!(r.pipes & (1u << pipe))) continue;
            dynamicValues_[n++] = aperture;
            dynamicValues_[n++] = r.offset;
            ok = !c.read32(c.cookie, r.offset, &dynamicValues_[n++]);
        }
    }
    if (!select(0) || !ok || n != 3 * triplets) return kIOReturnIOError;
    const A830PwrupTables tables{ifpc, ifpcValues_, nIfpc, pwrup, pwrupValues_, nPwrup, dynamicValues_, triplets};
    const auto rc = NativeAdrenoPwrup::buildGen8(tables, const_cast<uint32_t *>(restorePage_), A840CpPages::page);
    if (rc) return rc;
    return c.barrier(c.cookie) ? kIOReturnIOError : kIOReturnSuccess;
}

// The memptrs fence, polled 100 us apart: the completion interrupt has no handler yet. observed: the one seen last.
bool A840CpStart::passed(uint32_t fence, uint32_t *observed) {
    const auto &c = io_->cp;
    const uint64_t start = c.now_us(c.cookie);
    for (;;) {
        *observed = __atomic_load_n(&ring().memptrs()[A830_MEMPTRS_FENCE / 4], __ATOMIC_ACQUIRE);
        if (int32_t(*observed - fence) >= 0) return true;
        if (c.now_us(c.cookie) - start >= A830_T_CP_IDLE_US) return false;
        c.sleep_us(c.cookie, 100);
    }
}

// Steps 8-11 (A840CpStart.h). The IB is pandora level 12's: CP_MEM_WRITE
// {lo, hi, value}, 4 dwords, called from the ring and followed there by
// CP_WAIT_MEM_WRITES. The kernel fence is NativeAdrenoRing's own, so the
// timestamp in memptrs + 4 is the completion criterion; the result word
// shows the IB itself ran. The IB1 registers are read after the wait in
// either case, so a hang shows where the CP stood.
IOReturn A840CpStart::submitIb(const A840CpPages::Pages &memory) {
    if (submitted_) return kIOReturnBusy;
    submitted_ = true;
    using M = A840CpPages;
    const auto ib = memory[M::Ib], out = memory[M::Result];
    if (secure_.step != Leave::Done || !io_ || !ib.cpu || !out.cpu ||
        !io_->cp.now_us || !io_->cp.sleep_us)
        return submitted(Ib::Refused, kIOReturnNotReady);
    const auto &c = io_->cp;

    uint32_t body[4]{}, call[5]{};
    if (AdrenoPM4Type7(A8XX_PM4_CP_MEM_WRITE, 3, &body[0]) != AdrenoPM4Success ||
        AdrenoPM4Type7(A8XX_PM4_CP_INDIRECT_BUFFER, 3, &call[0]) != AdrenoPM4Success ||
        AdrenoPM4Type7(A8XX_PM4_CP_WAIT_MEM_WRITES, 0, &call[4]) != AdrenoPM4Success)
        return submitted(Ib::Submit, kIOReturnIOError);
    body[1] = uint32_t(out.iova);
    body[2] = uint32_t(out.iova >> 32);
    body[3] = ibWord;
    call[1] = uint32_t(ib.iova);
    call[2] = uint32_t(ib.iova >> 32);
    call[3] = 4;
    out.cpu[0] = ~ibWord;
    for (unsigned i = 0; i < 4; ++i) ib.cpu[i] = body[i];
    // Both pages before the ring words; submit orders those itself.
    if (c.barrier(c.cookie)) return submitted(Ib::Submit, kIOReturnIOError);
    const uint64_t start = c.now_us(c.cookie);
    IOReturn rc = ring().submit(call, 5, &indirect_.fence);
    if (rc) return submitted(Ib::Submit, rc);

    const bool done = passed(indirect_.fence, &indirect_.observed);
    indirect_.waited = uint32_t(c.now_us(c.cookie) - start);
    indirect_.wait = !done;
    if (!done) {
        cp_.dumpStall(nullptr);
        indirect_.dumped = cp_.stall().valid;
    }
    static constexpr uint32_t ib1[4] = {A8XX_CP_IB1_BASE, A8XX_CP_IB1_BASE_HI, A8XX_CP_IB1_REM_SIZE,
                                        A840Windows::cpIb1InitSize};
    IOReturn regs = kIOReturnSuccess;
    for (unsigned p = 0; p < 2; ++p)
        for (unsigned i = 0; i < 4 && !regs; ++i)
            regs = cp_.readPipe(p ? A8XX_PIPE_BV : A8XX_PIPE_BR, ib1[i], &indirect_.ib1[p][i]);
    const bool ordered = !c.barrier(c.cookie);
    indirect_.seen = out.cpu[0];

    if (!done) return submitted(Ib::Wait, kIOReturnTimeout);
    if (!ordered || indirect_.seen != ibWord) return submitted(Ib::Word, kIOReturnIOError);
    if (regs) return submitted(Ib::Registers, regs);
    return submitted(Ib::Done, kIOReturnSuccess);
}

// Steps 13-15 (A840CpStart.h). The words the GPU leaves, breadcrumbs and
// target, are read whatever the wait returned, so a hang still shows the
// packet the CP stopped at and how far the fill got.
IOReturn A840CpStart::fill(const A840CpPages::Pages &memory) {
    if (filling_) return kIOReturnBusy;
    filling_ = true;
    using M = A840CpPages;
    const auto ib = memory[M::Blit], out = memory[M::Target], trail = memory[M::Result];
    if (indirect_.step != Ib::Done || !io_ || !ib.cpu || !out.cpu || !trail.cpu)
        return pass(Pass::Refused, kIOReturnNotReady);
    const auto &c = io_->cp;

    uint32_t stream[streamWords]{}, call[4]{}, crumb[crumbWords]{};
    AdrenoPM4Packet packets[maxPackets]{};
    size_t count = 0;
    const size_t n =
        A830SelfTest::blitWords(out.iova, fillBytes, fillWord, BaldurGpuBoard::ccuSysmem, stream, streamWords);
    fill_.stream = uint16_t(n);
    if (!n || AdrenoPM4Plan(stream, n, packets, maxPackets, &count) != AdrenoPM4Success || !count ||
        packets[0].type != 7 || packets[0].identifier != A8XX_PM4_CP_THREAD_CONTROL || packets[0].payload_words != 1 ||
        stream[packets[0].header_word + 1] != (A8XX_CP_THREAD_SYNC | A8XX_CP_THREAD_BR) ||
        AdrenoPM4Type7(A8XX_PM4_CP_MEM_WRITE, 3, &crumb[0]) != AdrenoPM4Success ||
        AdrenoPM4Type7(A8XX_PM4_CP_WAIT_MEM_WRITES, 0, &crumb[4]) != AdrenoPM4Success ||
        AdrenoPM4Type7(A8XX_PM4_CP_INDIRECT_BUFFER, 3, &call[0]) != AdrenoPM4Success)
        return pass(Pass::Stream, kIOReturnBadArgument);
    stream[packets[0].header_word + 1] = A8XX_CP_THREAD_BR | A8XX_CP_THREAD_CONCURRENT_BIN_DISABLE;
    fill_.packets = uint8_t(count);

    // The IB: breadcrumb 0, then each packet followed by its breadcrumb.
    uint32_t w = 0;
    auto put = [&](uint32_t i) {
        const uint64_t at = trail.iova + 4 * (crumbBase + i);
        crumb[1] = uint32_t(at);
        crumb[2] = uint32_t(at >> 32);
        crumb[3] = crumbWord + i;
        for (unsigned k = 0; k < crumbWords; ++k) ib.cpu[w++] = crumb[k];
    };
    for (uint32_t i = 0; i <= count; ++i) trail.cpu[crumbBase + i] = 0;
    put(0);
    for (size_t p = 0; p < count; ++p) {
        for (uint32_t k = 0; k <= packets[p].payload_words; ++k) ib.cpu[w++] = stream[packets[p].header_word + k];
        put(uint32_t(p + 1));
    }
    fill_.words = uint16_t(w);
    call[1] = uint32_t(ib.iova);
    call[2] = uint32_t(ib.iova >> 32);
    call[3] = w;
    for (unsigned i = 0; i < pageWords; ++i) out.cpu[i] = ~fillWord;
    if (c.barrier(c.cookie)) return pass(Pass::Submit, kIOReturnIOError);
    const uint64_t start = c.now_us(c.cookie);
    IOReturn rc = ring().submit(call, 4, &fill_.fence);
    if (rc) return pass(Pass::Submit, rc);

    const bool done = passed(fill_.fence, &fill_.observed);
    fill_.waited = uint32_t(c.now_us(c.cookie) - start);
    fill_.wait = !done;
    if (!done) {
        cp_.dumpStall(nullptr);
        fill_.dumped = cp_.stall().valid;
    }
    IOReturn regs = cp_.readPipe(A8XX_PIPE_BR, A8XX_CP_IB1_REM_SIZE, &fill_.ib1[0]);
    if (!regs) regs = cp_.readPipe(A8XX_PIPE_BR, A840Windows::cpIb1InitSize, &fill_.ib1[1]);
    const bool ordered = !c.barrier(c.cookie);
    while (fill_.crumbs <= count && trail.cpu[crumbBase + fill_.crumbs] == crumbWord + fill_.crumbs) ++fill_.crumbs;
    if (fill_.crumbs && fill_.crumbs <= count) fill_.stuck = stream[packets[fill_.crumbs - 1].header_word];
    fill_.first = uint16_t(pageWords);
    for (unsigned i = 0; i < pageWords; ++i) {
        const uint32_t v = out.cpu[i];
        if (i < fillWords && v == fillWord) ++fill_.filled;
        else if (i >= fillWords && v == ~fillWord) ++fill_.kept;
        else if (fill_.first == pageWords) {
            fill_.first = uint16_t(i);
            fill_.value = v;
        }
    }

    if (!done) return pass(Pass::Wait, kIOReturnTimeout);
    if (!ordered || fill_.crumbs != count + 1) return pass(Pass::Trail, kIOReturnIOError);
    if (fill_.first != pageWords) return pass(Pass::Pixels, kIOReturnIOError);
    if (regs) return pass(Pass::Registers, regs);
    return pass(Pass::Done, kIOReturnSuccess);
}

IOReturn A840CpStart::gateClocks() {
    auto stop = [&](Gate step, IOReturn rc) { hwcg_.step = step; return hwcg_.rc = rc; };
    if (hwcg_.step != Gate::None) return kIOReturnBusy;
    if (!io_ || result_.step != Step::Done || !io_->cp.delay_us) return stop(Gate::Refused, kIOReturnNotReady);
    const auto &c = io_->cp;
    auto write = [&](uint32_t dw, uint32_t v) { return !c.write32(c.cookie, dw, v); };
    if (!write(A8XX_GMUAO_CGC_MODE_CNTL, 0) || !write(A8XX_GMUAO_CGC_DELAY_CNTL, cgcDelay) ||
        !write(A8XX_GMUAO_CGC_HYST_CNTL, cgcHysteresis)) return stop(Gate::Mode, kIOReturnIOError);
    if (!write(A8XX_RBBM_CLOCK_CNTL_GLOBAL, 1) || !write(A8XX_RBBM_CGC_GLOBAL_LOAD_CMD, 1) ||
        !write(A8XX_RBBM_CGC_P2S_TRIG_CMD, 1)) return stop(Gate::Load, kIOReturnIOError);
    while (hwcg_.reads < cgcReads) {
        ++hwcg_.reads;
        if (c.read32(c.cookie, A8XX_RBBM_CGC_P2S_STATUS, &hwcg_.status)) return stop(Gate::Transfer, kIOReturnIOError);
        if ((hwcg_.status & A8XX_RBBM_CGC_P2S_STATUS_TXDONE) || hwcg_.reads == cgcReads) break;
        c.delay_us(c.cookie, 1);
    }
    if (!(hwcg_.status & A8XX_RBBM_CGC_P2S_STATUS_TXDONE)) return stop(Gate::Transfer, kIOReturnTimeout);
    if (!write(A8XX_RBBM_CLOCK_CNTL_GLOBAL, 0)) return stop(Gate::Unforce, kIOReturnIOError);
    return stop(Gate::Done, kIOReturnSuccess);
}

IOReturn A840CpStart::readConfig() {
    if (config_.read || !io_) return kIOReturnNotReady;
    config_.read = true;
    IOReturn first = kIOReturnSuccess;
    for (unsigned i = 0; i < sizeof readbacks / sizeof readbacks[0]; ++i) {
        const IOReturn rc = cp_.readPipe(readbacks[i].pipe, readbacks[i].reg, &config_.words[i]);
        if (!first) first = rc;
    }
    return config_.rc = first;
}
