#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Keep the Y700 legacy-SMMU and optional old-GPU hooks explicit."""
import runpy
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PROBE = ROOT / "package/IcelandLegacyDisplayProbe.cpp"
COMPAT = ROOT / "package/build-iceland-y700-compat.py"
COMPAT_SOURCE = ROOT / "package/turnipmetal/opd/compat/IcelandLegacyGpuCompat.cpp"
THERMAL_LEVEL = ROOT / "package/power/IcelandThermalLevel.cpp"
BATTERY_PROBE = ROOT / "package/power/IcelandBatteryProbe.cpp"


def main() -> int:
    probe = PROBE.read_text(encoding="utf-8")
    declaration = (
        "extern \"C\" void iceland_adreno840_irq_diag(uint32_t out[6]) "
        "__attribute__((weak_import));")
    assert declaration in probe, "old GPU IRQ diagnostics must stay optional in the Y700 build"
    assert "if (&iceland_adreno840_irq_diag) iceland_adreno840_irq_diag(girq);" in probe, (
        "the old GPU IRQ diagnostics call must be guarded")

    compat = runpy.run_path(str(COMPAT))
    assert compat["SOURCES"] == (
        "ArmSmmu4KContext.c", "ArmSmmu4KProgram.c", "ArmSmmu4KLive.c")
    renames = compat["RENAMES"]
    assert renames == {
        "ArmSmmu4KEncodeContext": "ArmSmmu4KLegacyEncodeContext",
        "ArmSmmu4KSyncContextTlb": "ArmSmmu4KLegacySyncContextTlb",
        "ArmSmmu4KSyncContextTlbPages": "ArmSmmu4KLegacySyncContextTlbPages",
    }
    required = set(compat["REQUIRED_EXPORTS"])
    assert required == {
        "_ArmSmmu4KDisableOwnedContext",
        "_ArmSmmu4KLiveAudit",
        "_ArmSmmu4KLiveMapContextBatchExclusive",
        "_ArmSmmu4KLivePrepare",
        "_ArmSmmu4KLiveUpdateContextBatch",
        "_ArmSmmu4KProgramDisabledContext",
        "_ArmSmmu4KValidateContextReadback",
        "_ArmSmmu4KLegacyEncodeContext",
        "_ArmSmmu4KLegacySyncContextTlb",
        "_ArmSmmu4KLegacySyncContextTlbPages",
    } | set(compat["LEGACY_GPU_HOOKS"])
    assert len(compat["LEGACY_GPU_HOOKS"]) == 17
    assert set(compat["FORBIDDEN_EXPORTS"]) == {
        "_ArmSmmu4KEncodeContext", "_ArmSmmu4KSyncContextTlb",
        "_ArmSmmu4KSyncContextTlbPages"}
    assert not (set(compat["FORBIDDEN_EXPORTS"]) & required)
    source = COMPAT_SOURCE.read_text(encoding="utf-8")
    for name in compat["LEGACY_GPU_HOOKS"]:
        assert name.lstrip("_") in source, f"{name} is missing from the legacy GPU compatibility source"

    # The Y700 GPU TSENS bridge: tsens5@0x0c22e000, gpuss-0..gpuss-10 at
    # indices 0..10 (live.dts), signed 12-bit deci-C with VALID bit 21.
    assert "<IOKit/IODeviceMemory.h>" in source
    assert "<IOKit/IOMemoryDescriptor.h>" in source
    assert "kGpuTsensBase = 0x0c22e000ULL" in source
    assert "kGpuTsensSensors = 11u" in source
    assert "kTsensStatusOffset = 0xa0u" in source
    assert "kTsensValidBit = 1u << 21" in source
    assert "kTsensTempMask = 0xfffu" in source
    assert "kTsensTempSign = 0x800u" in source
    assert "0x0c22a000" not in source, "GPU temperature must not use the CPU tsens1 block"
    assert "static_assert(tsensTenths(0x1c2u) == 450" in source
    assert "static_assert(tsensTenths(0xf9cu) == -100" in source
    assert "out[3] = static_cast<uint32_t>(gpuDeci);" in source
    assert "void baldur_gpu_heat(int32_t milliC, uint64_t ms, bool warm);" in source
    assert "int32_t iceland_battery_temp_deci(void);" in source
    assert "baldur_gpu_heat(deci * 100, nowMs, warm);" in source
    assert "kGpuHeatPeriodMs = 1000ULL" in source
    assert "kBatteryLimitDeci = 420" in source
    assert "kBatteryClearDeci = 400" in source

    thermal = THERMAL_LEVEL.read_text(encoding="utf-8")
    assert "const int32_t gt = static_cast<int32_t>(gpuOut[3]);" in thermal
    assert "if (gt > 0 && gt < 1500) dieDeci[2] = gt;" in thermal
    battery = BATTERY_PROBE.read_text(encoding="utf-8")
    assert 'putI32("GpuTempDeciC", (int32_t)gt[3]);' in battery

    print("Y700 legacy SMMU compatibility contract passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
