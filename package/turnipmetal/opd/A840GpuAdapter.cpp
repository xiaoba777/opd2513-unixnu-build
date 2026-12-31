// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840GpuAdapter.h"

namespace a840 {

namespace {
void noLog(const char *) {}
}

A840GpuRings::A840GpuRings(const A840RingOps &ops) : ops_(ops) {}

IOReturn A840GpuRings::submit(unsigned ring, uint32_t context, const GpuIb *ibs, unsigned count, uint32_t *seq)
{
    if (seq) *seq = 0;
    if (!ops_.submit) return kIOReturnUnsupported;
    return ops_.submit(ops_.context, ring, context, ibs, count, seq);
}

uint32_t A840GpuRings::completed(unsigned ring) const
{
    return ops_.completed ? ops_.completed(ops_.context, ring) : 0;
}

void A840GpuRings::look()
{
    if (ops_.look) ops_.look(ops_.context);
}

unsigned A840GpuRings::current() const
{
    return ops_.current ? ops_.current(ops_.context) : 0u;
}

void A840GpuRings::enter(unsigned ring, uint64_t used)
{
    if (ops_.enter) ops_.enter(ops_.context, ring, used);
}

uint64_t A840GpuRings::used(unsigned ring) const
{
    return ops_.used ? ops_.used(ops_.context, ring) : 0;
}

void A840GpuRings::stop()
{
    if (ops_.stop) ops_.stop(ops_.context);
}

GpuTimes &A840GpuRings::switches()
{
    return times_;
}

A840GpuWalker::A840GpuWalker(const A840WalkerOps &ops, uint64_t root) : ops_(ops)
{
    walker_.context = this;
    walker_.root = root;
    walker_.flush = &A840GpuWalker::flush;
    walker_.still = &A840GpuWalker::still;
    walker_.settle = &A840GpuWalker::settle;
    walker_.fault = &A840GpuWalker::fault;
    walker_.discard = &A840GpuWalker::discard;
}

IOReturn A840GpuWalker::flush(void *self, uint64_t iova, uint64_t bytes)
{
    A840GpuWalker *walker = static_cast<A840GpuWalker *>(self);
    return walker->ops_.flush ? walker->ops_.flush(walker->ops_.context, iova, bytes) : kIOReturnUnsupported;
}

bool A840GpuWalker::still(void *self)
{
    A840GpuWalker *walker = static_cast<A840GpuWalker *>(self);
    return walker->ops_.still ? walker->ops_.still(walker->ops_.context) : false;
}

IOReturn A840GpuWalker::settle(void *self)
{
    A840GpuWalker *walker = static_cast<A840GpuWalker *>(self);
    return walker->ops_.settle ? walker->ops_.settle(walker->ops_.context) : kIOReturnUnsupported;
}

void A840GpuWalker::fault(void *self)
{
    A840GpuWalker *walker = static_cast<A840GpuWalker *>(self);
    if (walker->ops_.fault) walker->ops_.fault(walker->ops_.context);
}

IOReturn A840GpuWalker::discard(void *self, uint64_t physical)
{
    A840GpuWalker *walker = static_cast<A840GpuWalker *>(self);
    return walker->ops_.discard ? walker->ops_.discard(walker->ops_.context, physical) : kIOReturnUnsupported;
}

A840GpuPower::A840GpuPower(const A840PowerOps &ops) : ops_(ops)
{
    power_.context = this;
    power_.acquire = &A840GpuPower::acquire;
    power_.release = &A840GpuPower::release;
    power_.awake = &A840GpuPower::awake;
    power_.placed = &A840GpuPower::placed;
    power_.polled = &A840GpuPower::polled;
    power_.ring_failed = &A840GpuPower::ring_failed;
    power_.log = ops_.log ? ops_.log : &noLog;
}

IOReturn A840GpuPower::acquire(void *self)
{
    A840GpuPower *power = static_cast<A840GpuPower *>(self);
    return power->ops_.acquire ? power->ops_.acquire(power->ops_.context) : kIOReturnUnsupported;
}

void A840GpuPower::release(void *self)
{
    A840GpuPower *power = static_cast<A840GpuPower *>(self);
    if (power->ops_.release) power->ops_.release(power->ops_.context);
}

bool A840GpuPower::awake(void *self)
{
    A840GpuPower *power = static_cast<A840GpuPower *>(self);
    return power->ops_.awake ? power->ops_.awake(power->ops_.context) : false;
}

void A840GpuPower::placed(void *self)
{
    A840GpuPower *power = static_cast<A840GpuPower *>(self);
    if (power->ops_.placed) power->ops_.placed(power->ops_.context);
}

bool A840GpuPower::polled(void *self)
{
    A840GpuPower *power = static_cast<A840GpuPower *>(self);
    return power->ops_.polled ? power->ops_.polled(power->ops_.context) : false;
}

void A840GpuPower::ring_failed(void *self)
{
    A840GpuPower *power = static_cast<A840GpuPower *>(self);
    if (power->ops_.ring_failed) power->ops_.ring_failed(power->ops_.context);
}

A840GpuAdapter::A840GpuAdapter(const A840GpuOps &ops, uint64_t smmuRoot)
    : rings_(ops.rings), walker_(ops.walker, smmuRoot), power_(ops.power)
{
}

} // namespace a840
