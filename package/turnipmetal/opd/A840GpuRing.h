// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD C2: GpuIb command words and the bridge from TurnipMetal's GpuRings callbacks to
// OPD's A840 NativeAdrenoRing. No MMIO and no OPD header is used here: the board binds the
// word-level callbacks to gRing.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "A840GpuAdapter.h"

namespace a840 {

// PM4 type-7 headers carry two parity bits (bits 23 and 15) that make each field's
// population odd. UniXNU's AdrenoPM4Type7 does the same; the static_asserts below pin
// that kit's own test vectors.
constexpr uint32_t Type7ParityBit(uint32_t value)
{
    value ^= value >> 16;
    value ^= value >> 8;
    value ^= value >> 4;
    value ^= value >> 2;
    value ^= value >> 1;
    return (value & 1u) ^ 1u;
}
constexpr uint32_t Type7Header(uint32_t opcode, uint32_t payloadWords)
{
    return 0x70000000u | (opcode << 16) | (payloadWords & 0x3fffu) |
           (Type7ParityBit(opcode) << 23) | (Type7ParityBit(payloadWords) << 15);
}

inline constexpr uint32_t kCpIndirectBufferOpcode = 0x3fu;
inline constexpr uint32_t kCpIndirectBufferWords = 3u;
inline constexpr uint32_t kCpNopOpcode = 0x10u;
inline constexpr uint32_t kCpNopWords = 0u;
inline constexpr uint32_t kMaxIbDwords = 0xfffffu;   /* CP_INDIRECT_BUFFER IB_SIZE, bits 0..19 */
inline constexpr size_t RingMaxWords = GpuMaxIbs * 4u;
inline constexpr uint32_t kCpIndirectBufferHeader = Type7Header(kCpIndirectBufferOpcode, kCpIndirectBufferWords);
inline constexpr uint32_t kCpNopHeader = Type7Header(kCpNopOpcode, kCpNopWords);
static_assert(Type7Header(0x26u, 0u) == 0x70268000u, "AdrenoPM4 test vector");
static_assert(Type7Header(0x10u, 1u) == 0x70100001u, "AdrenoPM4 test vector");
static_assert(Type7Header(0x3du, 3u) == 0x703d8003u, "AdrenoPM4 test vector");
static_assert(kCpIndirectBufferHeader == 0x70bf8003u, "CP_INDIRECT_BUFFER {3}");
static_assert(kCpNopHeader == 0x70108000u, "CP_NOP {0}, the old OPD recovery path's header");

// Encodes GpuIb[] as CP_INDIRECT_BUFFER packets, or one empty CP_NOP when count is zero.
// GpuIbBegins needs no inter-IB barrier here: this A840 mode has one physical ring and no
// CP preemption (Y700's NativeAdrenoRing::between() also emits nothing without a switch
// record). Invalid input leaves the output untouched and *wordCount zero.
IOReturn EncodeGpuIbs(const GpuIb *ibs, unsigned count, uint32_t *words, size_t capacity, size_t *wordCount);

// Word-level view of OPD's NativeAdrenoRing. The board binds these to gRing:
//   useContext  -> NativeAdrenoRing::useContext (only when count != 0)
//   submitFramed-> NativeAdrenoRing::submitFramed(words, count, &sequence)
//   fenceValue  -> NativeAdrenoRing::fenceValue (raw completion fence, never blocking)
//   requestContextReset -> NativeAdrenoRing::requestContextReset (called once by the
//                  bridge's constructor: attach/CP init do not set reset_pending_)
//   kick        -> NativeAdrenoRing::kick (optional retry; the board calls kick() only
//                  from a thread-context stall path)
struct A840RingDeviceOps {
    void *context = nullptr;
    void (*useContext)(void *context, uint32_t gpuContext) = nullptr;
    IOReturn (*submitFramed)(void *context, const uint32_t *words, size_t count, uint32_t *sequence) = nullptr;
    IOReturn (*fenceValue)(void *context, uint32_t *value) = nullptr;
    void (*requestContextReset)(void *context) = nullptr;
    IOReturn (*kick)(void *context) = nullptr;
};

// Bridges TurnipMetal's A840RingOps to the word-level OPD ring. One submit thread at a
// time; completed() is safe from any context. Allocate this statically or embed it in the
// board: its command buffer is too large for a kernel stack.
class A840GpuRingSubmit final {
public:
    explicit A840GpuRingSubmit(const A840RingDeviceOps &ops);
    A840GpuRingSubmit(const A840GpuRingSubmit &) = delete;
    A840GpuRingSubmit &operator=(const A840GpuRingSubmit &) = delete;

    // Maps kIOReturnNoResources to kIOReturnBusy. On success *sequence receives the
    // NativeAdrenoRing fence this submission issued.
    IOReturn submit(uint32_t gpuContext, const GpuIb *ibs, unsigned count, uint32_t *sequence);
    // Reads the raw completion fence without blocking and keeps the newest value seen.
    // A failed read returns the last cached value.
    uint32_t completed() const;
    // A GpuRings::look implementation must not touch registers: GpuScheduler::complete()
    // can run from the fence interrupt. The bridge's look callback is a no-op.
    void look() const;
    // Wall-clock retry of the ring write pointer for the board's thread-context stall
    // path only; never call this from look(), an interrupt or complete().
    IOReturn kick();
    // After NativeAdrenoRing was restarted at `completed`: drops the cached completion.
    // Call while the ring is quiescent; the board also calls A840GpuRings::restart() to
    // drop queued lanes. NativeAdrenoRing::restart sets its own context reset.
    void reset(uint32_t completed);

    // The callbacks for A840GpuRings. They keep a pointer to this object.
    A840RingOps ringOps();

private:
    static IOReturn submitCallback(void *self, uint32_t gpuContext, const GpuIb *ibs, unsigned count, uint32_t *sequence);
    static uint32_t completedCallback(void *self);
    static void lookCallback(void *self);

    A840RingDeviceOps ops_{};
    mutable uint32_t lastCompleted_ = 0;
    uint32_t words_[RingMaxWords]{};
};

} // namespace a840
