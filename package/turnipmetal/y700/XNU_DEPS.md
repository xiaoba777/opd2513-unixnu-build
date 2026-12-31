# Y700 GPU platform: XNU dependencies for OPD 4K XNU

Status 2026-12-31. The user chose the full Y700 GPU platform, including
`A840Platform`'s power, clocks, ICC/RSC/DRV-2 and completion/IRQ state machine.
This file lists the Y700 XNU-side dependencies found in the Y700 tree and the
OPD 4K XNU tree. Nothing here has been applied to OPD's 4K XNU yet. The current
relocatable link gate records the exact current closure in
`package/turnipmetal/y700/LINK_UNRESOLVED.txt`; this file explains owners and
porting paths. The gate read the current 4K XNU kernel image only as a symbol
reference; no XNU source was changed for it.

## Symbols the GPU platform needs

| Symbol | Y700 owner | OPD 4K XNU source |
| --- | --- | --- |
| `sm8750_rpmh_drv2_owner` | XNU RPMh transport patch | missing |
| `sm8750_rpmh_write_batch` | XNU RPMh transport patch | missing |
| `sm8750_qmp_owner` | XNU AOSS QMP lock patch | missing |
| `sm8750_gcc_vote_owner` | Y700 board/driver shared word: strong definition in `drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` (weak one in `Sm8750GpuPower.c`), not an XNU patch | present in static Y700 stack (`SharedWords.cpp`) |
| `sm8750_scm_owner` | Y700 board/driver shared word: `drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` (also `Sm8750Gpu/board/Sm8750Gpu.cpp` on other boards), not an XNU patch | present in static Y700 stack (`SharedWords.cpp`) |
| `sm8750_cpuidle_latency_hold` | Y700 XNU cpuidle patch (see below); `Sm8750ScmLock.h` holds the CPU idle latency | missing |
| `sm8750_cpuidle_latency_release` | Y700 XNU cpuidle patch (see below); `Sm8750ScmLock.h` releases it | missing |
| `armcpu_spi_set_enabled` | Y700 ArmCpu export; Y700 IRQ enable/disable paths and A840Irq use it | supplied by `package/turnipmetal/opd/ArmCpuBridge.cpp` via OPD's `armcpu_spi_mask` (`enabled` maps to `!masked`) |
| `arm_vm_outside_range` | Y700 DRAM-outside patch | present |
| `pmap_has_managed_page` | XNU `pmap.h`; Y700 A840Catalog uses it | present |
| `ml_memory_probe` | XNU machine routines | present |

The shared-word declarations used by the port are already in
`package/turnipmetal/y700/drivers/common/include/Sm8750QmpLock.h` and
`Sm8750ScmLock.h`. The static Y700 stack now owns `sm8750_gcc_vote_owner` and
`sm8750_scm_owner` through the imported
`drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp`; that file also defines the WCN
and multimedia shared words. The three RPMh/QMP owner words
(`sm8750_rpmh_drv2_owner`, `sm8750_rpmh_write_batch`, `sm8750_qmp_owner`) still
need their XNU ports. Every shared word must have exactly one owner in the OPD
image so that all users (XNU, the static GPU stack and any other component)
share the same lock words. Do not define any of these words again in XNU or in
another component. The Y700 `Sm8750Gpu/board` sources are not part of the
imported tree.

## Link-gate closure details

The combined core + Y700 relocatable gate currently has 15 expected unresolved
symbols in `package/turnipmetal/y700/LINK_UNRESOLVED.txt`. Five are missing
entries in the table above (three RPMh/QMP owners and two CPU idle latency
symbols); the other 10 are IOSurface platform symbols not shown in the table.

- `armcpu_spi_set_enabled` is supplied by the OPD bridge
  `package/turnipmetal/opd/ArmCpuBridge.cpp`. OPD's ArmCpu exports
  `armcpu_spi_mask(uint32_t, bool)` (`masked=true` writes the distributor mask
  bit; `armcpu_spi_attach` must have established the SPI route), while Y700's
  IRQ path calls the platform-12377 name `armcpu_spi_set_enabled(id, enabled)`.
  The bridge calls `armcpu_spi_mask(id, !enabled)` and preserves the return
  value. `tests/ArmCpuBridgeTest.cpp` checks the polarity and failure
  propagation; the core build gate compiles the bridge as `ArmCpuBridge.o` and
  the Y700 link gate selects it. If OPD ArmCpu later exports
  `armcpu_spi_set_enabled`, remove the bridge to avoid a duplicate definition.
- 10 IOSurface symbols: `IOSurfaceRoot` lookups, `IOSurface` accessors,
  `IOSurfaceDeviceCache` and `IOSurfaceSharedEvent`. The retained TurnipMetal
  core user client and surface cache use them. The current 4K XNU kernel image
  has none of these definitions. The three `AppleARMIODevice`
  constructor/metaclass symbols disappeared when the Y700 level-12 publish
  moved to OPD's runtime accelerator instead of creating
  `NativeAdrenoGpuPublished`; IOSurface is now the only platform dependency in
  this group. The final image must supply these symbols through platform
  support or a compatible layer. The current route plan is a static in-kernel
  first link, so the first image needs a compatible in-kernel source for these
  symbols (or a named static component that supplies them); a loadable-kext
  integration would instead need explicit IOSurface dependencies. The Y700 GPU
  kext declares `com.apple.iokit.IOSurface` in its `OSBundleLibraries`; its
  working route uses Apple's IOSurface kext, which this static kernel does not
  provide. Any
  IOSurface callback shim must match the kernel's ptrauth ABI; the core's
  `GpuSurfaceCache.cpp` already has a compile-time check for its
  `IOSurfaceDeviceCache` callback discriminator.

The previously expected Y700 GPU helper functions are now supplied by the
static Y700 stack. `A830Votes.cpp`, `NativeAdrenoGmuMemory.cpp` and
`Sm8750SocInfo.c` were imported from the Y700 reference tree for the first
static link; the helper symbols and the GPU level-selection functions are
compiled into `libY700A840.a`. They are KMD code, not XNU code. Do not also
port them into XNU unless they are removed from the static stack. Likewise,
`drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` was imported for the board/driver
shared words and must not be duplicated.

The link gate fails on any undefined symbol not in the allowlist and on stale
allowlist entries. The 15 entries are the exact current gap list; the gate
should be clean with an empty allowlist once these are supplied.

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
- `sm8750/k27/0061-k27-sm8750-cpuidle-N-the-idle-loop-s-WFI-becomes-a-PS.patch`
  - defines `sm8750_cpuidle_latency_hold/release`; `Sm8750ScmLock.h` uses the
    pair. Part of the broader Y700 idle/sleep series; check for conflicts with
    OPD's 4K XNU.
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
- The link gate's first static selection is the 16 core objects left after
  filtering A840GpuAdapter, A840GpuRing, A840GpuSmmu, A840TurnipGpuContext and
  A840GpuHangMonitor plus the 46 Y700 objects. The selected core includes OPD's
  `ArmCpuBridge.o`, which supplies the Y700 `armcpu_spi_set_enabled` name. The
  Y700 archive includes the
  imported `A830Votes.cpp`, `NativeAdrenoGmuMemory.cpp` and `Sm8750SocInfo.c`
  helper sources, `drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` and the
  firmware/platform service `BaldurGpu.cpp`. Keep the new
  ArmSmmu4KProgram/Context/Paged objects; Y700 references
  ArmSmmu4KEncodeContext and ArmSmmu4KSyncContextTlb*.
- The Y700 level-12 publish builds the Y700 `GpuDeviceConfig` and calls
  `a840::A840TurnipAcceleratorPublish`; it no longer creates
  `NativeAdrenoGpuPublished` or calls `GpuStart`. The link gate requires
  `core/A840TurnipAccelerator.o` to be the only selected object referencing
  `GpuStart`, and requires the Y700 archive to define `baldur_gpu_probe`.
  `BaldurGpu.cpp` is now included and exports that probe, which registers the
  `BaldurGpu` service when `baldur-gpu-platform` is present. The OPD display
  gate now has an opt-in `--y700-gpu` mode that selects `baldur_gpu_probe` and
  writes its own archive; the default display build still calls the old C2
  entry. The final Y700 image builder must use the Y700 display archive, and
  the OPD-adapted firmware helper is now staged by the runtime wrapper when
  `OPD_GPU_FIRMWARE_DIR` is set. The final builder must set that variable;
  the service and firmware delivery still need a device boot.
- The macOS GPU addon code in the 27.3 profile patches declares the addon ready
  only after finding
  `/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist`; a
  TurnipMetal-only addon would therefore never reach `GPUBundles stage 5` and
  `gpu-bundle-system=1` would not mount the `/System/Library/Extensions` union.
  The device patch
  `patches/xnu-12377/iceland-turnipmetal-gpu-addon-probe.patch`, now in
  `patches/xnu-12377/series`, also accepts
  `/Library/GPUBundles/TurnipMetal.bundle/Contents/Info.plist`. It dry-run
  applies to the current 4K `kern_exec.c`; no XNU image has been rebuilt with
  it yet, so the final builder must apply the device series.
- The current 4K output is a single `kernel.macho`; the baseline kernel already
  contains the old AGXAccelerator KMD symbols and there is no separate kext
  payload. The first Y700 link is in-kernel, so the 10 IOSurface symbols need an
  in-kernel provider.
- OPD XNU patches live under `patches/xnu-12377/` and its `series`. The ArmCpu
  component (`drivers/ArmCpu`, built as `libArmCpu.a`) is a UniXNU driver, not
  an XNU patch. OPD ArmCpu already exports `armcpu_spi_mask`; the Y700 name is
  supplied by the core ArmCpu bridge above, so no ArmCpu component update is
  needed for the link.
- No XNU source was modified for these gates; the current 4K kernel image is
  read only for unresolved-symbol classification.
