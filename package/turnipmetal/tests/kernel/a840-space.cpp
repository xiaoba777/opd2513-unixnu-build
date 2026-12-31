/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3e: the A840 39-bit/512 GiB GpuSpace and device configuration with real
 * page-table preparation and host walker/ring fakes (no MMIO). */
#include "A840GpuAdapter.h"
#include "GpuRig.h"

namespace {

using namespace a840;

void spaceAndConfig()
{
    const GpuSpaceConfig spaceConfig = A840GpuAdapter::spaceConfig();
    CHECK(spaceConfig.input_bits == 39u && spaceConfig.output_bits == kOutputBits);
    CHECK(spaceConfig.bytes == kApertureBytes && spaceConfig.bytes == (uint64_t(1) << 39));
    CHECK(spaceConfig.pool_start == kPoolStart && spaceConfig.pool_start == 0x20000000ull);
    CHECK(spaceConfig.pool_end == kPoolEnd && spaceConfig.pool_end == spaceConfig.bytes);

    GpuSpace space;
    uint64_t root = 0;
    CHECK(space.prepare(spaceConfig, &root) == kIOReturnSuccess);
    CHECK(root != 0 && root % GpuPageSize == 0);
    CHECK(space.tableBytes() >= GpuPageSize);
    GpuRange first{};
    CHECK(space.reserve(&first, GpuPageSize) == kIOReturnSuccess);
    CHECK(first.iova == kPoolStart && first.bytes == GpuPageSize);
    GpuRange refused{};
    CHECK(space.reserve(&refused, GpuPageSize, spaceConfig.bytes) == kIOReturnNoResources);

    const GpuInfo info = MakeGpuInfo(uint64_t(12) << 30);
    A840GpuOps ops{};
    A840GpuAdapter wrong(ops, root + GpuPageSize, info);
    CHECK(wrong.attachSpace(space) == kIOReturnBadArgument);
    A840GpuAdapter adapter(ops, root, info);
    CHECK(adapter.walker().walker().root == root);
    CHECK(adapter.attachSpace(space) == kIOReturnSuccess);

    GpuServices services{};
    GpuDeviceConfig device = adapter.deviceConfig(space, services);
    CHECK(device.rings == &adapter.rings());
    CHECK(device.space == &space);
    CHECK(device.power.context == &adapter.power());
    CHECK(device.power.acquire(device.power.context) == kIOReturnUnsupported);
    device.power.release(device.power.context);
    CHECK(!device.power.awake(device.power.context));
    device.power.log("a840 space test");
    CHECK(device.services.page_done == nullptr && device.services.map == nullptr);
    CHECK(device.info.chip_id == info.chip_id && device.info.budget_bytes == info.budget_bytes);
    CHECK(device.info.gmem_base == info.gmem_base && device.info.gmem_bytes == info.gmem_bytes);
    CHECK(device.output_bits == kOutputBits);
    CHECK(device.render_reserve == kRenderReserveBytes);
}

} // namespace

int main()
{
    spaceAndConfig();
    if (!failures) std::puts("a840 space: ok");
    return failures != 0;
}
