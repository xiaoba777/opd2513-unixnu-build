// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840Irq.h"

// XNU platform-12377-arm64e/ArmCpu/ArmCpu.cpp:651-672,850-904. No detach.
// attach publishes a permanent callback AND enables the line. set_enabled
// writes the distributor bit but neither checks ownership nor joins an ISR.
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_set_enabled(uint32_t, bool);

namespace {
using C = A840Controller;
// boards/baldur/board.toml [adreno.irqs], validated against y38 by
// tools/build-support/baldur_gpu.py:176-196. GIC INTIDs, already include 32.
constexpr uint32_t ids[] = {BaldurGpuBoard::gmuIrq, BaldurGpuBoard::hfiIrq};
static_assert(ids[0] == 337 && ids[1] == 336);
constexpr uint32_t aoBase = A8XX_GMUAO_AO_HOST_INTERRUPT_CLR;
constexpr uint32_t cxBase = A8XX_GMUCX_ICACHE_CONFIG;
constexpr uint32_t aoMask = A8XX_GMUAO_AO_HOST_INTERRUPT_MASK - aoBase;
constexpr uint32_t hfiMask = A8XX_GMUCX_GMU2HOST_INTR_MASK - cxBase;
// The AO mask implements bits 6:0 only. M3c round 15 (Y700.md record 27)
// wrote all-ones and read back 0x7f; the HFI mask kept all 32 bits. y38
// never reads either back (a6xx_gmu.c:1103-1104,1389-1395). Compare only
// what the register can hold.
constexpr uint32_t aoBits = 0x7f;
constexpr uint32_t aoValue(uint32_t v) { return v & aoBits; }
static_assert(aoValue(A830_GMU_AO_MASK_RUN) == 0x56);
constexpr uint32_t cm3 = A830_GMU2HOST_CM3_FAULT_LINUX;
constexpr uint32_t openBit = 1u << 31;
static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));
// Built-in KC lifetime. A single atomic admission operation pins the
// receiver before the ISR can read its pointer. Closed arrivals touch
// only the permanent slot. Never reset the counter between leases.
struct Slot {
    uint32_t gate;
    bool attached, valid;
};
Slot lines[2]{};
uint32_t claimed;
A840Irq *receiver;

inline void fenceDevice() {
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
uint32_t load(volatile uint32_t *p) {
    const uint32_t v = *p;
    fenceDevice();
    return v;
}
bool valid(C::Mapping m, C::Mapping want) {
    const auto addr = reinterpret_cast<uintptr_t>(m.data);
    return addr && !(addr & 3) && m.bytes == want.bytes && m.physical == want.physical &&
           addr <= UINTPTR_MAX - m.bytes;
}
} // namespace

void A840Irq::dispatch(void *p) {
    auto *slot = static_cast<Slot *>(p);
    if (__atomic_fetch_add(&slot->gate, 1u, __ATOMIC_ACQUIRE) & openBit)
        receiver->receive(slot == lines ? 0 : 1);
    __atomic_fetch_sub(&slot->gate, 1u, __ATOMIC_RELEASE);
}

// y38 a6xx_gmu.c:22-83 queues work on a firmware fault independently of
// CP activity. Exchange on both sides: either the IRQ takes the callback,
// or registration acquires its earlier exchange and sees the sticky bit.
void A840Irq::watchFirmware(Wake wake) {
    (void)__atomic_exchange_n(&wake_, wake, __ATOMIC_ACQ_REL);
    if ((aoStatus() & A830_GMU_AO_WDOG_BITE) || (hfiStatus() & cm3)) wakeFirmware();
}
void A840Irq::wakeFirmware() {
    if (Wake wake = __atomic_exchange_n(&wake_, Wake{}, __ATOMIC_ACQ_REL)) wake();
}

void A840Irq::receive(unsigned index) {
    // TB323FU y38 a6xx_gmu.c:38-83,1090-1096. Publish each fault BEFORE
    // acknowledging it so the polling owner cannot miss a consumed fault.
    const uint32_t raw = index ? load(cx_ + (A8XX_GMUCX_GMU2HOST_INTR_INFO - cxBase))
                               : load(ao_ + (A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS - aoBase));
    if (raw == UINT32_MAX) {
        // Lost access. Never echo all ones into a W1C register. This direct
        // GIC write cannot sleep. The owner must still disable and drain.
        latch();
        (void)armcpu_spi_set_enabled(ids[index], false);
        return;
    }
    volatile uint32_t *clear;
    uint32_t ack;
    if (index) {
        // Only Linux CM3_FAULT belongs to this IRQ. Leave MSGQ, OOB ACK
        // and all other polled bits to A830Hfi / A840Gx.
        if (!(raw & cm3)) return;
        __atomic_fetch_or(&hfiStatus_, cm3, __ATOMIC_RELEASE);
        latch();
        clear = cx_ + (A8XX_GMUCX_GMU2HOST_INTR_CLR - cxBase);
        ack = cm3;
    } else {
        if (!raw) return;
        __atomic_fetch_or(&aoStatus_, raw, __ATOMIC_RELEASE);
        if (raw & A830_GMU_AO_WDOG_BITE) latch();
        // y38 records AHB and fence diagnostics without resetting the GMU.
        if (raw & A830_GMU_AO_FENCE_ERR) {
            const auto detail = load(ao_ + (A8XX_GMUAO_AHB_FENCE_STATUS - aoBase));
            __atomic_store_n(&fence_, detail, __ATOMIC_RELEASE);
        }
        clear = ao_ + (A8XX_GMUAO_AO_HOST_INTERRUPT_CLR - aoBase);
        ack = raw;
    }
    // Order the normal-memory latch against the subsequent Device write.
    fenceDevice();
    *clear = ack;
    fenceDevice();
    if (index || (raw & A830_GMU_AO_WDOG_BITE)) wakeFirmware();
}

bool A840Irq::disable(unsigned index) {
    if (!pending_[index]) return true;
    const auto rc = armcpu_spi_set_enabled(ids[index], false);
    auto *gate = &lines[index].gate;
    __atomic_fetch_and(gate, ~openBit, __ATOMIC_ACQ_REL);
    // No waits in the hard IRQ path. A stalled CPU must not permit unmap.
    for (unsigned spin = 0; spin < 100000 && rc == kIOReturnSuccess; ++spin) {
        if (!__atomic_load_n(gate, __ATOMIC_ACQUIRE)) {
            pending_[index] = false;
            return true;
        }
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    latch();
    return false;
}

bool A840Irq::install(unsigned index) {
    auto &line = lines[index];
    if (line.attached) return line.valid || refuse(10, uint8_t(index));
    uint32_t readback = 0;
    const IOReturn rc = armcpu_spi_attach(ids[index], false, dispatch, &line, &readback, nullptr);
    // In particular never disable somebody else's SPI.
    if (rc != kIOReturnSuccess) return refuse(8, uint8_t(index), uint32_t(rc));
    pending_[index] = true;
    line.attached = true;
    line.valid = readback == A830_SPI_LEVEL_READBACK;
    if (!disable(index)) return refuse(9, uint8_t(index), readback);
    return line.valid || refuse(10, uint8_t(index), readback);
}

uint32_t A840Irq::cold(const C::Registers &r) {
    const auto want = C::layout();
    if (!valid(r.ao, want.ao) || !valid(r.cx, want.cx)) return 1;
    // Each mask holds its reset value 0 after CX power-up (Y700.md item 20,
    // M3c round 8: AO and HFI both read 0), or all-ones once bind masked
    // it. Any other value is a configuration this boot did not make.
    auto masked = [](uint32_t v) { return !v || v == UINT32_MAX; };
    const uint32_t ao = aoValue(load(r.ao.data + aoMask));
    uint32_t bits = 0;
    if (load(r.cx.data + (A8XX_GMUCX_CM3_SYSRESET - cxBase)) != A830_GMU_CM3_SYSRESET_ASSERT) bits |= 2;
    if (load(r.ao.data + (A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS - aoBase))) bits |= 4;
    if (load(r.cx.data + (A8XX_GMUCX_GMU2HOST_INTR_INFO - cxBase))) bits |= 8;
    if (ao && ao != aoBits) bits |= 16;
    if (!masked(load(r.cx.data + hfiMask))) bits |= 32;
    return bits;
}

bool A840Irq::bind(const C::Registers &r, const C::Services &s) {
    failure_ = {};
    if (claimed_ || faulted() || !s.held || !s.held(s.context, C::Arena::Gpu)) return refuse(1);
    const auto want = C::layout();
    if (!valid(r.ao, want.ao) || !valid(r.cx, want.cx)) return refuse(2);
    const auto ao = reinterpret_cast<uintptr_t>(r.ao.data), cx = reinterpret_cast<uintptr_t>(r.cx.data);
    const auto self = reinterpret_cast<uintptr_t>(this);
    if ((ao < cx + r.cx.bytes && cx < ao + r.ao.bytes) ||
        (ao < self + sizeof *this && self < ao + r.ao.bytes) ||
        (cx < self + sizeof *this && self < cx + r.cx.bytes)) return refuse(3);
    uint32_t free = 0;
    if (!__atomic_compare_exchange_n(&claimed, &free, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return refuse(4);
    claimed_ = true;
    // y38 a6xx_gmu.c:1389-1394, 1103-1104. AO and HFI both reset
    // unmasked. Mask the idle, owned device before ArmCpu auto-enables
    // either line, without acknowledging any pending work. The controller
    // clears AO and opens it later. coldSources() refuses a partial mask.
    auto maskSources = [&]() {
        if (!s.held(s.context, C::Arena::Gpu)) return refuse(5);
        if (const auto bits = cold(r))
            return refuse(6, 0, bits, load(r.ao.data + (A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS - aoBase)));
        auto *const ao = r.ao.data + aoMask, *const hfi = r.cx.data + hfiMask;
        if (!load(ao)) *ao = UINT32_MAX;
        if (!load(hfi)) *hfi = UINT32_MAX;
        fenceDevice();
        const auto bits = cold(r);
        const uint32_t aoRead = load(ao), hfiRead = load(hfi);
        if (bits || aoValue(aoRead) != aoBits || hfiRead != UINT32_MAX)
            return refuse(7, uint8_t(bits), aoRead, hfiRead);
        return true;
    };
    if (!maskSources() || !install(0) || !install(1)) {
        latch();
        if (!pending_[0] && !pending_[1]) stop();
        return false;
    }
    ao_ = r.ao.data;
    cx_ = r.cx.data;
    context_ = s.context;
    held_ = s.held;
    receiver = this;
    bound_ = true;
    return true;
}

bool A840Irq::changeIrq(uint32_t id, bool enable) {
    if (!bound_ || (id != ids[0] && id != ids[1])) return false;
    const unsigned index = id == ids[1];
    if (!enable) return pending_[index] && disable(index);
    // y38 a6xx_gmu.c:1388-1395,1424-1426. The controller programs the
    // device, then asks us to open AO before firmware and HFI after START.
    if (pending_[1] || pending_[0] != (id == ids[1]) ||
        faulted() || !held_(context_, C::Arena::Gpu) ||
        aoValue(load(ao_ + aoMask)) != aoValue(A830_GMU_AO_MASK_RUN) ||
        load(cx_ + hfiMask) != (index ? ~cm3 : UINT32_MAX)) return false;
    pending_[index] = true;
    __atomic_fetch_or(&lines[index].gate, openBit, __ATOMIC_RELEASE);
    if (armcpu_spi_set_enabled(id, true) == kIOReturnSuccess && !faulted()) return true;
    latch();
    disable(index);
    return false;
}

bool A840Irq::stop() {
    if (!claimed_) return true;
    bound_ = false;
    const bool ao = disable(0);
    const bool hfi = disable(1);
    if (!ao || !hfi) return false;
    receiver = nullptr;
    ao_ = cx_ = nullptr;
    held_ = nullptr;
    context_ = nullptr;
    claimed_ = false;
    __atomic_store_n(&claimed, 0u, __ATOMIC_RELEASE);
    return true;
}
