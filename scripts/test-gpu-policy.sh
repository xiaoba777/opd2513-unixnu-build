#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")/.."
tempdir="$(mktemp -d "${TMPDIR:-/tmp}/opd2513-policy.XXXXXXXX")"
trap 'rm -f "$tempdir/CpuPolicyTest" "$tempdir/GpuPolicyTest" "$tempdir/OskPolicyTest" "$tempdir/PadMonitor"; rmdir "$tempdir"' EXIT

for suite in CpuPolicyTest GpuPolicyTest OskPolicyTest; do
    "${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pedantic -fno-exceptions -fno-rtti \
        "tests/$suite.cpp" -o "$tempdir/$suite"
    "$tempdir/$suite"
done

python3 tests/RuntimeStageTest.py

if [[ "$(uname -s)" == Darwin ]]; then
    xcrun clang -arch arm64 -mmacosx-version-min=15.0 -Os -fobjc-arc \
        -Werror=format tools/PadMonitor/main.m -Itools/PadAudio \
        -framework Cocoa -framework IOKit -framework CoreGraphics -framework CoreAudio \
        -framework QuartzCore -o "$tempdir/PadMonitor"
    echo 'PadMonitor arm64 build passed'
fi
