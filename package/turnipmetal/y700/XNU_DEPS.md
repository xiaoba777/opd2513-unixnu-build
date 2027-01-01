# Y700 GPU platform: XNU dependencies for OPD 4K XNU

Status 2027-01-01 (R44). The user chose the full Y700 GPU platform, including
`A840Platform`'s power, clocks, ICC/RSC/DRV-2 and completion/IRQ state machine.
This file lists the Y700 XNU-side dependencies found in the Y700 tree and the
OPD 4K XNU tree. The GPU platform's ArmCpu, CPU-idle, IOSurface and RPMh/QMP
names are now supplied by core bridges/adapters and OPD's shared owner-lock
changes; no XNU source change was needed for the RPMh/QMP closure. The R42 4K
Y700 kernel used by the R42 and R44 host boot images is linked and prelinked
(145,899,520 B, SHA-256
`1c57eeca1a661f5e60214819cc47b6ff3c10cecdea670a464eef49040724c66d`), and both
device patches (GPU addon probe and cpuidle hold mask) are compiled into it.
The final prelink reports `mapping_complete=true` and 817 native original
branches. The relocatable gate resolves 464/464 and
`package/turnipmetal/y700/LINK_UNRESOLVED.txt` is empty. The final link does not
use the gate's `ld -r` combined object: it force-loads the filtered core and
Y700 archives and adds the legacy compat archive. R42 built full host boot
images with the R42 kernel and a TurnipMetal-only addon. R43 added the committed
full-image wrapper without changing the kernel or the R42 host images, and R44
ran that wrapper end to end to build the current host images (same kernel,
addon and trust; regenerated UEFI firmware). R44 was later RAM-booted once (R47)
with explicit approval and failed at the initial launchd exec with
`OS_REASON_EXEC`/`SECURITY_POLICY`; no successful device validation has run. The
gate reads the 4K XNU kernel image only as a symbol reference; no XNU source was
changed for it. The reproducible profile overlays are tracked under
`profiles/y700-4k/` and materialized by
`scripts/build-iceland-y700-kernel.py`; the root 16 KiB NativeMetal
board/defconfig stay the default.

## Symbols the GPU platform needs

| Symbol | Y700 owner | OPD 4K XNU source |
| --- | --- | --- |
| `sm8750_rpmh_drv2_owner` | Y700 kernel RPMh transport patch (not imported) | defined by `package/turnipmetal/opd/RpmhQmpBridge.cpp`; shared DRV-2 owner word for the GPU stack and OPD WCN/ADSP |
| `sm8750_rpmh_write_batch` | Y700 kernel RPMh transport patch (not imported) | implemented active-only on TCS 2 by `RpmhQmpBridge.cpp` over OPD's `qcom_rpmh_*`; the live GPU path uses A840Rsc |
| `sm8750_qmp_owner` | Y700 kernel AOSS QMP lock patch (not imported) | defined by `RpmhQmpBridge.cpp`; shared by OPD's QMP lock and Y700's `Sm8750QmpLock.h` |
| `sm8750_gcc_vote_owner` | Y700 board/driver shared word: strong definition in `drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` (weak one in `Sm8750GpuPower.c`), not an XNU patch | present in static Y700 stack (`SharedWords.cpp`) |
| `sm8750_scm_owner` | Y700 board/driver shared word: `drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` (also `Sm8750Gpu/board/Sm8750Gpu.cpp` on other boards), not an XNU patch | present in static Y700 stack (`SharedWords.cpp`) |
| `sm8750_cpuidle_latency_hold` | Y700 XNU cpuidle patch (see below); `Sm8750ScmLock.h` holds the CPU idle latency | supplied by `package/turnipmetal/opd/CpuIdleBridge.cpp` through OPD's `armcpu_psci_idle_hold(2u, ...)`; effective after `iceland-cpuidle-honor-hold-mask.patch` is built into XNU |
| `sm8750_cpuidle_latency_release` | Y700 XNU cpuidle patch (see below); `Sm8750ScmLock.h` releases it | supplied by `package/turnipmetal/opd/CpuIdleBridge.cpp` through OPD's `armcpu_psci_idle_hold(2u, ...)`; effective after `iceland-cpuidle-honor-hold-mask.patch` is built into XNU |
| `armcpu_spi_set_enabled` | Y700 ArmCpu export; Y700 IRQ enable/disable paths and A840Irq use it | supplied by `package/turnipmetal/opd/ArmCpuBridge.cpp` via OPD's `armcpu_spi_mask` (`enabled` maps to `!masked`) |
| `arm_vm_outside_range` | Y700 DRAM-outside patch | present |
| `pmap_has_managed_page` | XNU `pmap.h`; Y700 A840Catalog uses it | present |
| `ml_memory_probe` | XNU machine routines | present |

The shared-word declarations used by the port are already in
`package/turnipmetal/y700/drivers/common/include/Sm8750QmpLock.h` and
`Sm8750ScmLock.h`. The static Y700 stack now owns `sm8750_gcc_vote_owner` and
`sm8750_scm_owner` through the imported
`drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp`; that file also defines the WCN
and multimedia shared words. The two QMP/DRV-2 owner words
(`sm8750_qmp_owner`, `sm8750_rpmh_drv2_owner`) are defined once by the core
`RpmhQmpBridge.cpp`, together with the `sm8750_rpmh_write_batch` adapter
(tags in `package/power/IcelandQcomOwner.h`). OPD's QMP lock uses the QMP word;
OPD's WCN and ADSP RPMh senders use the DRV-2 word. The Y700 kernel RPMh/QMP
transport patches are not imported. Every shared word must have exactly one
owner in the OPD image so that all users (XNU, the static GPU stack and any
other component) share the same lock words. Do not define any of these words
again in XNU or in another component. The Y700 `Sm8750Gpu/board` sources are
not part of the imported tree.

## Link-gate closure details

The core + Y700 relocatable gate has no unresolved symbols and
`package/turnipmetal/y700/LINK_UNRESOLVED.txt` is empty. Its combined object is
a closure gate only; the final link uses the separate archives (see the build
constraints). The former RPMh/QMP entries and the 10 IOSurface names are
supplied by the core archive (see below).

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
- The Y700 cpuidle latency hold/release names are supplied by the OPD core
  bridge `package/turnipmetal/opd/CpuIdleBridge.cpp`. It keeps Y700's
  eight-slot, 0-based handle API and calls OPD's `armcpu_psci_idle_hold(2u,
  ...)` only while at least one handle is active; OPD's USB driver uses mask
  1u. OPD's PSCI retention states have 129/130 us exit latency, so the GPU's
  1 us SCM-lock hold blocks them; larger requested caps are conservatively
  blocked. The base OPD PSCI patch stored `iceland_cpuidle_hold_mask` but
  `iceland_cpuidle_enter` never checked it. The new
  `patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch` adds that check;
  it is built into the R39 final kernel, and the compiled
  `iceland_cpuidle.c` contains the hold-mask check. `tests/CpuIdleBridgeTest.cpp`
  covers refcounting, slot exhaustion and invalid handles. The core gate compiles the bridge as
  `CpuIdleBridge.o`, and the link gate selects it.
- The former RPMh/QMP dependencies are supplied by
  `package/turnipmetal/opd/RpmhQmpBridge.cpp` and shared owner-lock changes in
  OPD's power/audio sources. The bridge defines `sm8750_qmp_owner` and
  `sm8750_rpmh_drv2_owner` and implements the active-only
  `sm8750_rpmh_write_batch` on APPS RSC TCS 2 over OPD's `qcom_rpmh_*`
  generator; the live GPU path uses its own A840Rsc TCS 0 and the shared DRV-2
  word, not `Sm8750RpmhWriteActive`. OPD's QMP lock uses the QMP owner word
  with tag "OPD1"; OPD's WCN (tag "WCNP") and ADSP (tag "ADSP") hold the
  DRV-2 owner word around their TCS transactions and clear
  `CMD_WAIT_FOR_CMPL` after finish. The display late probe runs
  `baldur_gpu_probe` before `iceland_audio_probe`, so the GPU opens the QMP
  channel and ADSP later reuses it. `tests/QcomOwnerLockTest.cpp` checks tag
  ownership and interoperability. The final build rebuilt the OPD Y700 display
  archive with these changes at 14,442,024 B (SHA-256
  `0d9dc7e09c529589d4a6e604fac015296c2ebf29ef028c14b8fab23b1e0b830c`); its
  audio/ADSP and power/WCN objects compiled. The R39 final kernel linked it with
  the core owner-word objects. The display build
  required `ICELAND_ATH12K_OBJS_DIR=<UniXNUBuild>/ath12k-objs` on this host
  because the old `~/unixnu-out/iceland/ath12k-wifi-macos27` directory is
  absent.
- The 10 IOSurface methods (`IOSurfaceRoot` lookups, `IOSurface` accessors,
  `IOSurfaceDeviceCache` and `IOSurfaceSharedEvent`) are supplied by OPD
  fixed-address `.original` adapters generated from
  `package/turnipmetal/opd/iosurface-bindings-26C5035r.json`. The core build
  gate writes separate stub and N_ABS target objects; XnuPrelink retargets them
  to the retained `com.apple.iokit.IOSurface` kext in the final 4K MH_FILESET,
  the same mechanism the display already uses for its IOMobileFramebufferLegacy
  methods. The JSON pins kernelcache SHA-256
  `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9` and
  collection slide `0x1f000000000`. All 10 original addresses were checked
  against that kernelcache, and all 10 final targets were checked in the
  IOSurface `__TEXT_EXEC` segment. The link gate passes with the adapters
  selected, and the R39 final prelink validated all 10 redirects
  (`kernel.json`: owner `com.apple.iokit.IOSurface`, 817 native original
  branches, `mapping_complete=true`). `tests/IOSurfaceBindingsTest.py` and
  `turnipmetal-opd/logs/y700-iosurface-bindings-verification.log` record the pin
  and checks. The TurnipMetal user client and surface cache use these methods;
  the `IOSurfaceDeviceCache` callback still has the compile-time ptrauth
  discriminator check in `GpuSurfaceCache.cpp`.

- The final XNU link also adds `libY700A840Compat.a`. It compiles the upstream
  old ArmSmmu4K Context/Program/Live sources with three colliding names renamed
  to `ArmSmmu4KLegacy*` for OPD IrisMmu, and defines 17 retired C2/NativeMetal
  hooks in `package/turnipmetal/opd/compat/IcelandLegacyGpuCompat.cpp`. Sixteen
  remain inactive (no-op boost/sleep/fence/trace and zero other telemetry);
  `iceland_gpu_telemetry` now maps live.dts `tsens5@0x0c22e000` and reports the
  GPU temperature in slot 3 while feeding `baldur_gpu_heat` once per second with
  milli-C, uptime and the 42 C battery limit. OPD thermal leveling and the
  battery probe therefore see the live GPU temperature; the absent-input
  fallback remains if the mapping fails. The idle top's heat input is wired, but
  `baldur-gpu-top` stays off. See PORTING's compatibility section. This archive
  is required because XNU rejects unresolved weak imports.

The previously expected Y700 GPU helper functions are now supplied by the
static Y700 stack. `A830Votes.cpp`, `NativeAdrenoGmuMemory.cpp` and
`Sm8750SocInfo.c` were imported from the Y700 reference tree for the first
static link; the helper symbols and the GPU level-selection functions are
compiled into `libY700A840.a`. They are KMD code, not XNU code. Do not also
port them into XNU unless they are removed from the static stack. Likewise,
`drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` was imported for the board/driver
shared words and must not be duplicated.

The link gate fails on any undefined symbol not in the allowlist and on stale
allowlist entries. The allowlist is empty now and must remain empty for the
final link. The full host suite passes, including `QcomOwnerLockTest`,
`A840ClxHeaderTest`, `Y700CompatContractTest`, `Y700ProfileTest` and
`Y700FullImageTest`; the latest log is
`turnipmetal-opd/logs/y700-review-wrapup-host-tests.log`.

## Candidate Y700 XNU patches

Paths are relative to Y700's `kernel/patches/xnu-12377.121.6/`. The base
transport defines the DRV-2 owner and RPMh batch API; the other patches modify
its behavior and the SM8850 BCM/GPU paths.

None of these kernel RPMh/QMP patches is imported by the core bridge: the
GPU link's three names come from OPD's `qcom_rpmh_*`/QMP code and the shared
owner words. The patches remain candidates for broader Y700 kernel
power/sleep integration, not part of this first link.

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
  - defines the handle-based hold/release pair used by `Sm8750ScmLock.h`. OPD
    does not import this idle policy; it maps the GPU's 1 us hold to OPD's
    existing hold mask via `CpuIdleBridge.cpp`, and
    `iceland-cpuidle-honor-hold-mask.patch` makes that mask effective. The
    rest of Y700's idle/sleep series is not part of this first link.
- Other sleep-set patches near the end of Y700's series may be needed for full
  suspend/wake, but the first GPU bring-up can leave automatic sleep/recovery
  off.

This is a candidate set, not a minimal verified closure. The Y700 patches are
against `xnu-12377.121.6`/macOS 27.3.1 (26C91); OPD targets 26C5035r. They must
be rebased, and the 16 KiB NativeMetal fallback must not receive them.

## OPD 4K build constraints

- The R39 Y700 4K profile sets `CONFIG_XNU_NATIVE_ADRENO=n` and has no VM16K
  compile flag; the default 16 KiB NativeMetal profile remains untouched. The
  Y700 build must not link the old Adreno740 archive or old `NativeAdreno*`
  context alongside the Y700 A840 platform. The old ArmSmmu4K kit is used only
  through the separate compat archive with renamed API, never as the old
  conflicting objects.
- The R39 final link force-loads the filtered core archive and the Y700
  archive, then adds `libY700A840Compat.a`. Do not pass the gate's `ld -r`
  combined object to the final XNU link: in R39 it corrupted the 10 IOSurface
  adapter branch stubs and XnuPrelink rejected them. The combined object is for
  symbol-closure validation only. The compat archive supplies the renamed
  upstream SMMU Live/Program API for IrisMmu and the 17 retired GPU hooks; see
  PORTING's final candidate/compat sections. Its `iceland_gpu_telemetry` hook now
  reports the live GPU TSENS temperature to OPD; the other hooks remain inactive.
- OPD's 4K XNU has `pmap_has_managed_page`, `ml_memory_probe` and
  `arm_vm_outside_range`, so those three are not porting gaps.
- AOP command DB rails/BCMs are OPD runtime data. Do not replace them with
  Y700's compiled `kPower`/`kArcAddress`/`kSh1` tables.
- The link gate's first static selection is the 20 core objects left after
  filtering A840GpuAdapter, A840GpuRing, A840GpuSmmu, A840TurnipGpuContext and
  A840GpuHangMonitor plus the 46 Y700 objects. The selected core includes OPD's
  `ArmCpuBridge.o`, `CpuIdleBridge.o`, `RpmhQmpBridge.o` and generated
  `IOSurfaceBindingsStubs.generated.o` /
  `IOSurfaceBindingsAddresses.generated.o` adapters, which supply the Y700
  ArmCpu, cpuidle, IOSurface and RPMh/QMP names. `RpmhQmpBridge.o` defines the
  two owner words shared with OPD's QMP/WCN/ADSP drivers, and the R39 final link
  included it with the rebuilt Y700 display archive. The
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
  entry. The R42 kernel and the R42/R44 host images use the rebuilt Y700 display archive
  and link the core owner-word objects and the Y700 archive. The OPD-adapted
  firmware helper is staged by the runtime wrapper when `OPD_GPU_FIRMWARE_DIR`
  is set; the R42/R44 host addon contains it. Device delivery still needs a boot
  test.
- The macOS GPU addon code in the 27.3 profile patches declares the addon ready
  only after finding
  `/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist`; a
  TurnipMetal-only addon would therefore never reach `GPUBundles stage 5` and
  `gpu-bundle-system=1` would not mount the `/System/Library/Extensions` union.
  The device patch
  `patches/xnu-12377/iceland-turnipmetal-gpu-addon-probe.patch`, now in
  `patches/xnu-12377/series`, also accepts
  `/Library/GPUBundles/TurnipMetal.bundle/Contents/Info.plist`. It is built into
  the R39 final kernel, and the compiled `kern_exec.c` accepts the TurnipMetal
  probe; its runtime effect still needs a device boot.
- The base OPD PSCI cpuidle patch defines `armcpu_psci_idle_hold` and stores
  `iceland_cpuidle_hold_mask`, but `iceland_cpuidle_enter` did not check the
  mask. The device patch
  `patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch`, now in the series
  directly after `iceland-psci-cpuidle.patch`, makes any hold bit keep the CPU
  in WFI instead of PSCI CPU_SUSPEND. It is built into the R39 final kernel, and
  the compiled `iceland_cpuidle.c` contains the hold-mask check. Both the OPD USB
  hold (mask 1u) and the Y700 GPU hold (mask 2u) need it.
- The R39 output is a prelinked MH_FILESET `kernel.macho` (145,883,136 B,
  SHA-256
  `3ebf16d5c6fa6afd5053c352fa03f8d1d1c26f7aaf32afcef37d8a238ac6305c`): the
  native kernel entry plus retained Apple kexts, including
  `com.apple.iokit.IOSurface`. It contains the Y700 static GPU layer and the
  OPD runtime `A840TurnipAccelerator` (which registers the `AGXAccelerator` OS
  class name at runtime); the old C2 `_iceland_adreno840_probe` and compile-time
  `AGXAccelerator` class symbols are absent. There is no separate Y700 GPU kext.
  The Y700 link stays in the kernel entry; its 10 IOSurface calls use XnuPrelink
  fixed-address adapters and were retargeted in the final prelink; the
  QMP/DRV-2 owner words are defined by the core `RpmhQmpBridge.o`. The final
  link/prelink is complete, but the shared lock integration still needs a device
  boot.
- OPD XNU patches live under `patches/xnu-12377/` and its `series`. The ArmCpu
  component (`drivers/ArmCpu`, built as `libArmCpu.a`) is a UniXNU driver, not
  an XNU patch. OPD ArmCpu already exports `armcpu_spi_mask`; the Y700 name is
  supplied by the core ArmCpu bridge above, so no ArmCpu component update is
  needed for the link.
- The link gates did not modify XNU source; they read the kernel image only for
  unresolved-symbol classification. The R39 final build applied the device
  series, and the two patch effects were checked in the compiled
  `.cache/xnu-work` sources. OPD's power/audio sources were modified for the
  shared owner words and wait-bit clearing; those are OPD device-driver sources,
  not XNU source.
- The R42 Y700 profile is checked in as `profiles/y700-4k/`, with
  `scripts/build-iceland-y700-kernel.py` materializing it in a separate board
  worktree and running the kernel build. The root 16 KiB NativeMetal board and
  defconfig stay the default. R42 built the full host payload, TurnipMetal-only
  addon and boot images. R43 added the committed full-image wrapper and host
  tests; R44 ran the wrapper end to end to build the current host images.
  Device validation (requiring explicit user approval) remains. The link gate
  still needs an
  existing native kernel baseline in the selected output root.
