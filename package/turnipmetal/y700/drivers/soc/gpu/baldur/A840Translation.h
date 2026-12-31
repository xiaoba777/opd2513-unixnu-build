// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Tables.h"
#include "A840Smmu.h"
#include "../Sm8750Gpu/adreno830/NativeAdrenoSmmuContext.h"

// An exclusive cold-boot lease for the GMU stream only. Keep this object,
// the clock/power votes, fault handlers, mappings, BOs and bank/ASID/slot
// reservations alive until canRelease(). Serialize all entries outside IRQ.
class A840Translation final {
public:
    struct Route {
        unsigned slot[3]; // GPU, LPAC and GMU, all initially unused and faulting
        unsigned bank[2], irq[2]; // GPU, GMU. The platform must confirm IRQ routing.
        uint32_t reservedSlots, reservedBanks, asid, actlr;
        A840SmmuSpan ram;
    };
    struct Lease {
        void *owner;
        // Unrevocable for the whole transaction. Includes the global SMMU
        // lock, CX, clocks, coherent walks, exact reserved resources, approved
        // ACTLR, global and bank fault handlers, and a clear fault latch.
        bool (*held)(void *, const Route &);
        // All clients stopped, transactions drained. Required even on stop.
        bool (*quiet)(void *);
    };
    enum class State { Idle, Staged, Inspect, Program, Check, RouteStream, Active, Block, Disable, Parked, Stopped, Retain };
    A840Translation() = default;
    A840Translation(const A840Translation &) = delete;
    A840Translation &operator=(const A840Translation &) = delete;

    // No hardware access. The same objects must remain stable through stop.
    bool stage(A840Buffers &, A840Tables &);
    bool install(const A840Controller::Mapping &, const Route &, const Lease &);
    // After disabling the owned bank, drain the fault receiver using
    // lease.owner before allowing either allocation to be retired.
    bool stop(bool (*drained)(void *) = nullptr);
    bool active() const { return state_ == State::Active && lease_.held(lease_.owner, route_); }
    State state() const { return state_; }
    bool canRelease() const { return state_ == State::Idle || state_ == State::Staged || state_ == State::Stopped; }
    A840SmmuReport report() const { return report_; }
    ArmSmmu4KStatus error() const { return error_; }

    // The GPU and LPAC streams (route.slot[0] and [1]) on the GPU bank
    // (route.bank[0], CB0), while the GMU context is Active. Both streams, as the SQE
    // fetches through LPAC too (A830Cp.h:41-44). Once this has written
    // anything, stop() retains every table and buffer: the SQE may still
    // fetch, and only a halted SQE with GX on could prove otherwise. No
    // fault IRQ for this bank: HUPCF, and the record reads its FSR.
    enum class Gpu { None, Program, Active, Retain };
    Gpu gpu() const { return gpu_; }
    ArmSmmu4KStatus gpuError() const { return gpuError_; }
    // Y700.md next step 4: CB0 for upstream's NativeAdrenoGpuContext, one
    // per install. Its callbacks run the device-proven sequence of the kit
    // (smmu/A840Kit.h) on the image it is given, with its TTBR1 guard. Both GPU slots are routed on
    // the GPU stream's route: the kit refuses a stream
    // when another live route uses the bank (A840KitStreams.c scan), so
    // the LPAC claim and route of addStream only confirm it. Its io is
    // this lease's restricted I/O. Null for the second one.
    const NativeAdrenoSmmuProgrammer *gpuProgrammer();
    // A830Cp's start gate: the owned GPU routes and the CB0 image as
    // attached. s2cr receives the LPAC slot's S2CR.
    bool gpuRouted(uint32_t *s2cr);
    // CB0 as the bank holds it now, once gpuProgrammer took
    // it: a record only, read through the lease's I/O (whether the CP
    // leaves TTBR1 and TCR.EPD1 as programmed). read: every register read.
    struct Cb0 { uint32_t sctlr, tcr, fsr; uint64_t ttbr0, ttbr1; bool read; };
    Cb0 gpuSample() const;
    // CB0's fault bits, cleared, and the first one's address: 0 for none, or where nothing could be read. The GPU goes on
    // after a fault (HUPCF), but until the bits are cleared gpuRouted() answers no, and handoff() and park() with it
    // (A840Platform::powerOff() clears them first).
    uint32_t takeGpuFault(uint64_t &far);
    // Record only: sGFSR and the FSR of both banks. Nothing is cleared.
    struct Sticky { uint32_t gfsr, fsr[2]; bool valid; };
    Sticky sticky();

private:
    bool permitted() const;
    bool inspect();
    void restrictIo();
    bool writable(size_t, bool) const;
    bool observe();
    friend class A840Platform;
    bool programGmu(bool retained);
    bool block();
    // Before a way off, nothing written: whether park() will find both banks and the GPU's streams as they were programmed. A fault's
    // bits are no hindrance, powerOff() clears them. differs: CB0's registers that are not the image's, in differing()'s order.
    bool parkable(uint32_t &differs);
    bool park();
    bool resume();
    bool observeGpu();
    bool gpuPrecheck(const ArmSmmu4KStream *streams);
    enum class Enable { Clean, Retain, Done };
    Enable gpuEnable();
    unsigned gpuStreamIndex(unsigned bank, const ArmSmmu4KStream *) const;
    IOReturn claimGpu(unsigned bank, const ArmSmmu4KStream *);
    IOReturn programGpu(unsigned bank, const ArmSmmu4KContextImage &, uint64_t ttbr1, NativeAdrenoSmmuProgramReport &);
    IOReturn routeGpu(unsigned bank, const ArmSmmu4KStream *);
    IOReturn verifyGpu(unsigned bank, const ArmSmmu4KStream *, size_t);
    IOReturn faultGpu(unsigned bank);
    IOReturn disableGpu(unsigned bank);
    bool unpin();
    bool retain(ArmSmmu4KStatus);
    A840Buffers *buffers_ = nullptr;
    A840Tables *tables_ = nullptr;
    Route route_{};
    Lease lease_{};
    State state_ = State::Idle;
    A840SmmuSnapshot image_{};
    A840SmmuReport report_{};
    ArmSmmu4KStatus error_ = ArmSmmu4KSuccess;
    A840KitMmio aperture_{};
    ArmSmmu4KIo io_{}, raw_{};
    A840KitContext context_{};
    A840KitStreamState stream_{};
    A840KitProgramResult program_{};
    A840KitStreamResult transition_{};
    Gpu gpu_ = Gpu::None;
    ArmSmmu4KStatus gpuError_ = ArmSmmu4KSuccess;
    A840KitContext gpuContext_{};
    A840KitStreamState gpuStream_{};
    A840KitProgramResult gpuProgram_{};
    A840KitStreamResult gpuTransition_{};
    bool ctx_ = false;   // gpuProgrammer() gave CB0 away
    NativeAdrenoSmmuProgrammer programmer_{};
    unsigned claimed_ = 0; // bit 0 the GPU stream, bit 1 LPAC
};
