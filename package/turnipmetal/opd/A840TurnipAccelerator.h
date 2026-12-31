// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD C2: the TurnipMetal IOAccelerator service for the A840 KMD. The C++ implementation
// registers an AGXAccelerator class at runtime, over IOGraphicsFamily's IOAccelerator,
// and forwards user clients to GpuNewUserClient(). These declarations are IOKit-free so a
// backend can include them before it owns a GpuDevice.
#pragma once
#include "GpuDevice.h"

namespace a840 {

// Publishes the accelerator and calls GpuStart(device, service, config). Call from thread
// context after the GPU context/SMMU/ring are ready. It waits a bounded time for
// IOGraphicsFamily's IOAccelerator metaclass, then claims the AGXAccelerator class name.
// Idempotent: a successful call returns success for later callers.
IOReturn A840TurnipAcceleratorPublish(GpuDevice *device, const GpuDeviceConfig &config);
bool A840TurnipAcceleratorPublished();

} // namespace a840
