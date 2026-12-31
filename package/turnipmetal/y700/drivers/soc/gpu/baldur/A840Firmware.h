// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Memory.h"
#include "../StockFirmware.h"
#include "../Sm8750Gpu/adreno830/A830GmuFirmware.h"
#include "../Sm8750Gpu/adreno830/NativeAdrenoFirmware.h"

static_assert(kFirmwareGpuModel == 840, "A840 requires the baldur firmware manifest");

// Keep this object off the kernel stack. The image and CPU spans must be
// independent, stable and exclusively owned until the synchronous load ends.
// The board supplies the TCM adapter. No physical memory is mapped here.
class A840Firmware {
public:
    struct Span { uint8_t *cpu; size_t capacity; };
    struct Bus {
        void *context;
        bool (*write)(void *, A840Windows::Address, uint32_t);
        bool (*read)(void *, A840Windows::Address, uint32_t &);
        bool (*barrier)(void *);
    };
    enum class State { Idle, Manifest, Layout, Checked, Veto, Load, Verify, Ready };
    State state() const { return state_; }
    uint32_t coreVersion() const { return state_ == State::Ready ? blocks_.core : 0; }
    uint32_t hfiVersion() const { return state_ == State::Ready ? blocks_.hfi : 0; }

    // The IOKit receiver checks all destinations before reserving DMA
    // memory. load() repeats this check on the actual immutable image.
    bool inspect(const uint8_t *image, size_t length, uint32_t pageBytes, uint64_t log, uint64_t hfi) {
        if (state_ != State::Idle) return false;
        state_ = State::Manifest;
        const auto &file = kFiles[NativeAdrenoFirmwareGmu];
        NativeAdrenoFirmwareRules rules{};
        rules.bytes = file.length;
        for (unsigned i = 0; i < sizeof rules.sha256; ++i) rules.sha256[i] = file.digest[i];
        NativeAdrenoFirmwareView view{};
        if (NativeAdrenoFirmware::validate(image, length, &rules, &view) ||
            A830GmuFirmware::parse(view.bytes, view.length, &blocks_) || blocks_.versions != 7) return false;

        state_ = State::Layout;
        const auto &plan = layout_;
        if (!A840Memory::plan(pageBytes, log, hfi, layout_)) return false;
        A840Memory::Destination dest{};
        for (unsigned i = 0; i < blocks_.requests; ++i) {
            const auto &r = blocks_.request[i];
            if (!plan.resolve(r.iova, r.bytes, dest) ||
                (r.type == A830GmuTypePreallocPersist) != (dest.kind == A840Memory::Dummy)) return false;
        }
        for (unsigned i = blocks_.metadata; i < blocks_.count; ++i) {
            const auto &b = blocks_.block[i];
            if (!plan.resolve(b.addr, b.size, dest)) return false;
        }
        state_ = State::Checked;
        return true;
    }

    bool load(const uint8_t *image, size_t length, Span cache, Span dummy, const Bus &bus,
              uint32_t pageBytes, uint64_t log, uint64_t hfi) {
        if (!inspect(image, length, pageBytes, log, hfi)) return false;
        state_ = State::Layout;
        Adapter a{bus, cache, dummy, layout_};
        const auto &plan = a.plan;
        if (!bus.read || !bus.write || !bus.barrier ||
            !cache.cpu || !dummy.cpu || cache.capacity < plan.icache.bytes || dummy.capacity < plan.dummy.bytes ||
            overlap(cache.cpu, plan.icache.bytes, dummy.cpu, plan.dummy.bytes) ||
            overlap(cache.cpu, plan.icache.bytes, image, length) || overlap(dummy.cpu, plan.dummy.bytes, image, length))
            return false;
        // y38 a6xx_gmu.c:961-985. Cold boot only, with ordered CX writes.
        // No RPMh wake request is needed on first boot (no prior sleep).
        state_ = State::Veto;
        A840Windows::Address next{}, current{};
        if (!A840Windows::gmu(A8XX_GMUCX_CX_FALNEXT_INTF, next) ||
            !A840Windows::gmu(A8XX_GMUCX_CX_FAL_INTF, current) ||
            !bus.write(bus.context, next, A830_GMU_CX_FAL_VETO) ||
            !bus.write(bus.context, current, A830_GMU_CX_FAL_VETO)) return false;
        state_ = State::Load;
        A830GmuIo io{&a, Adapter::read, Adapter::write, nullptr};
        if (A830GmuFirmware::loadInto(blocks_, io, &a, Adapter::resolve, A830GmuLoadAll) ||
            !bus.barrier(bus.context)) return false;
        state_ = State::Verify;
        uint32_t stub[4]{};
        if (A830GmuFirmware::checkItcm(blocks_, io, stub) ||
            !a.verify(A8XX_GMU_DTCM_CORE_FW_VERSION, blocks_.core) ||
            !a.verify(A8XX_GMU_DTCM_PWR_FW_VERSION, blocks_.pwr) ||
            !a.verify(A8XX_GMU_DTCM_HFI_VERSION, blocks_.hfi)) return false;
        state_ = State::Ready;
        return true;
    }

private:
    friend class A840ColdBoot;
    static bool overlap(const uint8_t *a, size_t na, const uint8_t *b, size_t nb) {
        const uintptr_t x = reinterpret_cast<uintptr_t>(a), y = reinterpret_cast<uintptr_t>(b);
        return x < y ? y - x < na : x - y < nb;
    }
    struct Adapter {
        Bus bus;
        Span cache, dummy;
        A840Memory::Plan plan;
        // Convert the shared loader's window offset back to GPU dwords.
        // Recheck the target against the baldur bank whitelist on every word.
        static bool tcm(unsigned win, uint32_t offset, A840Windows::Address &addr) {
            return win == A830GmuWindowGmu && !(offset & 3) &&
                A840Windows::gmu(offset / 4 + A830_GMU_WIN_DELTA / 4, addr) &&
                (addr.kind == A840Windows::Itcm || addr.kind == A840Windows::Dtcm);
        }
        static int read(void *c, unsigned win, uint32_t offset, uint32_t *word) {
            const auto &b = static_cast<Adapter *>(c)->bus;
            A840Windows::Address addr{};
            return tcm(win, offset, addr) && b.read(b.context, addr, *word) ? 0 : 1;
        }
        static int write(void *c, unsigned win, uint32_t offset, uint32_t word) {
            const auto &b = static_cast<Adapter *>(c)->bus;
            A840Windows::Address addr{};
            return tcm(win, offset, addr) && b.write(b.context, addr, word) ? 0 : 1;
        }
        static void *resolve(void *c, uint32_t addr, uint32_t bytes) {
            auto &a = *static_cast<Adapter *>(c);
            A840Memory::Destination d{};
            if (!a.plan.resolve(addr, bytes, d)) return nullptr;
            if (d.kind == A840Memory::Icache) return a.cache.cpu + d.offset;
            if (d.kind == A840Memory::Dummy) return a.dummy.cpu + d.offset;
            return nullptr;
        }
        bool verify(uint32_t dw, uint32_t expected) {
            A840Windows::Address addr{};
            uint32_t word;
            return A840Windows::gmu(dw, addr) && addr.kind == A840Windows::Dtcm &&
                   bus.read(bus.context, addr, word) && word == expected;
        }
    };
    A830GmuBlocks blocks_{};
    A840Memory::Plan layout_{};
    State state_ = State::Idle;
};
