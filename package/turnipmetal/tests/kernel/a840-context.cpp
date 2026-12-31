/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3g: the 39-bit A840 GPU kernel context buffers in a real GpuSpace. */
#include "A840GpuAdapter.h"
#include "A840TurnipGpuContext.h"
#include "GpuRig.h"
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using namespace a840;

IOReturn noOpFlush(void *, uint64_t, uint64_t) { return kIOReturnSuccess; }
bool noOpStill(void *) { return true; }
IOReturn noOpSettle(void *) { return kIOReturnSuccess; }
void noOpFault(void *) {}
IOReturn noOpDiscard(void *, uint64_t) { return kIOReturnUnsupported; }

bool preparedSpace(GpuSpace &space, uint64_t &root)
{
    if (space.prepare(A840GpuAdapter::spaceConfig(), &root))
        return false;
    GpuWalker walker{};
    walker.context = nullptr;
    walker.root = root;
    walker.flush = noOpFlush;
    walker.still = noOpStill;
    walker.settle = noOpSettle;
    walker.fault = noOpFault;
    walker.discard = noOpDiscard;
    return !space.attach(walker);
}

void bufferLayout()
{
    const GpuSpaceConfig config = A840GpuAdapter::spaceConfig();
    GpuSpace space;
    uint64_t root = 0;
    CHECK(preparedSpace(space, root));

    std::vector<uint8_t> sqe(257), aqe(129);
    for (size_t i = 0; i < sqe.size(); ++i)
        sqe[i] = uint8_t(i * 3 + 1);
    for (size_t i = 0; i < aqe.size(); ++i)
        aqe[i] = uint8_t(i * 5 + 2);

    A840TurnipGpuContext context;
    CHECK(context.prepare(space, config.output_bits, sqe.data(), sqe.size(), aqe.data(), aqe.size()) ==
          kIOReturnSuccess);
    CHECK(context.ready());
    CHECK(space.rangeCount() == A840TurnipGpuContext::Count);

    const uint64_t iovas[] = {
        A840TurnipGpuContext::SqeIova, A840TurnipGpuContext::AqeIova, A840TurnipGpuContext::RingIova,
        A840TurnipGpuContext::MemptrsIova, A840TurnipGpuContext::PwrupIova, A840TurnipGpuContext::ScratchIova,
    };
    const size_t bytes[] = {
        A840TurnipGpuContext::SqeBytes, A840TurnipGpuContext::AqeBytes, A840TurnipGpuContext::RingBytes,
        A840TurnipGpuContext::MemptrsBytes, A840TurnipGpuContext::PwrupBytes, A840TurnipGpuContext::ScratchBytes,
    };
    for (unsigned i = 0; i < A840TurnipGpuContext::Count; ++i) {
        CHECK(context.iova(i) == iovas[i]);
        CHECK(context.bytes(i) == bytes[i]);
        CHECK(context.physical(i) != 0);
        CHECK(context.cpu(i) != nullptr);
        CHECK(space.readable(A840TurnipGpuContext::KernelOwner, iovas[i], bytes[i]));
        CHECK(!space.readable(1, iovas[i], bytes[i]));
        CHECK(space.ownerAt(iovas[i]) == A840TurnipGpuContext::KernelOwner);
    }
    CHECK(std::memcmp(context.cpu(A840TurnipGpuContext::Sqe), sqe.data(), sqe.size()) == 0);
    CHECK(std::memcmp(context.cpu(A840TurnipGpuContext::Aqe), aqe.data(), aqe.size()) == 0);
    for (unsigned i = A840TurnipGpuContext::Ring; i < A840TurnipGpuContext::Count; ++i) {
        const auto *cpu = static_cast<const uint8_t *>(context.cpu(i));
        CHECK(cpu[0] == 0 && cpu[bytes[i] - 1] == 0);
    }

    // The fixed kernel ranges are below the client pool and must not move its start.
    GpuRange user{};
    CHECK(space.reserve(&user, GpuPageSize) == kIOReturnSuccess);
    CHECK(user.iova == 0x20000000);
    space.release(&user);

    CHECK(context.prepare(space, config.output_bits, sqe.data(), sqe.size(), aqe.data(), aqe.size()) ==
          kIOReturnBusy);

    A840TurnipGpuContext bad;
    CHECK(bad.prepare(space, config.output_bits, sqe.data(), A840TurnipGpuContext::SqeBytes + 1, aqe.data(),
                      aqe.size()) == kIOReturnBadArgument);
    CHECK(bad.prepare(space, config.output_bits, nullptr, 1, aqe.data(), aqe.size()) == kIOReturnBadArgument);
    CHECK(!bad.ready());
    CHECK(space.rangeCount() == A840TurnipGpuContext::Count);

    context.release(space);
    CHECK(!context.ready());
    CHECK(context.iova(A840TurnipGpuContext::Sqe) == 0);
    CHECK(context.bytes(A840TurnipGpuContext::Ring) == 0);
    CHECK(context.cpu(A840TurnipGpuContext::Sqe) == nullptr);
    CHECK(space.rangeCount() == 0);
}

void collisionRollback()
{
    const GpuSpaceConfig config = A840GpuAdapter::spaceConfig();
    GpuSpace space;
    uint64_t root = 0;
    CHECK(preparedSpace(space, root));
    GpuRange blocker{};
    CHECK(space.reserveAt(&blocker, A840TurnipGpuContext::AqeIova, GpuPageSize) == kIOReturnSuccess);

    std::vector<uint8_t> payload(64, 0x5a);
    A840TurnipGpuContext context;
    CHECK(context.prepare(space, config.output_bits, payload.data(), payload.size(), payload.data(), payload.size()) !=
          kIOReturnSuccess);
    CHECK(!context.ready());
    CHECK(space.rangeCount() == 1);
    space.release(&blocker);
    CHECK(space.rangeCount() == 0);
}

} // namespace

int main()
{
    bufferLayout();
    collisionRollback();
    if (!failures)
        std::puts("a840 context: ok");
    return failures != 0;
}
