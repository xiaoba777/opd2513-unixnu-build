#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Linux host tests for the vendored TurnipMetal kernel core. This mirrors the
# upstream tests/host-tests.toml "kernel" and "page-tables" recipes: the fake
# GPU model, sparse memory, and the ArmSmmu4K paged-table boundaries. Run it
# on Linux; the test model's page accounting is not reliable on macOS hosts.
set -euo pipefail
cd "$(dirname "$0")/.."

tempdir="$(mktemp -d "${TMPDIR:-/tmp}/turnipmetal-kernel.XXXXXXXX")"
cleanup() {
    rm -rf "$tempdir"
}
trap cleanup EXIT

mkdir -p "$tempdir/host/IOKit" "$tempdir/host/libkern/c++" "$tempdir/obj"
for header in IOKit/IOTypes.h IOKit/IOReturn.h IOKit/IOLib.h IOKit/IOBufferMemoryDescriptor.h libkern/c++/OSObject.h; do
    printf '#include "GpuHost.h"\n' > "$tempdir/host/$header"
done

flags=(
    -O1 -DGPU_HOST_TEST
    -Wall -Wextra -Werror
    -fsanitize=address,undefined -fno-sanitize-recover=all
    -isystem "$tempdir/host"
    -Iopd -Itests/kernel/fake -Itests/kernel -Ikernel -Ikernel/ArmSmmu4K -I.
)

# This ring test uses no host page accounting and can also run alone on macOS.
gpu_source=y700/drivers/soc/gpu/Sm8750Gpu
"${CXX:-c++}" -std=c++23 "${flags[@]}" -c tests/kernel/HostSched.cpp -o "$tempdir/obj/HostSched.o"
"${CC:-cc}" -std=c11 "${flags[@]}" -c "$gpu_source/kits/AdrenoPM4/AdrenoPM4.c" -o "$tempdir/pm4.o"
"${CXX:-c++}" -std=c++23 "${flags[@]}" -I"$gpu_source/adreno830" -I"$gpu_source/kits/AdrenoPM4" \
    tests/kernel/y700-single-ring.cpp "$gpu_source/adreno830/A830Rings.cpp" \
    "$gpu_source/adreno830/NativeAdrenoRing.cpp" "$tempdir/pm4.o" "$tempdir/obj/HostSched.o" \
    -pthread -o "$tempdir/y700-single-ring"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/y700-single-ring"
echo "ok   y700-single-ring"
if [[ ${1:-} == --single-ring ]]; then exit 0; fi

for source in kernel/ArmSmmu4K/*.c; do
    "${CC:-cc}" -std=c11 "${flags[@]}" -c "$source" -o "$tempdir/obj/$(basename "$source" .c).o"
done
for source in kernel/Gpu{Device,Memory,Residency,Scheduler,Space,SurfaceCache}.cpp; do
    "${CXX:-c++}" -std=c++23 "${flags[@]}" -c "$source" -o "$tempdir/obj/$(basename "$source" .cpp).o"
done
# The display provider links only into the test that supplies the GpuStarted() stub.
"${CXX:-c++}" -std=c++23 "${flags[@]}" -c opd/TurnipMetalDisplayProvider.cpp -o "$tempdir/provider.o"
"${CXX:-c++}" -std=c++23 "${flags[@]}" -c opd/A840GpuAdapter.cpp -o "$tempdir/a840.o"
"${CXX:-c++}" -std=c++23 "${flags[@]}" -c opd/A840GpuRing.cpp -o "$tempdir/ring.o"
"${CXX:-c++}" -std=c++23 "${flags[@]}" -c opd/A840GpuSmmu.cpp -o "$tempdir/smmu.o"
"${CXX:-c++}" -std=c++23 "${flags[@]}" -c opd/A840GpuHangMonitor.cpp -o "$tempdir/watch.o"
"${CXX:-c++}" -std=c++23 "${flags[@]}" -c opd/A840TurnipGpuContext.cpp -o "$tempdir/context.o"

for test in gpu-device sparse-memory surface-snapshot; do
    "${CXX:-c++}" -std=c++23 "${flags[@]}" "tests/kernel/$test.cpp" "$tempdir/obj/"*.o \
        -pthread -o "$tempdir/$test"
    ASAN_OPTIONS=detect_leaks=0 "$tempdir/$test"
    echo "ok   $test"
done
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/display-provider.cpp "$tempdir/obj/"*.o "$tempdir/provider.o" \
    -pthread -o "$tempdir/display-provider"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/display-provider"
echo "ok   display-provider"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-adapter.cpp "$tempdir/a840.o" \
    -pthread -o "$tempdir/a840-adapter"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-adapter"
echo "ok   a840-adapter"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-scheduler.cpp \
    "$tempdir/obj/GpuScheduler.o" "$tempdir/obj/HostSched.o" "$tempdir/a840.o" \
    -pthread -o "$tempdir/a840-scheduler"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-scheduler"
echo "ok   a840-scheduler"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-hangcheck.cpp -o "$tempdir/a840-hangcheck"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-hangcheck"
echo "ok   a840-hangcheck"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-recover.cpp -o "$tempdir/a840-recover"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-recover"
echo "ok   a840-recover"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-space.cpp "$tempdir/obj/"*.o \
    "$tempdir/a840.o" -pthread -o "$tempdir/a840-space"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-space"
echo "ok   a840-space"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-ring.cpp "$tempdir/ring.o" \
    "$tempdir/a840.o" -pthread -o "$tempdir/a840-ring"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-ring"
echo "ok   a840-ring"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-device.cpp "$tempdir/obj/"*.o \
    "$tempdir/a840.o" "$tempdir/ring.o" "$tempdir/smmu.o" -pthread -o "$tempdir/a840-device"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-device"
echo "ok   a840-device"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-smmu.cpp "$tempdir/smmu.o" \
    -pthread -o "$tempdir/a840-smmu"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-smmu"
echo "ok   a840-smmu"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-watch.cpp "$tempdir/watch.o" \
    -pthread -o "$tempdir/a840-watch"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-watch"
echo "ok   a840-watch"
"${CXX:-c++}" -std=c++23 "${flags[@]}" tests/kernel/a840-context.cpp "$tempdir/obj/"*.o \
    "$tempdir/context.o" "$tempdir/a840.o" -pthread -o "$tempdir/a840-context"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/a840-context"
echo "ok   a840-context"

# OPD-generated board/RSCC/profile checks for the imported Y700 A840 stack.
"${CXX:-c++}" -std=c++23 "${flags[@]}" \
    -Iy700/drivers/soc/gpu/baldur -Iy700/drivers/soc/gpu \
    -Iy700/drivers/soc/gpu/Sm8750Gpu -Iy700/drivers/soc/gpu/Sm8750Gpu/adreno830 \
    -Iy700/drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750 \
    -Iy700/drivers/soc/gpu/Sm8750Gpu/board -Iy700/drivers/common/include \
    -Iy700/drivers/common/rpmh -Iy700/drivers/common/scm -Iopd/y700 \
    tests/kernel/y700-board.cpp -o "$tempdir/y700-board"
ASAN_OPTIONS=detect_leaks=0 "$tempdir/y700-board"
echo "ok   y700-board"

"${CC:-cc}" -std=c11 -O1 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Ikernel/ArmSmmu4K tests/kernel/paged-boundaries.c kernel/ArmSmmu4K/ArmSmmu4KPaged.c \
    -o "$tempdir/page-tables"
"$tempdir/page-tables"
echo "ok   page-tables"
echo "TurnipMetal kernel host tests passed"
