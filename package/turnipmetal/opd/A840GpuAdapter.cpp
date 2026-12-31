// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840GpuAdapter.h"

namespace a840 {

namespace {
void noLog(const char *) {}
}

A840GpuRings::A840GpuRings(const A840RingOps &ops) : ops_(ops)
{
    ready_ = lock_.init();
}

void A840GpuRings::advanceLocked(uint32_t done) const
{
    while (count_ && passed(done, entries_[head_].sequence)) {
        head_ = (head_ + 1) % QueueCapacity;
        --count_;
    }
}

IOReturn A840GpuRings::submit(unsigned ring, uint32_t context, const GpuIb *ibs, unsigned count, uint32_t *seq)
{
    if (seq) *seq = 0;
    if (!ready_) return kIOReturnNoMemory;
    if (ring >= unsigned(::GpuRings::Count)) return kIOReturnBadArgument;
    if (!ops_.submit) return kIOReturnUnsupported;
    {
        GpuHeld held(lock_);
        if (stopped_) return kIOReturnNotReady;
        if (count_ >= QueueCapacity) return kIOReturnBusy;
    }
    uint32_t issued = 0;
    const IOReturn status = ops_.submit(ops_.context, context, ibs, count, &issued);
    if (status) return status;
    {
        GpuHeld held(lock_);
        /* GpuRings::submit allows one submitting thread; concurrent current/completed only remove entries. */
        entries_[tail_] = {issued, ring};
        tail_ = (tail_ + 1) % QueueCapacity;
        ++count_;
    }
    if (seq) *seq = issued;
    return kIOReturnSuccess;
}

uint32_t A840GpuRings::completed(unsigned ring) const
{
    (void)ring;
    if (!ready_ || !ops_.completed) return 0;
    const uint32_t done = ops_.completed(ops_.context);
    GpuHeld held(lock_);
    advanceLocked(done);
    return done;
}

void A840GpuRings::look()
{
    if (ops_.look) ops_.look(ops_.context);
}

unsigned A840GpuRings::current() const
{
    if (!ready_) return 0;
    uint32_t done = 0;
    const bool known = ops_.completed != nullptr;
    if (known) done = ops_.completed(ops_.context);
    GpuHeld held(lock_);
    if (known) advanceLocked(done);
    return count_ ? entries_[head_].lane : unsigned(::GpuRings::Desktop);
}

void A840GpuRings::enter(unsigned ring, uint64_t used)
{
    if (!ready_ || ring >= unsigned(::GpuRings::Count)) return;
    GpuHeld held(lock_);
    used_[ring] = used;
}

uint64_t A840GpuRings::used(unsigned ring) const
{
    if (!ready_ || ring >= unsigned(::GpuRings::Count)) return 0;
    GpuHeld held(lock_);
    return used_[ring];
}

void A840GpuRings::stop()
{
    if (!ready_) return;
    GpuHeld held(lock_);
    stopped_ = true;
}

GpuTimes &A840GpuRings::switches()
{
    return times_;
}

void A840GpuRings::restart()
{
    if (!ready_) return;
    GpuHeld held(lock_);
    head_ = tail_ = count_ = 0;
    for (uint64_t &value : used_) value = 0;
    stopped_ = false;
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

A840GpuAdapter::A840GpuAdapter(const A840GpuOps &ops, uint64_t smmuRoot, const GpuInfo &info)
    : rings_(ops.rings), walker_(ops.walker, smmuRoot), power_(ops.power), info_(info)
{
}

GpuSpaceConfig A840GpuAdapter::spaceConfig()
{
    GpuSpaceConfig config{};
    config.input_bits = kInputBits;
    config.output_bits = kOutputBits;
    config.bytes = kApertureBytes;
    config.pool_start = kPoolStart;
    config.pool_end = kPoolEnd;
    return config;
}

GpuDeviceConfig A840GpuAdapter::deviceConfig(GpuSpace &space, const GpuServices &services)
{
    GpuDeviceConfig config{};
    config.rings = &rings_;
    config.space = &space;
    config.power = power_.power();
    config.services = services;
    config.info = info_;
    config.output_bits = kOutputBits;
    config.render_reserve = kRenderReserveBytes;
    return config;
}

} // namespace a840
