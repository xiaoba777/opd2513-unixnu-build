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

    print("Y700 legacy SMMU compatibility contract passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
