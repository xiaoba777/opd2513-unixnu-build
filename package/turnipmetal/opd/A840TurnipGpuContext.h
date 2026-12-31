// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD C2: the 39-bit GPU kernel context for the TurnipMetal-only A840 KMD. It owns the
// single physical ring's fixed-IOVA SQE/AQE/ring/memptrs/pwrup/scratch buffers in
// TurnipMetal's GpuSpace, ready for OPD's NativeAdrenoCpInit and NativeAdrenoRing. It
// does not program the SMMU, the CP registers or gRing itself.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "GpuSpace.h"

namespace a840 {

class A840TurnipGpuContext final {
public:
    enum : unsigned {
        Sqe, Aqe, Ring, Memptrs, Pwrup, Scratch, Count
    };
    // OPD2513's old A840 GPU context addresses. The old preemption records, SMMU-info
    // pages and second ring are deliberately absent: TurnipMetal's first mode has one
    // physical ring and no CP preemption.
    enum : uint64_t {
        SqeIova = 0x100000, AqeIova = 0x140000, RingIova = 0x200000,
        MemptrsIova = 0x300000, PwrupIova = 0x301000, ScratchIova = 0x302000
    };
    enum : size_t {
        SqeBytes = 0x20000, AqeBytes = 0x8000, RingBytes = 0x8000,
        MemptrsBytes = 0x1000, PwrupBytes = 0x1000, ScratchBytes = 0x1000
    };
    // A GpuConnection id starts at 1, so this owner cannot be claimed by a user job
    // through GpuSpace::readable().
    static constexpr uint32_t KernelOwner = 0xffffffffu;

    A840TurnipGpuContext() = default;
    A840TurnipGpuContext(const A840TurnipGpuContext &) = delete;
    A840TurnipGpuContext &operator=(const A840TurnipGpuContext &) = delete;

    // The GpuSpace must already be prepared and have its walker attached. sqe/aqe are the
    // firmware bytes to copy (the caller strips any firmware-file header; the buffers are
    // zeroed first). SQE/AQE are mapped read+execute; the other four are read+write. All
    // six use non-cacheable GPU mappings and are made CPU write-combined here. The board
    // still needs its write-order barrier before the CP reads later CPU writes to
    // ring/memptrs/pwrup/scratch.
    IOReturn prepare(GpuSpace &space, unsigned output_bits,
                     const uint8_t *sqe, size_t sqe_bytes,
                     const uint8_t *aqe, size_t aqe_bytes);
    // Unmaps and frees every buffer. Only for a startup abort or after the GPU is
    // quiescent; no new translation may reach these addresses afterwards.
    void release(GpuSpace &space);

    bool ready() const { return ready_; }
    uint64_t iova(unsigned index) const;
    size_t bytes(unsigned index) const;
    uint64_t physical(unsigned index) const;
    void *cpu(unsigned index) const;

private:
    void cleanup(GpuSpace &space);

    GpuSpace *space_ = nullptr;
    GpuMemory memories_[Count]{};
    GpuRange ranges_[Count]{};
    bool ready_ = false;
};

} // namespace a840
