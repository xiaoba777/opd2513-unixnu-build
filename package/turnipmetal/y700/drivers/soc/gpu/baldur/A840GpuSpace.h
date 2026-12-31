// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840CpPages.h"
#include "../Sm8750Gpu/adreno830/NativeAdrenoGpuContext.h"

// Y700.md next step 4, P2: A840CpStart's pages in upstream's GPU address
// space. Upstream's
// NativeAdrenoGpuContext brings CB0 up through A840Translation's programmer
// (its 512 GiB space, the page of zeros at address 0, the TTBR1 guard page) and owns the SQE,
// ring, memptrs, pwrup and scratch buffers at A840CpPages' addresses and
// sizes (the static_asserts in A840GpuSpace.cpp) and rights (kPermissions,
// NativeAdrenoGpuContext.cpp, against A840CpPages::rights). The SQE
// goes into its buffer as upstream stages it (A830Cp::stageMicrocode).
// The four test pages are each
// their own write-combined page that the space maps as a kernel
// buffer (non-cacheable and outer shareable, as
// upstream's buffers) at the same address with the
// same rights. The AQE buffer stays as allocated:
// nothing here starts LPAC (A840CpPages.h). Nothing is unmapped or freed:
// the context has no teardown, and CB0 can still reach every page.
class A840GpuSpace final {
public:
    enum class Step : uint8_t { None, Refused, Context, Sqe, Buffers, Pages, Map, Done };
    struct Report {
        Step step;
        IOReturn rc;
        NativeAdrenoGmuContextReport context;  // bringUp's (step and status, the program report)
        uint32_t ranges;                       // the space's, once the test pages are mapped
    };
    static constexpr unsigned first = A840CpPages::Ib, extra = A840CpPages::Count - first;

    A840GpuSpace() = default;
    A840GpuSpace(const A840GpuSpace &) = delete;
    A840GpuSpace &operator=(const A840GpuSpace &) = delete;

    NativeAdrenoGpuContext &gpu() { return gpu_; }
    // Once. config.programmer is A840Translation::gpuProgrammer().
    // sqe is the verified stock SQE file (A840Firmware's manifest).
    // The SQE's size is set here; whether there is a second ring is the caller's (record_bytes, A840CpPages.h).
    IOReturn build(NativeAdrenoGpuContextConfig config, const uint8_t *sqe, size_t length);
    // Every page once build() reached Done, else none.
    A840CpPages::Pages pages() const { return pages_; }
    const Report &report() const { return report_; }

private:
    IOReturn stop(Step step, IOReturn rc) {
        report_.step = step;
        report_.rc = rc;
        return rc;
    }
    NativeAdrenoGpuContext gpu_;
    GpuMemory test_[extra];
    GpuRange ranges_[extra];
    A840CpPages::Pages pages_{};
    Report report_{};
    bool used_ = false;
};
