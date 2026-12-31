# Y700 Gen5 A840 GPU stack (OPD port, in progress)

This is the imported A840 kernel hardware layer for the OPD2513 4 KiB XNU
TurnipMetal route. On 2026-12-31 the user chose to move the hardware layer to
the current Y700 Gen5 (SM8850, Adreno 840) TurnipMetal stack instead of
continuing to hand-write it. This branch is `c2-turnipmetal-y700`; the previous
`c2-turnipmetal` branch and its 16 KiB NativeMetal image stay as they were.

The import is the minimal source/header closure of Y700's `BaldurGpu` kext
build (`tools/build-support/baldur_driver.py`), with the Y700 owner's licence,
notice and `SOURCES` list. See `UPSTREAM` for the source commit, what was left
out and the SHA-256 of every file. No firmware or image bytes are imported.

## Imported

- The 24 GPU build roots: `BaldurGpu.cpp`, the A840 platform/controller,
  translation, IRQ/fault, CP start, GPU space and catalog, the coherence,
  watch, tries, idle and display units, the four `A840Kit*.c` SMMU files and
`NativeKextGlue.cpp`.
- The Y700 shared sources that those roots expect: the old A830/A840 GPU
  platform, firmware validation, PMU/PWrup/ZAP/ring/fence/IRQ support, the
  AdrenoPM4 kit, SCM/RPMh/AOSS-QMP helpers and the A840 SMMU kit's headers.
- The required headers from Y700's `drivers/common/include`, `drivers/common/rpmh`,
  `drivers/common/scm`, `drivers/soc/frametrace`, the board header directory
  and the `AdrenoPM4` kit.
- The `BaldurGpu` accelerator personality (`BaldurGpu.json`).
- In `package/turnipmetal/opd/y700/baldur/StockFirmware.h`, OPD's own firmware
  metadata: the same four Gen80200 names, OPD's lengths and OPD's SHA-256
  values from `package/build-iceland-adreno840.py`. No firmware bytes.

The TurnipMetal kernel core is not duplicated here. `SOURCES` says which Y700
files are roots/shared sources and that the core and its `ArmSmmu4K` C files
come from `package/turnipmetal/kernel/` (upstream `20f5184` plus the OPD
surface-wait additions).

The first 4K link will be static: OPD's runtime `AGXAccelerator` and display
provider stay, while Y700's native-kext JSON/vtable/accelerator/display units
are not linked. The port plan, confirmed OPD data and open blockers are in
`PORTING.md`.

## Hardware truth

The imported Y700 source is a logic reference. It contains Y700 names and
comments and uses a generated `BaldurGpuBoard`/`Profile`; none of those board
values are in this tree. Under OPD's AGENTS.md rules, OPD addresses and sizes
must come from the OPD `live.dts`/hardware baseline, not from the Y700 board.
`BaldurGpuBoard.h` and `Profile.h` will therefore be OPD-generated and audited
against that evidence. The Y700-specific ICC, RSC/TCS and bandwidth
assumptions in the imported files (for example `A840Icc.h`,
`A840HostBandwidth.h` and `BaldurGpuPlatform.cpp`) are candidates until that
audit. `evidence/phase0/HARDWARE_BASELINE.md` is still absent from this
checkout; the stock OPD2513 `live.dts` capture is available outside Git for
cross-checking.

## Not imported yet

- Y700's generated `BaldurGpuBoard.h` is replaced in OPD by
  `../opd/y700/BaldurGpuBoard.h`, generated from live.dts by
  `../opd/y700/gen_board.py`. The OPD header adds `rsccBytes`, and
  `A840Windows::rscc()` now uses it for the OPD GMU/RSCC window bound.
- Y700's generated `Profile.h` (OPP rows, rail/BCM inputs, CLX limits). OPD
  needs its own profile from OPD's GPU OPPs, command DB and catalog. OPD's
  GPU/GMU OPP rows are now generated from `live.dts` by `../opd/y700/gen_opp.py`
  into `../opd/y700/A840ProfileOpd.h`. `../opd/y700/Profile.h` supplies the OPD
  profile and CLX wrapper; the local A840Catalog change takes rails/BCMs from
  the live OPD AOP command DB. Compile-only builds use a protocol fixture;
  bootable builds still need CLX generated outside this repo.
- Y700's board-level generated `baldur/StockFirmware.h`; OPD replaces it with
  the metadata above. The wrapper still needs
  `-DSM8750_GPU_STOCK_FIRMWARE=\"baldur/StockFirmware.h\"` and
  `package/turnipmetal/opd/y700` on the include path.
- Y700's private inputs, tests, scripts and binaries, and the legacy NativeMetal
  user path (`legacy/`, old user client/accelerator/publish sources). Some old
  A830/A840 platform code is needed by the GPU stack and is present.

## Current state

The Y700 A840 static set compiles against the OPD 4 KiB XNU:
`package/build-iceland-y700-a840.py` produces 46 source objects (37 C++, 9 C)
with no warnings in `build/y700-a840/libY700A840.a` (3,916,176 bytes; the
archive SHA-256 is in the compile report). The gate
applies the shared C-ABI ptrauth annotations (25 declarations in 6 headers, no
C-parameter bridges) to staged headers and keeps XNU's `-mkernel` for C
objects. The native-kext accelerator/display/glue units are excluded, but the
firmware/platform service `BaldurGpu.cpp` is included as the static startup
service; it exports `baldur_gpu_probe()` and uses a weak fallback for
`baldurGpuDisplayCall` because `BaldurGpuDisplay.cpp` stays out.
`BaldurGpuTries.cpp` stays because the watch code depends on its counter I/O.
The static set includes the three Y700 GPU helper sources
(`A830Votes.cpp`, `NativeAdrenoGmuMemory.cpp`, `Sm8750SocInfo.c`) that the
native kext left to Y700's kernel, plus
`drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` for the board/driver shared words
(`sm8750_gcc_vote_owner`, `sm8750_scm_owner` and the WCN/multimedia words).
The helpers supply the helper and GPU level-selection functions called by the
Y700 hardware layer.
`BaldurGpuPlatform.cpp` is locally changed for the OPD route: its level-12
publish builds the Y700 `GpuDeviceConfig` and calls
`a840::A840TurnipAcceleratorPublish`, instead of creating the native
`NativeAdrenoGpuPublished` service and calling `GpuStart`. The gate stages the
core's `A840TurnipAccelerator.h` for that handoff and records the original
imported hash and the change in `UPSTREAM`.
The gate verifies every file in `UPSTREAM` against its SHA-256 (154 files at
this run), requires all 49 `SOURCES` entries to be listed there, and validates
the first GPU boot-argument profile.

`package/link-iceland-y700-a840.py` combines the intended first static core
selection (20 of the 25 core archive objects; the five old C2 A840GpuAdapter,
A840GpuRing, A840GpuSmmu, A840TurnipGpuContext and A840GpuHangMonitor objects
are filtered out) with the 46 Y700 objects. The 66-object relocatable link has
no linker warnings; 464 symbols are undefined, 464 resolve against the current
4K XNU baseline, and 0 are expected dependencies in `LINK_UNRESOLVED.txt` (0
unexpected; 0 stale). No XNU link symbol is left in `LINK_UNRESOLVED.txt`; the
remaining blockers are the real A840 CLX input and the OPD static
startup/accelerator/display wiring.

The core's `ArmCpuBridge.o`, `CpuIdleBridge.o`, the two generated IOSurface
binding objects and `RpmhQmpBridge.o` supply the Y700 ArmCpu, cpuidle,
IOSurface, QMP and DRV-2 owner/batch names. OPD's QMP lock and its WCN/ADSP
RPMh paths now share the owner words and clear CMD_WAIT_FOR_CMPL after active
transactions, so the GPU's DRV-2 owner lock and idle checks interoperate with
the existing OPD power drivers. The CPU-idle hold becomes effective in OPD's
idle path only after the new
`iceland-cpuidle-honor-hold-mask.patch` is built into XNU. The IOSurface
adapters are retargeted by XnuPrelink to the retained
`com.apple.iokit.IOSurface` kext; no final Y700 prelink has been run yet.

The link gate now requires `core/A840TurnipAccelerator.o` to be the only
selected object referencing `GpuStart`; the Y700 platform's own publish/start
path was removed. The core `GpuStart` still rejects a repeated or concurrent
start with `kIOReturnBusy`. The link gate also requires the Y700 archive to
define `baldur_gpu_probe`. The OPD boot probe still calls the old C2 GPU probe
by default, but `package/build-iceland-legacy-display.py --y700-gpu` now
compiles it to call `baldur_gpu_probe` and writes its archive to
`build/native-legacy-display-y700/libNativeLegacyDisplay.late.a`. The final
Y700 image builder must use that rebuilt display archive, link the core
owner-word objects and this Y700 archive. The display archive has been rebuilt
with the shared OPD QMP/RPMh lock changes (14,431,776 B). On this host that
build needed `ICELAND_ATH12K_OBJS_DIR=<UniXNUBuild>/ath12k-objs` because the
old `~/unixnu-out/iceland/ath12k-wifi-macos27` object directory is absent.
The OPD-adapted firmware helper source and plist are in `../opd/y700/firmware/`
and `scripts/build-opd2513-runtime.py` builds/signs it with the four verified
gen80200 images when `OPD_GPU_FIRMWARE_DIR` is set. The first GPU boot-argument
profile and its deferred thermal/display options are in
`../opd/y700/BOOT_ARGS.md`; the profile now includes
`gpu-addon=1 gpu-bundle-system=1` and refuses `fb-gpu=1`, and the final builder
still has to apply it. The runtime can also stage an external prebuilt
`TurnipMetal.bundle` into the GPU addon and owner trust cache when
`OPD_TURNIPMETAL_BUNDLE` is set; the final builder must generate an addon and
set both environments. The device series also contains
`iceland-turnipmetal-gpu-addon-probe.patch`, which makes the macOS addon-ready
probe accept `TurnipMetal.bundle` as well as NativeMetal; it is dry-run applied
to the current 4K `kern_exec.c` but is not yet built into an image. The series
also includes `iceland-cpuidle-honor-hold-mask.patch` for the CPU-idle bridge;
neither patch is built into an image. Device
validation of the firmware helper, plugin and compiler through the addon union
is still pending; see `PORTING.md`.

OPD's board, OPP and profile headers are generated under `../opd/y700/`; the
old hand-written C2 A840 units under `../opd/` are still on the branch but are
not in the first Y700 link. The current 4K output is a single prelinked
MH_FILESET `kernel.macho`: the rebuilt native kernel entry plus retained Apple
kexts, including `com.apple.iokit.IOSurface`. The Y700 hardware layer still
links into the kernel entry, not as a separate kext; its calls to retained
kexts use XnuPrelink N_ABS adapters. No XNU image has been built with the Y700
core, its IOSurface bindings or the shared OPD QMP/RPMh locks, and the tablet
has not been touched.
