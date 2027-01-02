#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")/.."
tempdir="$(mktemp -d "${TMPDIR:-/tmp}/opd2513-policy.XXXXXXXX")"
cleanup_policy_tests() {
    rm -f "$tempdir/DcvsLoopTest" "$tempdir/dcvs-loop.inc" "$tempdir/HfiTableTest" "$tempdir/IcelandCmdDb.o" "$tempdir/IcelandHfi.o" \
        "$tempdir/CpuPolicyTest" "$tempdir/CpuIdlePolicyTest" "$tempdir/BatteryIdlePolicyTest" \
        "$tempdir/IdleRefreshPolicyTest" "$tempdir/LlccPolicyTest" "$tempdir/WifiWaitPolicyTest" \
        "$tempdir/GpuPolicyTest" "$tempdir/MetalHudPolicyTest" \
        "$tempdir/OskPolicyTest" "$tempdir/TapAutoPolicyTest" "$tempdir/TurnipMetalDisplayTest" "$tempdir/VolumeBacklightCurveTest" \
        "$tempdir/PadMonitor" "$tempdir/PadFpsHud" "$tempdir/PreemptA840Test" "$tempdir/ArmCpuBridgeTest" \
        "$tempdir/CpuIdleBridgeTest" "$tempdir/QcomOwnerLockTest"
    rm -rf "$tempdir/stubs"
    rmdir "$tempdir"
}
trap cleanup_policy_tests EXIT

# These regressions are constexpr, so the checks need no executable.
"${CXX:-c++}" -std=c++17 -fsyntax-only -Wall -Wextra -Werror -pedantic tests/TouchDisplayPolicyTest.cpp

"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pedantic -fno-exceptions -fno-rtti \
    -I tests/stubs tests/ArmCpuBridgeTest.cpp -o "$tempdir/ArmCpuBridgeTest"
"$tempdir/ArmCpuBridgeTest"

"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pedantic -fno-exceptions -fno-rtti \
    tests/CpuIdleBridgeTest.cpp -o "$tempdir/CpuIdleBridgeTest"
"$tempdir/CpuIdleBridgeTest"

"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pedantic -fno-exceptions -fno-rtti \
    tests/QcomOwnerLockTest.cpp -o "$tempdir/QcomOwnerLockTest"
"$tempdir/QcomOwnerLockTest"

python3 tests/IOSurfaceBindingsTest.py
python3 tests/A840ClxHeaderTest.py
python3 tests/Y700CompatContractTest.py
python3 tests/Y700ProfileTest.py
python3 tests/Y700FullImageTest.py
python3 tests/DisplaySampleTest.py
python3 tests/RelaunchTest.py

for suite in CpuPolicyTest CpuIdlePolicyTest BatteryIdlePolicyTest IdleRefreshPolicyTest LlccPolicyTest WifiWaitPolicyTest GpuPolicyTest MetalHudPolicyTest OskPolicyTest TapAutoPolicyTest TurnipMetalDisplayTest VolumeBacklightCurveTest; do
    "${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pedantic -fno-exceptions -fno-rtti \
        "tests/$suite.cpp" -o "$tempdir/$suite"
    "$tempdir/$suite"
done

"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -c package/adreno840/IcelandCmdDb.c -o "$tempdir/IcelandCmdDb.o"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -c package/adreno840/IcelandHfi.c -o "$tempdir/IcelandHfi.o"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pedantic -fno-exceptions -fno-rtti \
    tests/HfiTableTest.cpp "$tempdir/IcelandCmdDb.o" "$tempdir/IcelandHfi.o" -o "$tempdir/HfiTableTest"
"$tempdir/HfiTableTest"

ADRENO740_DIR="${UNIXNU_DIR:-/Users/xiao/Documents/unixnu-opd2513/UniXNUBuild/checkouts/UniXNU}/drivers/Adreno740"
if [[ -f "$ADRENO740_DIR/NativeAdrenoPreempt.h" ]]; then
    mkdir -p "$tempdir/stubs/IOKit"
    cat > "$tempdir/stubs/IOKit/IOTypes.h" <<'STUB'
#pragma once
#include <stdint.h>
using IOReturn = int32_t;
enum { kIOReturnSuccess = 0, kIOReturnIOError = -1, kIOReturnBadArgument = -2, kIOReturnBusy = -3, kIOReturnNotReady = -4 };
STUB
    cat > "$tempdir/stubs/IOKit/IOLib.h" <<'STUB'
#pragma once
STUB
    "${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti \
        -I"$tempdir/stubs" \
        -I"$ADRENO740_DIR" \
        package/adreno840/NativeAdrenoPreempt.cpp tests/PreemptA840Test.cpp -o "$tempdir/PreemptA840Test"
    "$tempdir/PreemptA840Test"
else
    echo "SKIP PreemptA840Test (missing $ADRENO740_DIR/NativeAdrenoPreempt.h)"
fi

python3 tests/RuntimeStageTest.py

if [[ "$(uname -s)" == Darwin ]]; then
    # XNU uses Darwin weak_import symbols. Exercise the real vote loop here.
    gpu=package/adreno840
    sed -n '/^static uint32_t gDcvsLevel,/,/^static void gpuDcvsStart()/{
        /^static void gpuDcvsStart()/!p
    }
    /^extern "C" void iceland_gpu_display_latched(/,/^extern "C" void iceland_gpu_sleep(/{
        /^extern "C" void iceland_gpu_sleep(/!p
    }' "$gpu/IcelandGpuPower.cpp" > "$tempdir/dcvs-loop.inc"
    xcrun clang -O2 -c "$gpu/IcelandHfi.c" -o "$tempdir/IcelandHfi.o"
    xcrun clang++ -std=c++17 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti \
        -I"$gpu" -I"$tempdir" tests/DcvsLoopTest.cpp "$tempdir/IcelandHfi.o" -o "$tempdir/DcvsLoopTest"
    for scenario in light sparse sparse_burst idle heavy touch; do
        "$tempdir/DcvsLoopTest" "$scenario"
    done

    xcrun clang -arch arm64 -mmacosx-version-min=15.0 -Os -fobjc-arc \
        -Werror=format tools/PadMonitor/main.m -Itools/PadAudio \
        -framework Cocoa -framework IOKit -framework CoreGraphics -framework CoreAudio \
        -framework QuartzCore -o "$tempdir/PadMonitor"
    xcrun clang -arch arm64 -mmacosx-version-min=15.0 -Os -fobjc-arc \
        -Werror=format tools/PadFpsHud/main.m -framework Cocoa -framework IOKit \
        -framework QuartzCore -o "$tempdir/PadFpsHud"
    echo 'PadMonitor and PadFpsHud arm64 builds passed'
fi
