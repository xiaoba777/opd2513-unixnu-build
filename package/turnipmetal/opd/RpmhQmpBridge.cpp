// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// OPD compatibility symbols for the imported Y700 A840 GPU stack.  The live
// GPU path uses its own A840Rsc and the shared DRV-2 owner word; the retained
// Sm8750Rpmh transport helper still needs an sm8750_rpmh_write_batch symbol.
// This active-only adapter is built on OPD's existing qcom_rpmh generator and
// uses APPS RSC TCS 2, which OPD's WCN (TCS 0) and ADSP (TCS 1) do not use.
// OPD's WCN/ADSP and this adapter clear CMD_WAIT_FOR_CMPL after each active
// transaction so A840Rsc's idle probe sees a clean TCS block.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <mach/kern_return.h>
#include <stdint.h>

#include "IcelandQcomOwner.h"
#include "y700/BaldurGpuBoard.h"

struct sm8750_rpmh_cmd {
    uint32_t addr, data, wait;
};

/* ABI of OPD package's QcomRpmh.h (compiled into the 4K kernel). */
struct QcomRscLayout {
    uint32_t tcs_stride, cmd_stride, irq_status, irq_clear, wait_for_cmpl, control, status,
        cmd_enable, cmd_msgid, cmd_addr, cmd_data;
};
struct QcomRpmhWrite {
    uint32_t offset, value;
};

extern "C" unsigned qcom_rpmh_active_request(const QcomRscLayout *l, unsigned tcs,
                                             const uint32_t *addresses, const uint32_t *values,
                                             unsigned count, QcomRpmhWrite *writes,
                                             unsigned capacity);
extern "C" unsigned qcom_rpmh_finish(const QcomRscLayout *l, unsigned tcs,
                                     QcomRpmhWrite *writes, unsigned capacity);

extern "C" volatile uint32_t sm8750_qmp_owner = 0;
extern "C" volatile uint32_t sm8750_rpmh_drv2_owner = 0;

namespace {

constexpr uint32_t kBridgeTcs = 2u;
constexpr unsigned kOwnerWaitMs = 2000u;

void memoryBarrier()
{
    __asm__ volatile("dsb sy" ::: "memory");
}

bool layoutFor(uint32_t drvId, QcomRscLayout &layout)
{
    const uint32_t major = (drvId >> 16) & 0xffu;
    const uint32_t minor = (drvId >> 8) & 0xffu;
    if (major >= 3u) {
        layout = QcomRscLayout{672u, 24u, 0x04u, 0x08u, 0x20u, 0x24u, 0x28u, 0x2cu, 0x34u, 0x38u,
                               0x3cu};
        return true;
    }
    if (major == 2u && minor >= 7u) {
        layout = QcomRscLayout{672u, 20u, 0x04u, 0x08u, 0x10u, 0x14u, 0x18u, 0x1cu, 0x30u, 0x34u,
                               0x38u};
        return true;
    }
    return false;
}

class RscMapping final {
public:
    IOMemoryMap *map = nullptr;
    volatile uint32_t *words = nullptr;

    RscMapping()
    {
        IODeviceMemory *memory = IODeviceMemory::withRange(BaldurGpuBoard::appsRscBase,
                                                           BaldurGpuBoard::appsRscBytes);
        if (memory != nullptr) {
            map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
            memory->release();
        }
        if (map != nullptr) {
            words = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        }
    }

    ~RscMapping()
    {
        if (map != nullptr) {
            map->release();
        }
    }

    explicit operator bool() const
    {
        return words != nullptr;
    }
};

class OwnerGuard final {
    bool held_ = false;

public:
    OwnerGuard()
    {
        for (unsigned attempt = 0; attempt < kOwnerWaitMs; ++attempt) {
            if (iceland_owner_try(&sm8750_rpmh_drv2_owner, IcelandRpmhOwnerTagBridge)) {
                held_ = true;
                return;
            }
            IOSleep(1);
        }
    }

    ~OwnerGuard()
    {
        if (held_) {
            (void)iceland_owner_give(&sm8750_rpmh_drv2_owner, IcelandRpmhOwnerTagBridge);
        }
    }

    explicit operator bool() const
    {
        return held_;
    }
};

}

/* The retained Sm8750Rpmh helper calls state 0 only.  The Y700 sleep/wake
 * cache is not part of this adapter; reject other states rather than pretend. */
extern "C" int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds,
                                       uint32_t count)
{
    if (cmds == nullptr || count == 0u) {
        return KERN_INVALID_ARGUMENT;
    }
    if (state != 0u) {
        return KERN_NOT_SUPPORTED;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (cmds[i].addr == 0u || (cmds[i].addr & 3u) != 0u) {
            return KERN_INVALID_ARGUMENT;
        }
    }

    RscMapping mapping;
    if (!mapping) {
        return KERN_FAILURE;
    }
    OwnerGuard owner;
    if (!owner) {
        return KERN_OPERATION_TIMED_OUT;
    }

    QcomRscLayout layout{};
    if (!layoutFor(mapping.words[0], layout)) {
        return KERN_NOT_SUPPORTED;
    }

    const uint32_t tcsBase = BaldurGpuBoard::appsTcsOffset;
    const uint32_t tcsBit = 1u << kBridgeTcs;
    mapping.words[tcsBase / 4u] = mapping.words[tcsBase / 4u] | tcsBit;
    memoryBarrier();

    for (uint32_t offset = 0; offset < count;) {
        const uint32_t chunk = (count - offset > 4u) ? 4u : (count - offset);
        uint32_t addresses[4] = {};
        uint32_t values[4] = {};
        for (uint32_t i = 0; i < chunk; ++i) {
            addresses[i] = cmds[offset + i].addr;
            values[i] = cmds[offset + i].data;
        }

        QcomRpmhWrite writes[32] = {};
        const unsigned n = qcom_rpmh_active_request(&layout, kBridgeTcs, addresses, values, chunk,
                                                    writes, 32u);
        if (n == 0u) {
            return KERN_FAILURE;
        }
        for (unsigned i = 0; i < n; ++i) {
            mapping.words[(tcsBase + writes[i].offset) / 4u] = writes[i].value;
        }
        memoryBarrier();

        bool done = false;
        for (unsigned poll = 0; poll < 2000u; ++poll) {
            if ((mapping.words[(tcsBase + layout.irq_status) / 4u] & tcsBit) != 0u) {
                done = true;
                break;
            }
            IODelay(50);
        }

        const unsigned m = qcom_rpmh_finish(&layout, kBridgeTcs, writes, 32u);
        for (unsigned i = 0; i < m; ++i) {
            mapping.words[(tcsBase + writes[i].offset) / 4u] = writes[i].value;
        }
        mapping.words[(tcsBase + layout.tcs_stride * kBridgeTcs + layout.wait_for_cmpl) / 4u] = 0u;
        memoryBarrier();

        if (!done) {
            return KERN_OPERATION_TIMED_OUT;
        }
        offset += chunk;
    }
    return KERN_SUCCESS;
}
