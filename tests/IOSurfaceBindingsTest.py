#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the pinned vanilla 26C5035r IOSurface adapters used by TurnipMetal."""
import json
import sys
from pathlib import Path


EXPECTED = {
    "__ZN13IOSurfaceRoot13lookupSurfaceEjP4task": (
        0xFFFFFE000AEF3E80, 0xFFFFFFF00AEF3E80),
    "__ZN13IOSurfaceRoot28copyPortNameForSurfaceInTaskEP4taskP9IOSurfacePj": (
        0xFFFFFE000AEF40B4, 0xFFFFFFF00AEF40B4),
    "__ZN20IOSurfaceDeviceCache10setCurrentEv": (
        0xFFFFFE000AEEE298, 0xFFFFFFF00AEEE298),
    "__ZN20IOSurfaceDeviceCache14setControlFuncEPvPFvS0_PS_jyyE": (
        0xFFFFFE000AEEE280, 0xFFFFFFF00AEEE280),
    "__ZN20IOSurfaceDeviceCache20processorDataUpdatedEb": (
        0xFFFFFE000AEEE2CC, 0xFFFFFFF00AEEE2CC),
    "__ZN20IOSurfaceSharedEvent14notifyListenerEP28IOSurfaceSharedEventListeneryyP8OSObjectPFvS3_PS_yyE": (
        0xFFFFFE000AED7D2C, 0xFFFFFFF00AED7D2C),
    "__ZN20IOSurfaceSharedEvent14retainFromTaskEP4taskj": (
        0xFFFFFE000AED74A8, 0xFFFFFFF00AED74A8),
    "__ZN20IOSurfaceSharedEvent15signalCompletedEy": (
        0xFFFFFE000AED67C8, 0xFFFFFFF00AED67C8),
    "__ZN28IOSurfaceSharedEventListener8listenerE22thread_call_priority_t": (
        0xFFFFFE000AED5354, 0xFFFFFFF00AED5354),
    "__ZN9IOSurface25deviceCacheForAcceleratorEPvjj": (
        0xFFFFFE000AEDFF28, 0xFFFFFFF00AEDFF28),
    "__ZNK20IOSurfaceSharedEvent17getCompletedValueEv": (
        0xFFFFFE000AED7584, 0xFFFFFFF00AED7584),
    "__ZNK9IOSurface12getAllocSizeEv": (
        0xFFFFFE000AEDF3D8, 0xFFFFFFF00AEDF3D8),
    "__ZNK9IOSurface14getAllocOffsetEv": (
        0xFFFFFE000AEE27BC, 0xFFFFFFF00AEE27BC),
    "__ZNK9IOSurface19getMemoryDescriptorEv": (
        0xFFFFFE000AEE2648, 0xFFFFFFF00AEE2648),
}


def main() -> int:
    root = Path(__file__).resolve().parents[1]
    bindings = json.loads(
        (root / "package/turnipmetal/opd/iosurface-bindings-26C5035r.json").read_text())
    display = json.loads((root / "package/legacy-display-26C5035r.json").read_text())

    assert bindings["schema_version"] == 1
    assert bindings["kernelcache_sha256"] == display["kernelcache_sha256"]
    assert bindings["collection_slide"] == display["collection_slide"]
    active = bindings["bindings"]
    assert set(active) == set(EXPECTED), "IOSurface binding symbol set drifted"
    slide = int(bindings["collection_slide"], 16)
    for symbol, (original, final) in EXPECTED.items():
        address = int(active[symbol], 16)
        assert address == original, f"{symbol}: original address drifted"
        assert address + slide == final, f"{symbol}: final address drifted"
        assert address % 4 == 0 and final % 4 == 0

    print("IOSurface fixed-address binding pin check passed (14 symbols, 26C5035r)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
