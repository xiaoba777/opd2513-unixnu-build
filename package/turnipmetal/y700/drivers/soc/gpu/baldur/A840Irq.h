// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Controller.h"

// One GPU lease. The owner serializes bind/changeIrq/stop in thread context
// and forwards the controller's Services callbacks to changeIrq and faulted.
// After prepare(), hold CM3 in reset with the AO and HFI masks each at
// its reset value or masked. bind masks both under a sealed Gpu lease
// BEFORE launch.
// Keep this receiver, mappings and lease alive until stop() succeeds, even
// after a failed bind. canRelease() covers IRQ users only, not DMA or power.
class A840Irq final {
public:
    A840Irq() = default;
    A840Irq(const A840Irq &) = delete;
    A840Irq &operator=(const A840Irq &) = delete;
    // Bits of what keeps the sources from cold: 1 layout, 2 CM3 out of
    // reset, 4 AO status, 8 GMU2HOST info, 16 AO mask, 32 HFI mask.
    static uint32_t cold(const A840Controller::Registers &);
    static bool coldSources(const A840Controller::Registers &r) { return !cold(r); }
    // Why the last bind() refused (step 0: it did not): 1 claimed, latched
    // or no Gpu lease; 2 mapping layout; 3 views overlap; 4 claimed by
    // another receiver; 5 lease lost before masking; 6 not cold (a: cold()
    // bits, b: AO status); 7 masks not read back as masked (line: cold()
    // bits after masking, a: AO, b: HFI); 8 attach refused (a: IOReturn);
    // 9 disable after attach; 10 not a level Group 1 line (a: ArmCpu's
    // readback). line: the SPI index (0 AO, 1 HFI) for 8-10.
    struct Failure { uint8_t step, line; uint32_t a, b; };
    const Failure &failure() const { return failure_; }
    bool bind(const A840Controller::Registers &, const A840Controller::Services &);
    bool changeIrq(uint32_t id, bool enable);
    bool stop();
    // Once after publication. Boot lifetime like the receiver. May run in IRQ context.
    using Wake = void (*)();
    void watchFirmware(Wake);
    bool canRelease() const { return !claimed_; }
    bool faulted() const { return __atomic_load_n(&fault_, __ATOMIC_ACQUIRE) != 0; }
    uint32_t aoStatus() const { return __atomic_load_n(&aoStatus_, __ATOMIC_ACQUIRE); }
    uint32_t fenceStatus() const { return __atomic_load_n(&fence_, __ATOMIC_ACQUIRE); }
    uint32_t hfiStatus() const { return __atomic_load_n(&hfiStatus_, __ATOMIC_ACQUIRE); }

private:
    static void dispatch(void *);
    void receive(unsigned index);
    void wakeFirmware();
    Wake wake_ = nullptr;
    void latch() { __atomic_store_n(&fault_, 1u, __ATOMIC_RELEASE); }
    bool refuse(uint8_t step, uint8_t line = 0, uint32_t a = 0, uint32_t b = 0) {
        failure_ = {step, line, a, b};
        return false;
    }
    bool install(unsigned index);
    bool disable(unsigned index);
    volatile uint32_t *ao_ = nullptr, *cx_ = nullptr;
    void *context_ = nullptr;
    bool (*held_)(void *, A840Controller::Arena) = nullptr;
    uint32_t fault_ = 0, aoStatus_ = 0, fence_ = 0, hfiStatus_ = 0;
    bool claimed_ = false, bound_ = false, pending_[2]{};
    Failure failure_{};
};
