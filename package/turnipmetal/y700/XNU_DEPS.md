# Y700 GPU platform: XNU dependencies for OPD 4K XNU

Status 2026-12-31. The user chose the full Y700 GPU platform, including
`A840Platform`'s power, clocks, ICC/RSC/DRV-2 and completion/IRQ state machine.
This file lists the Y700 XNU-side dependencies found in the Y700 tree and the
OPD 4K XNU tree. Nothing here has been applied to OPD's 4K XNU yet.

## Symbols the GPU platform needs

| Symbol | Y700 owner | OPD 4K XNU source |
| --- | --- | --- |
| `sm8750_rpmh_drv2_owner` | XNU RPMh transport patch | missing |
| `sm8750_rpmh_write_batch` | XNU RPMh transport patch | missing |
| `sm8750_qmp_owner` | XNU AOSS QMP lock patch | missing |
| `sm8750_gcc_vote_owner` | Y700 board/driver shared word: strong definition in `drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` (weak one in `Sm8750GpuPower.c`), not an XNU patch | missing |
| `sm8750_scm_owner` | Y700 board/driver shared word: `drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` (also `Sm8750Gpu/board/Sm8750Gpu.cpp` on other boards), not an XNU patch | missing |
| `arm_vm_outside_range` | Y700 DRAM-outside patch | present |
| `pmap_has_managed_page` | XNU `pmap.h`; Y700 A840Catalog uses it | present |
| `ml_memory_probe` | XNU machine routines | present |

The shared-word declarations used by the port are already in
`package/turnipmetal/y700/drivers/common/include/Sm8750QmpLock.h` and
`Sm8750ScmLock.h`. Their definitions must have one owner in the OPD image so
that OPD's own GCC, SCM and QMP users share the same lock words. The Y700
`Sm8750Gpu/board` sources are not part of the imported tree.

## Candidate Y700 XNU patches

Paths are relative to Y700's `kernel/patches/xnu-12377.121.6/`. The base
transport defines the DRV-2 owner and RPMh batch API; the other patches modify
its behavior and the SM8850 BCM/GPU paths.

- `local/arm64-add-unified-SM8750-RPMh-transport-sleep-cache-and-TCS-.patch`
  - exports `sm8750_rpmh_drv2_owner`, `sm8750_rpmh_write`,
  `sm8750_rpmh_write_batch`, maps the AOP command DB at 0x81c60000.
- `local/arm64-choose-SM8750-s-or-SM8850-s-RPMh-addresses-at-boot.patch`
- `local/arm64-keep-a-rail-s-proxy-votes-when-the-HLOS-votes-again.patch`
- `local/arm64-wait-for-fresh-IRQ-and-order-cleanup-in-RPMh-active-TC.patch`
- `local/arm64-sm8750_qmp_owner-one-sender-at-a-time-on-the-AOSS-QMP-.patch`
  - defines `sm8750_qmp_owner` and the QMP sender protocol.
- `local/arm64-on-SM8850-bus-votes-need-bit-2-of-sm8850-rpmh-w.patch`
- `local/arm64-on-SM8850-only-the-GPU-path-s-BCM-words-need-bit-2-of-.patch`
- `local/arm64-sm8750_gpu_host_floor-BaldurGpu-says-its-four-BCMs-are.patch`
- `local/arm64-sm8750_display_power-the-display-s-scanout-and-clocks-.patch`
  - included because OPD's display shares the GPU/BCM path; exact need depends
    on how OPD display power is integrated.
- `local/arm64-sm8850-ddr-sync-1-asks-the-AOP-for-the-DDR-durations.patch`
  - check with the ACD/DRV-2 path before including.
- Other sleep-set patches near the end of Y700's series may be needed for full
  suspend/wake, but the first GPU bring-up can leave automatic sleep/recovery
  off.

This is a candidate set, not a minimal verified closure. The Y700 patches are
against `xnu-12377.121.6`/macOS 27.3.1 (26C91); OPD targets 26C5035r. They must
be rebased, and the 16 KiB NativeMetal fallback must not receive them.

## OPD 4K build constraints

- The 4K XNU tree currently has `CONFIG_XNU_NATIVE_ADRENO=y` and the old
  `libAdreno740` path. The TurnipMetal 4K build must not link that old GPU
  archive, old ArmSmmu4K kit, or old `NativeAdreno*` context alongside the
  Y700 A840 platform.
- OPD's 4K XNU has `pmap_has_managed_page`, `ml_memory_probe` and
  `arm_vm_outside_range`, so those three are not porting gaps.
- AOP command DB rails/BCMs are OPD runtime data. Do not replace them with
  Y700's compiled `kPower`/`kArcAddress`/`kSh1` tables.
