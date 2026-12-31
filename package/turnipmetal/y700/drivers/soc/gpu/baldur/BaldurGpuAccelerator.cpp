// SPDX-License-Identifier: BSD-2-Clause-Patent
// The accelerator Turnip's darwin KMD opens (tu_knl_darwin.cc dw_open_connection:
// IOServiceMatching("AGXAccelerator"), open type 0x4147), as erhai's
// Sm8750Gpu.cpp "the macOS accelerator": an ordinary IOAccelerator of
// IOGraphicsFamily whose personality (BaldurGpu.json) matches the
// NativeAdrenoGpuPublished service level 12's publish registers, so it exists
// only after a publish. Opens go to upstream's AGXDeviceUserClient
// (GpuNewUserClient), which serves the old Turnip's open types too
// (legacy/GpuLegacy.h). The property-read diagnostics of erhai's class are left out.
//
// Which Metal driver the system loads for it is baldur-metal: 1, or no such
// argument, the personality's NativeAdrenoMetal, whose Turnip speaks NativeAdrenoABI.h; 2 upstream's TurnipMetal, which speaks
// gpu_abi.h. Both bundles are in the image or they are not (tools/build); a name without a bundle leaves the desktop without Metal.
// With TurnipMetal macOS's OpenGL and OpenCL draw with it too: their renderer is an application of Metal, and named here (Sm8750Gpu.json).
#include <IOKit/graphics/IOAccelerator.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "GpuUserClient.h"

class AGXAccelerator : public IOAccelerator {
    OSDeclareDefaultStructors(AGXAccelerator)
public:
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAccelerator)

bool AGXAccelerator::start(IOService *provider) {
    if (!IOAccelerator::start(provider)) return false;
    registerService();
    return true;
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                       IOUserClient **handler) {
    return GpuNewUserClient(this, owningTask, securityID, type, properties, handler);
}
