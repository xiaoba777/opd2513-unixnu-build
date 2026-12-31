# Y700 A840 stack to OPD 4K XNU: port plan

Status 2026-12-31. Source tree: Y700 `c542ef4`; TurnipMetal core `20f5184`
plus the OPD surface-wait additions in `package/turnipmetal/kernel/`.

## First 4K link: static, not a native kext

The first OPD 4K image will statically link the Y700 GPU hardware layer. OPD's
existing runtime `AGXAccelerator` (`opd/A840TurnipAccelerator.cpp`) and its
`TurnipMetalDisplayProvider` stay; Y700's native-kext JSON/vtable and
`AGXAccelerator` are not part of the image. OPD's board/display support and
the 16 KiB NativeMetal fallback stay unchanged.

The current OPD 4K output is a single prelinked MH_FILESET `kernel.macho`: the
rebuilt native kernel entry plus retained Apple kexts, including
`com.apple.iokit.IOSurface`. It contains the old AGXAccelerator KMD symbols and
has no separate Y700 GPU kext payload. The first Y700 link is therefore into
the native kernel entry, not a loadable Y700 kext. Calls from that entry to a
retained kext use XnuPrelink `N_ABS .original` adapter stubs; the core now
uses that mechanism for the 10 IOSurface methods (below).

Not linked into that first 4K image:

- Y700 `BaldurGpuAccelerator.cpp`, `BaldurGpuDisplay.cpp`,
  `BaldurGpu.json` and `NativeKextGlue.cpp`.
- The legacy NativeMetal user path (`legacy/` and old client/accelerator
  publish sources).
- The old OPD 4K GPU objects: `package/adreno840`, `libAdreno740`, and the
  C2 `A840GpuAdapter`, `A840GpuRing`, `A840GpuSmmu`, `A840TurnipGpuContext`
  and `A840GpuHangMonitor` units. Their sources and host tests may remain for
  reference, but they must not share the link with the Y700 hardware layer;
  the link gate filters all five. The Y700 `BaldurGpuWatch` path owns hang
  sampling.
- The old OPD ArmSmmu4K programmer/kit from the C2 path. The Y700 A840 context
  uses the new `ArmSmmu4KProgram`, `ArmSmmu4KContext` and
  `ArmSmmu4KPaged` objects from `package/turnipmetal/kernel/ArmSmmu4K`; the
  link gate keeps these.

`BaldurGpuTries.cpp` is kept in the static object set because
`BaldurGpuWatch.cpp` calls its none-stays counter I/O; automatic recovery
remains disabled in the first static path.

## OPD facts now available

The stock OPD2513 `live.dts` capture gives (GIC numbers include +32 for SPIs):

- GPU IRQ 332, HFI 336 and GMU 337.
- SMMU global IRQ 706 and the same 25 context IRQs that Y700's board list has
  (710-720, 454, 508, 606-609, 692, 694, 697-699, 701, 702, 732).
- GPU stream IDs 0/1, LPAC 1 and GMU 5. The GPU, GMU, GPUCC, RSCC and
  GXCLKCTL windows are at 0x03d00000, 0x03d37000, 0x03d90000, 0x03d50000
  and 0x03d64000/0x03d68024 respectively, with the sizes in the live tree.
- GPU chip base 0x44050a01, GMEM 18 MiB, UBWC mode 6, GMU chip 0x08020100.
- OPD firmware metadata in `opd/y700/baldur/StockFirmware.h`: GMU 112570
  bytes, SQE 121172 bytes, AQE 25880 bytes, ZAP 12088 bytes. Y700's
  `A840CpPages::sqeFile` is derived from the firmware manifest, so this OPD
  metadata also fixes the SQE size (no Y700 119,156-byte constant is used).

The OPD 4K XNU source already has `arm_vm_outside_range`,
`pmap_has_managed_page` and `ml_memory_probe`. It does not import the Y700
kernel RPMh/QMP transport patches; the GPU stack's three RPMh/QMP names are
supplied by the core `RpmhQmpBridge.cpp` and OPD's shared owner-lock changes
below. The Y700 `sm8750_scm_owner` and `sm8750_gcc_vote_owner` shared words
are already owned by the static `SharedWords.cpp`.

## GPU platform scope (chosen)

The user chose the full Y700 GPU platform on 2026-12-31: `A840Platform`'s GPU
power-up, clocks, ICC/RSC/DRV-2 and completion/IRQ support, not a subset that
tries to keep OPD's old GPU power path. Y700's board/display code and the
16 KiB NativeMetal image still stay out of the new 4K path; OPD board/display
support is retained. The required Y700 GPU-power/XNU dependencies are listed
in `XNU_DEPS.md`. The ArmCpu and CPU-idle names are supplied by core bridges
and the IOSurface methods by fixed-address adapters to the retained Apple
kext. OPD's QMP/WCN/ADSP drivers now share the QMP/DRV-2 owner words and
clear CMD_WAIT_FOR_CMPL after active requests. The relocatable link gate has
no unresolved symbols; no XNU image has been rebuilt with the Y700 stack.

## OPD GPU/GMU OPPs

`../opd/y700/gen_opp.py` reads the OPD2513 stock `live.dts` and emits
`../opd/y700/A840ProfileOpd.h`. The active GPU speed bin is 0xfc, not the first 0xdd bin:
the OPD boot log records `fuse=0x000000fc/0x00000007`. The 0xfc bin has 18
GPU OPPs (160-1200 MHz); the OPP rows and frequencies match OPD's existing
OPD HFI level table (`package/adreno840/IcelandHfi.c`) for those 18
levels. The generated header has 18 GPU and 4 GMU rows and compiles host-side
against `A840Power.h`.

`bootKhz` is 826 MHz, Y700's A840 start frequency. This is a policy default,
not an OPD hardware fact; OPD's stock initial-pwrlevel and its thermal policy
still need to be checked. The rails/BCMs are not in this header: they come
from OPD's live AOP command DB at runtime; the A840Catalog OPD adaptation
below no longer compares them with Y700's compiled private tables. The A840
CLX operating limits come from the local A6XX catalog; the Linux
`a6xx_catalog.c` is GPL-2.0-only and must not be copied into this repo.
Generate CLX at build time from a local catalog, or otherwise keep those
values out of Git.

## OPD GPU board data

`../opd/y700/gen_board.py` reads the OPD live.dts and emits
`../opd/y700/BaldurGpuBoard.h`: 43 fields and the 25-entry SMMU context IRQ
array. Windows, IRQs, streams, the ZAP region and the GPU node chip/UBWC fields
come from live.dts. The active GPU slice count (3, fuse mask 0x7, runtime chip
0x44050a31), GMEM/CCU (A840 Mesa data), GMU chip id, UBWC 6.0 HBB 16 and SMMU
IDR values follow OPD evidence and the imported `A830Regs.h` SM8750 constants;
the SMMU IDR2 (0x5511: 48-bit UBS, 36-bit IAS) and the context IRQ list match
OPD. The board header compiled host-side with the Y700 `A840Windows`,
`A840CxProbe` and `A840GmuProbe` static assertions.

OPD window and ACTLR notes:

- `A840Windows::rscc()` now bounds RSCC accesses with the generated
  `rsccBytes` instead of `gmuBase`. OPD's GMU node starts below RSCC
  (0x3d37000 vs 0x3d50000), so the old bound rejected every RSCC access. A
  host compile-time check covers RSC status, sequence-busy and the last TCS
  register (0x3d524c8). The GMU access uses `gpuBase + 4*dw`; no GMU register
  address changed. The local OPD change is recorded in `UPSTREAM`.
- The ACTLR evidence was clarified by the imported `A830Regs.h`:
  `A830_SMMU_ACTLR_DEFAULT` is 0x303 and `A830_SMMU_ACTLR_DT` is 0x32b, with
  a note that writing the DT value and requiring exact readback fails. The old
  OPD direct-write readback showed 0x301 after 0x303; use the driver default
  0x303 with the Y700 SMMU kit and check the readback on OPD hardware.

## OPD AOP catalog and Profile

`../opd/y700/Profile.h` supplies `kProfile` from `A840ProfileOpd.h` and
`kClx`. The local OPD change to `A840Catalog.cpp` (recorded in `UPSTREAM`)
removes the comparison with Y700's compiled `kPower`/`kArcAddress`/`kSh1`
tables. The catalog still copies and structurally validates the live OPD AOP
command DB at 0x81c60000 and exposes it to `A840Platform`, so OPD's own rails
and BCMs are used. The A840Catalog boot path still gates loading on the boot
argument `baldur-gpu-db=1`; the final 4K boot args/backend must set it and
call `load()`.

For CLX, compile-only builds define `A840_OPD_COMPILE_ONLY` and use
`A840ClxPlaceholder.h`, which is the Y700 public protocol-test fixture and
**not** A840 hardware operating limits. A bootable build does not define the
macro and must provide `A840ClxOpd.h` with `kA840ClxOpd`.
`package/turnipmetal/opd/y700/gen_clx.py` reads a local Linux y38
`a6xx_catalog.c` and writes that header; the GPL source and generated values
stay out of Git. `package/build-iceland-y700-a840.py --bootable --clx-header
FILE` copies the supplied header into the staged tree, and
`package/link-iceland-y700-a840.py --require-bootable` refuses a fixture
archive. `tests/A840ClxHeaderTest.py` checks the extractor with synthetic
values. The R39 host gate generated the header from a local A840 CLX catalog
excerpt (catalog SHA-256 `d7222dec...`, header SHA-256 `c591274a...`) and
compiled and linked the bootable branch. The values came from the public A840
CLX patch; the input and generated header are kept under
`turnipmetal-opd/inputs/` and `turnipmetal-opd/artifacts/y700-a840-clx/`. If
the maintainer's private y38 catalog differs, regenerate the header and
rebuild.

## Y700 A840 compile-only gate

`package/build-iceland-y700-a840.py` builds the first static Y700 A840 source
set with the OPD 4 KiB XNU compile record: **46 source objects (37 C++, 9 C)**
with no compiler warnings, archived as `build/y700-a840/libY700A840.a`
(3,916,176 bytes; the archive SHA-256 is recorded in the gate report). The
gate uses the OPD `Profile.h`, `BaldurGpuBoard.h`,
`A840_OPD_COMPILE_ONLY`, OPD firmware metadata and the imported Y700 sources.

Excluded from the static set: `BaldurGpuAccelerator.cpp`,
`BaldurGpuDisplay.cpp` and `NativeKextGlue.cpp`. `BaldurGpu.cpp` is included as
the firmware/platform service: it exports `baldur_gpu_probe()`, which registers
the `BaldurGpu` service when `baldur-gpu-platform` is present, and it carries a
weak `baldurGpuDisplayCall` fallback because `BaldurGpuDisplay.cpp` stays out.
`BaldurGpuTries.cpp` stays because `BaldurGpuWatch.cpp` reads/writes its
none-stays counter; automatic recovery itself remains off in the first static
path. The TurnipMetal core is not compiled by this gate; the separate core gate
owns it, and the combined link gate below covers the first-link object
selection.

The gate also stages the core OPD's `A840TurnipAccelerator.h` for the Y700
publish handoff. `BaldurGpuPlatform.cpp` is locally changed so that level 12
builds the Y700 rings/space/power/info `GpuDeviceConfig` and calls
`a840::A840TurnipAcceleratorPublish` instead of creating the native
`NativeAdrenoGpuPublished` service and calling `GpuStart`. The OPD accelerator
itself stays in the separate core archive.

The static set also imports the three Y700 GPU platform helper sources
(`A830Votes.cpp`, `NativeAdrenoGmuMemory.cpp`, `Sm8750SocInfo.c`) that the
native kext left to Y700's kernel, plus
`drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` for the board/driver shared words
(`sm8750_gcc_vote_owner`, `sm8750_scm_owner`, and the WCN/multimedia words). The
GPU helpers supply the three GPU helper functions and the GPU level-selection
functions those helpers call; see `SOURCES` and `UPSTREAM`.

The gate applies the shared C-ABI ptrauth annotations to staged copies of the
C headers: 25 callback declarations in 6 headers (the core gate annotates 11
declarations in 2 `ArmSmmu4K` headers), with no C-parameter bridge functions.
The vendored tree stays byte-for-byte what `UPSTREAM` records; only the
build-tree copies are rewritten. C objects now keep XNU's `-mkernel` flag, so
C and C++ objects share the arm64e kernel ABI; the link gate rejects any
linker ABI warning. The report records
`ptrauth_c_abi_annotations_applied: true`, the annotation counts, the six
annotated header hashes and the bridge counts. It also verifies every file
listed in `UPSTREAM` against its SHA-256 (154 manifest files and 49 source
entries at this run), requires every `SOURCES` entry to be listed there, and
runs `package/check-baldur-bootargs.py` against
`../opd/y700/gpu-bootargs-first.txt`.

The gate defines `A830_FENCE_WAIT_SLICE_US=4000` instead of the 16 ms default in
`A830Regs.h`, matching Y700's own builder. Y700's `docs/baldur-gpu-arguments.md`
records the reason: a completion interrupt lost now and then costs a wait at
most 4 ms, and the idle worker separately checks for completions whose
interrupt never came. This is a driver timing choice, not an OPD hardware
value.

The archive, report and log are kept outside Git under
`turnipmetal-opd/artifacts/c2-slice-y700-a840/` and
`turnipmetal-opd/logs/c2-slice-y700-a840-*`.

The same builder has a bootable mode:
`package/build-iceland-y700-a840.py --bootable --clx-header FILE` removes
`A840_OPD_COMPILE_ONLY`, copies the locally generated header into the staged
tree, and builds the same 46 source objects with the real CLX branch. The R39
archive is 3,916,176 bytes with SHA-256
`584be1c9f12a7037d4aec802d54b3ec11ed636643e06791120a68e39ad06de34`; the
bootable gate report has `slice: y700-a840-bootable`, `bootable: true` and
`clx_source: a6xx-catalog`. The compile-only gate remains available for hosts
without the private catalog.

## Combined core + Y700 relocatable link gate

`package/link-iceland-y700-a840.py --tree "$TREE" --device "$DEVICE" --link-only`
builds one arm64e relocatable object with `ld -r -all_load`; it never links
XNU or writes a bootable image. It reads the current 4K XNU kernel image only
as a symbol reference. The source core archive is not modified.

The gate builds a link-specific core archive from the intended first set:
20 of the core archive's 25 objects. It filters the five retired C2 objects
(`A840GpuAdapter.o`, `A840GpuRing.o`, `A840GpuSmmu.o`,
`A840TurnipGpuContext.o`, `A840GpuHangMonitor.o`) and retains the OPD
accelerator/display, the OPD ArmCpu SPI bridge (`ArmCpuBridge.o`), the OPD
CPU-idle bridge (`CpuIdleBridge.o`), the generated IOSurface binding objects
(`IOSurfaceBindingsStubs.generated.o`,
`IOSurfaceBindingsAddresses.generated.o`), the RPMh/QMP bridge
(`RpmhQmpBridge.o`) and the new-kit
`ArmSmmu4KContext.o`, `ArmSmmu4KPaged.o`, `ArmSmmu4KProgram.o`. The old
hang monitor is retired with the C2 hardware
layer; Y700's `BaldurGpuWatch` path owns hang sampling. It then adds all 46
Y700 objects. Y700 references the new kit's
`ArmSmmu4KEncodeContext` and `ArmSmmu4KSyncContextTlb*`, so those objects stay.
The Y700 archive no longer references `GpuStart` and defines
`_baldur_gpu_probe`; the gate checks each input object and accepts only
`core/A840TurnipAccelerator.o` as a `GpuStart` caller.

Current result: 20 selected core objects + 46 Y700 objects = **66 objects**;
combined object 886,956 bytes. (The gate rebuilds its filtered-core archive on
each run, so the report records the combined object's per-run SHA-256.) `ld -r`
is clean: no warnings (including arm64e ABI mismatches), no duplicate strong
symbols. The combined object has 464 undefined symbols; all 464 are defined by
the current 4K XNU baseline image, and 0 are not. `LINK_UNRESOLVED.txt` is
empty; 0 are unexpected and 0 allowlist entries are stale.
The only `GpuStart` caller among the selected objects is
`core/A840TurnipAccelerator.o`.

The R39 bootable pass used the generated CLX header and has the same 66-object
and 464/464/0 counts. With `--require-bootable` the gate refuses a Y700
archive built from the protocol fixture; the R39 combined bootable object has
SHA-256 `c4049e117d74bba4ed48627888f0ad620548a39867bdbe596bbd2d44f02c424b`.
Compile-only evidence is retained under
`turnipmetal-opd/artifacts/c2-slice-y700-a840*/` and
`turnipmetal-opd/logs/c2-slice-y700-a840*`; bootable evidence is under
`turnipmetal-opd/artifacts/y700-a840-bootable*/` and
`turnipmetal-opd/logs/y700-a840-bootable-*`.

The allowlist is now empty. The previously expected
`_sm8750_rpmh_drv2_owner`, `_sm8750_rpmh_write_batch` and `_sm8750_qmp_owner`
are defined by the core bridge and OPD's shared owner-lock changes below.

The former ArmCpu dependency `_armcpu_spi_set_enabled` is now supplied by the
OPD core bridge `package/turnipmetal/opd/ArmCpuBridge.cpp`, which maps Y700's
`enabled` argument to OPD ArmCpu's `armcpu_spi_mask(id, !enabled)` and preserves
the return value. Y700's IRQ paths attach through OPD `armcpu_spi_attach` before
masking. The host test `tests/ArmCpuBridgeTest.cpp` checks the polarity and
return propagation.

The former CPU-idle dependencies are supplied by the OPD core bridge
`package/turnipmetal/opd/CpuIdleBridge.cpp`. It keeps Y700's eight-slot,
0-based handle API and calls OPD's `armcpu_psci_idle_hold(2u, ...)` while any
hold is active (OPD's USB driver uses 1u). OPD's only PSCI retention states
have 129/130 us exit latency, so the GPU's 1 us SCM-lock hold blocks them;
larger requested caps are conservatively blocked. The idle entry did not read
the hold mask in the base OPD PSCI patch, so
`patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch` adds that check. The
new patch is in the device series and dry-run applies to the current 4K source;
no XNU image has been rebuilt with it. `tests/CpuIdleBridgeTest.cpp` checks the
reference count, eight-slot exhaustion and invalid releases.

The former IOSurface dependencies are supplied by fixed-address adapters
generated from `package/turnipmetal/opd/iosurface-bindings-26C5035r.json`.
The core build gate writes two generated objects: the `BTI c; B` stubs and the
N_ABS `<symbol>.original` targets. The final 4K image is an MH_FILESET that
retains Apple's `com.apple.iokit.IOSurface` kext; XnuPrelink already rebinds
this kind of adapter for the display's IOMobileFramebufferLegacy methods. The
binding table pins kernelcache SHA-256
`d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9` and the
26C5035r collection slide. All 10 original addresses were checked against that
kernelcache, and all 10 final targets against the retained IOSurface
`__TEXT_EXEC` segment. The link gate passes with the adapters selected, but no
final Y700 prelink has been run yet. The host test
`tests/IOSurfaceBindingsTest.py` and
`turnipmetal-opd/logs/y700-iosurface-bindings-verification.log` record the pin
and the checks.

The former RPMh/QMP dependencies are supplied by
`package/turnipmetal/opd/RpmhQmpBridge.cpp` (owner tags in
`package/power/IcelandQcomOwner.h`) and OPD's shared owner-lock changes. The
bridge defines `sm8750_qmp_owner` and `sm8750_rpmh_drv2_owner` and implements
the active-only `sm8750_rpmh_write_batch` on APPS RSC TCS 2 over OPD's
`qcom_rpmh_*` generator; the live GPU path uses its own A840Rsc and the shared
DRV-2 word, not that batch helper. OPD's QMP lock uses the QMP owner word with
tag "OPD1"; OPD's WCN (tag "WCNP") and ADSP (tag "ADSP") hold the DRV-2 owner
word around their TCS transactions and clear CMD_WAIT_FOR_CMPL after each
finish. The display late probe runs `baldur_gpu_probe` before
`iceland_audio_probe`, so the GPU opens the QMP channel and ADSP later reuses
it. `tests/QcomOwnerLockTest.cpp` checks tag ownership and interoperability.
The OPD Y700 display archive was rebuilt with these changes (14,431,776 B,
SHA-256 `3905710a483a1eb8f47b982c60f63a2257ac149c72677e999f95c9e903802033`);
the final link still has to include the core owner-word objects. The display
build needed `ICELAND_ATH12K_OBJS_DIR=<UniXNUBuild>/ath12k-objs` on this host
because the old `~/unixnu-out/iceland/ath12k-wifi-macos27` directory is absent.

The three Y700 GPU helper functions that the allowlist previously expected
(`A830Votes::bwWord`, `NativeAdrenoGmuPlanRequests`,
`NativeAdrenoGmuMemory::cpu`) are now supplied by the static Y700 stack. The
upstream native kext left `A830Votes.cpp` and `NativeAdrenoGmuMemory.cpp` to
Y700's kernel; the static link also imports `Sm8750SocInfo.c` for the
`Sm8750GpuLevelsCommon/Select` functions those helpers call. They are KMD code,
not XNU code. The same stack imports `SharedWords.cpp`, whose
`sm8750_gcc_vote_owner` and `sm8750_scm_owner` definitions replace the two
shared-word entries that were in the allowlist. Its other shared words (WCN
rails/PMU and multimedia votes) are defined for the Y700 board users as well;
do not duplicate any of these definitions in XNU.
The native `NativeAdrenoGpuPublished` service was removed from the Y700 publish
path at the same time; it was the only selected user of `AppleARMIODevice`, so
the allowlist no longer carries those three symbols.

`XNU_DEPS.md` records the owners and candidate patches. The gate fails if a
new undefined symbol is not in the allowlist or if an allowlist entry is stale;
the file is now empty and must stay empty for the final link. The baseline
kernel lookup is by symbol name only, not
an ABI/version check; the final XNU link must resolve the symbols against the
real image. The external `armcpu_spi_attach` callback is C++ on both sides (XNU
`drivers/ArmCpu/ArmCpu.cpp` and Y700's `A830Irq` path), so it needs no
C-parameter bridge; C/C++ callback tables that do cross are covered by the
ptrauth annotations.

The current 4K XNU kernel image is read only for symbol lookup:
`build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped`
(SHA-256 `9865c341029674c8a98356f2700b73f1a74a8eb72693a091badfd1b012e34922`).
This is not the final XNU image link. The remaining XNU archives and the OPD
static startup backend are still outside this first-link pair; the previous
three RPMh/QMP dependencies are now in the pair. The link evidence is kept
outside Git under
`turnipmetal-opd/artifacts/c2-slice-y700-a840-link/` and
`turnipmetal-opd/logs/c2-slice-y700-a840-link-*`.

## Display boot probe selection

`package/build-iceland-legacy-display.py --y700-gpu` compiles
`IcelandLegacyDisplayProbe.cpp` with `-DOPD_Y700_GPU_PROBE`, so its GPU step
calls `baldur_gpu_probe()` instead of the old C2 `iceland_adreno840_probe()`.
The gate checks that the probe object references `_baldur_gpu_probe` and not
`_iceland_adreno840_probe`, and writes
`build/native-legacy-display-y700/libNativeLegacyDisplay.late.a`. The default
build still produces the C2 archive at `build/native-legacy-display/`. The
optional `--output-dir DIR` writes the same Y700-mode archive elsewhere; the
final 4K builder can use
`--y700-gpu --output-dir build/native-legacy-display` so build-xnu's
`build/native-legacy-display/` input is the Y700-probe archive. The final Y700
image builder must use the Y700 display archive and link the bootable Y700
A840 archive.

## GPU boot arguments

The first static profile is `../opd/y700/gpu-bootargs-first.txt`; the argument
rationale, deferred options and combination rules are in
`../opd/y700/BOOT_ARGS.md`. It enables the Y700 platform (level 12), the OPD
AOP database, the idle worker, host bandwidth votes, the completion interrupt
and the active row, plus `gpu-metal=2` for the OPD TurnipMetal display
provider and `gpu-addon=1 gpu-bundle-system=1` for the GPU addon that delivers
TurnipMetal.bundle. It refuses `fb-gpu=1`, the old C2 display GPU hand-off.
`package/check-baldur-bootargs.py` checks the source-level combinations, and
the Y700 compile gate runs it against the profile. The profile is not applied
to any image or `boot_a` yet; the final 4K image builder must add it, keep the
addon flags, and remove the old C2 arguments (`iceland-gpu=11`, `gpu-metal=1`,
`fb-gpu=1`). The 16 KiB fallback keeps its own command line.

## TurnipMetal userland addon staging

The prebuilt A840 bundle is kept outside Git under
`turnipmetal-opd/build-a840/TurnipMetal.bundle` with `TurnipMetal.json`. At this
run it had 5 files and 16,327,547 raw bytes (5,094,705 zlib-compressed bytes):
`Contents/Info.plist`, `Contents/MacOS/TurnipMetal` (arm64e, 4 KiB pages,
CDHash `8ba0c498e7f6db32aadb4bbd2267b24cd35a019f`),
`Contents/Resources/compiler.identity`,
`Contents/Resources/libAdrenoCompiler.dylib` (arm64e, 4 KiB pages, CDHash
`acddd78b32e58ed3ea2fc1f32decdb60ff56c8ae`) and
`Contents/_CodeSignature/CodeResources`. The metadata pins TurnipMetal
`20f51840c8c2849e208c6e60def9065c5ec51d14` (marked dirty for its local A840
changes), Mesa
`410402205e4a54f6b596f30afbfa48903b2a574b`, LLVM 21.1.8, `gpu_abi=2` and chips
`["0x44050a31u"]`; all file hashes and both code signatures verify.

`scripts/build-opd2513-runtime.py` accepts `OPD_TURNIPMETAL_BUNDLE` (bundle
directory) and optional `OPD_TURNIPMETAL_METADATA` (default: sibling
`TurnipMetal.json`). The KMD contract comes from
`package/turnipmetal/gpu_abi.h` and
`package/turnipmetal/opd/y700/BaldurGpuBoard.h`. When set, after the companion
apps/trust step the wrapper:

- requires the runtime to have generated a GPU addon or the boot-shims addon
  plus a trust cache; otherwise it fails rather than silently skipping;
- verifies the metadata file set and SHA-256 values, the Info.plist principal
  class (`TurnipMetalDevice`) and executable (`TurnipMetal`), every Mach-O's
  arm64e architecture and 4 KiB code-signing page, and the bundle seal;
- removes the NativeMetal GPU entries and installs the 5 bundle files under
  `GPUBundles/TurnipMetal.bundle/`;
- appends the plugin and compiler CDHashes to the owner trust cache if
  missing, verifies the loader's trust format, and writes
  `opd2513-turnipmetal.json` into the runtime output.

NativeMetal's `.publish` file, caches and launch jobs are removed. The final
builder must set both environment variables and generate an addon (the
boot-shims addon with `gpu_addon=false`/`boot_shims=true`, or the GPU addon
with NativeMetal stripped). The final image's boot arguments must include
`gpu-addon=1 gpu-bundle-system=1`; see `../opd/y700/BOOT_ARGS.md`.

The active macOS addon code in the 4K profile (the OS patches
`macos-gpu-bundles.patch` and `gpubundle-system-extensions-view.patch`) marks
the addon ready only when it finds
`/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist`; otherwise
it leaves `GPUBundles stage 1` and skips the `/System/Library/Extensions` union.
The device patch
`patches/xnu-12377/iceland-turnipmetal-gpu-addon-probe.patch`, now the last
entry of the board's `patches/xnu-12377/series`, makes the probe also accept
`/Library/GPUBundles/TurnipMetal.bundle/Contents/Info.plist` (NativeMetal is
still tried first). The patch applied and reverse-applied cleanly to the current
4K `kern_exec.c` in a dry run; the 4K XNU image has not been rebuilt with it
yet. The final image builder must apply the device series; without this patch a
TurnipMetal-only addon never reaches stage 5 and `gpu-bundle-system=1` has no
effect. The apply log is
`turnipmetal-opd/logs/y700-turnipmetal-gpu-addon-probe.log`.

The same device series now includes
`patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch` directly after
`iceland-psci-cpuidle.patch`. The base OPD PSCI patch stored
`iceland_cpuidle_hold_mask` but `iceland_cpuidle_enter` never checked it, so
`armcpu_psci_idle_hold` did not affect CPU idle. The new patch makes the idle
entry fall through to WFI while any hold bit is set; the Y700
`CpuIdleBridge.o` and the OPD USB hold rely on it. It applied and
reverse-applied cleanly on a copy of the current 4K `iceland_cpuidle.c`, and
dry-run applies to the live source tree; no XNU image has been rebuilt with it.
The apply log is `turnipmetal-opd/logs/y700-cpuidle-hold-mask-patch.log`.

Host validation against the real OPD 4K runtime addon (2026-12-31):

- input addon: 369 entries, 11,952,448 B;
- output addon: 60 entries, 13,492,144 B, SHA-256
  `6d8b74e4b8d73c003c3ceae8a9f35aa673583e8a423147ad6e6913f545eb4cdd`;
  314 NativeMetal entries removed, 5 TurnipMetal files added and 55 unrelated
  entries preserved; no NativeMetal entry remains;
- trust bundle: 5 modules / 18,814 CDHashes / 451,752 B -> 6 modules /
  18,816 CDHashes / 451,828 B, SHA-256
  `29d3478c25e698a3af0b1565368ad17e838b584631109b5a96f9b1ac114c3ddf`; both
  CDHashes present and `valid_like_the_loader` true;
- the output was read by the upstream `scripts/addon-add-dir.py` reader; a
  second pass removed the 5 old TurnipMetal entries, added 5 and no trust
  module, and produced identical addon and trust bytes; an in-place third pass
  did not rewrite the trust cache.

The base trust cache holds NativeMetal's executable CDHash
`bf346b53c6590fd50fa0e154984a43fe7a1cfa51` (the 14,976,240-byte Mach-O in the
addon), and the staged output trust cache holds both TurnipMetal code CDHashes.
The staging therefore uses the same executable/CDHash method as the working GPU
addon path. The cross-check is in
`turnipmetal-opd/logs/y700-turnipmetal-addon-trust-method.log`.

The artifacts are in
`turnipmetal-opd/artifacts/y700-turnipmetal-runtime-addon/` and the test log is
`turnipmetal-opd/logs/y700-turnipmetal-runtime-stage-idempotence.log`.

The owner trust cache is append-only: the two TurnipMetal CDHashes are added
while existing hashes (including NativeMetal's) remain, though the NativeMetal
addon files are no longer staged. The kernel's addon installer writes files but
does not delete files omitted from a new addon, so a first TurnipMetal device
image should start with a clean `/Library/GPUBundles` on Data or remove old
`NativeAdrenoMetal.bundle` files there. Stage 5 still runs the existing owner
`NativeAdrenoMetal.cache` view; TurnipMetal's shader-cache wiring is not
validated.

The existing 16 KiB OPD NativeMetal boot log uses `gpu-addon=1
gpu-bundle-system=1` and records `GPU bundles over /System/Library/Extensions:
0, /Library/GPUBundles covered: 0`, `GPU addon 10 files ... GPUBundles stage 5`,
`AGXAccelerator ... NativeAdrenoMetal`, and WindowServer submitting GPU work.
That shows the OPD addon/union path works for NativeMetal; it does not validate
TurnipMetal plugin or compiler loading. The working Y700 route installs
TurnipMetal through its boot project image under `/System/Library/Extensions`
and records that the compiler service accepts the compiler only from the image
and refuses `/Library/GPUBundles`. The OPD GPU addon union is the main
device-side risk for TurnipMetal. A Sheng record reports `gpu-bundle-system=1`
failing IOGPU's trusted-bundle check, while OPD2513's 16K NativeMetal boot with
this flag loads the addon and WindowServer; the difference still needs a device
check. The tablet has not been touched.

## GPU firmware loader

The Y700 firmware helper is adapted for OPD in
`package/turnipmetal/opd/y700/firmware/`:

- `adreno-firmware.cpp` matches the static `BaldurGpu` IOKit service, reads
  `/Library/Firmware/Adreno840/gen80200_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`,
  checks each file's pinned length and sets the `AdrenoFirmware` property. It
  logs the delivery result and `BaldurGpuStage`; it does not run the Y700
  probes. The KMD's `VendorFirmware.cpp` checks the four pinned lengths and
  SHA-256 digests before retaining the images.
- `org.unixnu.adreno-firmware.plist` runs it once at boot from
  `/Library/PrivilegedHelperTools/adreno-firmware` and writes
  `/private/var/log/opd2513-adreno-firmware.log`.

`scripts/build-opd2513-runtime.py` accepts `OPD_GPU_FIRMWARE_DIR` in addition
to the TurnipMetal variables. It parses the directory, model and four files
from the OPD `StockFirmware.h`, checks the supplied files' lengths and
digests, compiles the helper for arm64e macOS 15.0, signs it with 4 KiB pages
and identifier `org.unixnu.adreno-firmware`, stages the helper, the four
images and the launchd plist, and appends the helper's CDHash to the owner
trust cache. The runtime writes `opd2513-gpu-firmware.json` with the verified
contract and the built helper's CDHash. The path requires a generated
GPU/boot-shims addon and a 4 KiB runtime; the four firmware bytes are not in
Git, so the final image builder must set this variable.

Host validation with the real `inputs/gpu-fw` files on the Mac mini
(2026-12-31):

- all four files matched their OPD lengths (112,570 / 121,172 / 25,880 /
  12,088 bytes) and SHA-256 values;
- the helper is 70,928 B, arm64e, 4 KiB pages, CDHash
  `4501acfd9644791480c19fa5753266c4c0cb4b07`. The helper CDHash is
  build-specific and is recorded by the runtime, not hard-coded in the image;
- adding the helper, four images and plist to the 369-entry, 11,952,448 B
  runtime addon produced 375 entries / 12,104,936 B; the trust cache became
  6 modules / 18,815 CDHashes / 451,804 B;
- a subsequent TurnipMetal pass removed the 314 NativeMetal entries, kept the
  six new GPU-loader entries and the 55 unrelated entries, and produced the
  66-entry, 13,644,632 B addon; the final trust cache is 7 modules /
  18,817 CDHashes / 451,880 B and contains the helper plus both TurnipMetal
  CDHashes. Both addons were read back with the upstream
  `scripts/addon-add-dir.py` reader.

The test report, helper and combined addon are under
`turnipmetal-opd/artifacts/y700-gpu-firmware-addon/`; the log is
`turnipmetal-opd/logs/y700-gpu-firmware-loader-test.log`. The host tests now
compile/sign the helper and reject bad firmware metadata; the full
`scripts/test-gpu-policy.sh` suite passes with `PreemptA840Test` skipped for
the missing upstream checkout (latest full-suite log:
`turnipmetal-opd/logs/y700-rpmh-qmp-host-tests.log`; the earlier
firmware-focused run is
`turnipmetal-opd/logs/y700-gpu-firmware-host-tests.log`). The latest
full-suite log after adding the A840 CLX extractor test is
`turnipmetal-opd/logs/y700-a840-clx-host-tests.log`. The Y700 compile/link
gates also pass: 46 source objects / 3,916,176 B; 886,956 B combined; 0
allowlisted, 0 unexpected/stale; no XNU link. No device boot has run: `BaldurGpu` service
registration, the root IORegistry property set, launchd execution from Data
and the platform's firmware preparation still need device validation.

## Still open

- `evidence/phase0/HARDWARE_BASELINE.md` is still absent. The live tree
  resolves the IRQ and window data above and the OPD IDR2/IRQ-list match gives
  confidence in the SMMU geometry, but SMMU NUMCB/NUMSMRG 21/24 and the GPU
  ACTLR readback still need direct OPD confirmation.
- The A840 CLX generator `package/turnipmetal/opd/y700/gen_clx.py` and the
  archive builder's `--bootable --clx-header` mode are now in place; the R39
  host gate compiled and linked the bootable archive. The local catalog
  excerpt came from the public A840 CLX patch and is kept outside Git; if the
  maintainer's private y38 catalog differs, regenerate the header and rebuild.
  The final 4K XNU image/prelink and device validation remain. The gates take
  the 4 KiB page state from the 4K XNU compile record; they do not prove the
  built kernel's page size.
- The runtime AOP catalog code compiles in the Y700 gate, the boot profile
  sets `baldur-gpu-db=1`, and the included `BaldurGpu::prepare` calls
  `A840Catalog::load()`. The runtime wrapper can now stage the firmware helper
  and images (above); the service and delivery still need a device boot.
- The first link pair (20 selected core + 46 Y700 objects) passes the
  relocatable gate with no unresolved symbols, but the final XNU image link
  has not been attempted. The rest of the XNU archives, the rebuilt Y700
  display archive (built with `--y700-gpu` and the updated OPD power/audio
  objects), the core owner-word objects and the staged GPU firmware helper
  must join it. The final prelink must retarget the 10 generated IOSurface
  adapters; XnuPrelink has not yet run with the Y700 kernel. The shared
  QMP/RPMh lock integration still needs a device boot. `LINK_UNRESOLVED.txt`
  must remain empty. The final image builder and link gate must use the
  bootable Y700 archive (`--bootable --clx-header`) and
  `--require-bootable`.
- Two device patches are in the board series and dry-run apply to the current
  4K source: `iceland-turnipmetal-gpu-addon-probe.patch` (`kern_exec.c`) and
  `iceland-cpuidle-honor-hold-mask.patch` (`iceland_cpuidle.c`). No 4K XNU
  image has been rebuilt with either. The final builder must apply the series
  so that `gpu-bundle-system=1` works with a TurnipMetal-only addon and the
  Y700 CPU-idle hold is effective.
- The Y700 `A840Platform`'s Provider services remain part of the final wiring.
  Its three XNU RPMh/QMP names are supplied by the core bridge and OPD's
  shared owner-lock changes rather than Y700's kernel RPMh/QMP patches; the
  GCC/SCM shared words are owned by `SharedWords.cpp` in the static stack.
  `LINK_UNRESOLVED.txt` is empty. The final image builder must link the core
  owner-word objects with the rebuilt OPD display archive.
- The first static KMD's level-12 publish now hands the Y700 config to the OPD
  runtime accelerator, and the link gate requires
  `core/A840TurnipAccelerator.o` to be the only `GpuStart` caller. `GpuStart`
  also returns `kIOReturnBusy` on a repeated or concurrent start. The static
  archive now includes the Y700 firmware/platform service (`BaldurGpu.cpp`) and
  exports `baldur_gpu_probe()`. The display gate now has an opt-in
  `--y700-gpu` mode that selects `baldur_gpu_probe` and writes its own archive;
  the default display archive still calls the old C2 probe. The final Y700
  image builder must use the Y700 display archive and link the Y700 and core
  archives.
  The OPD-adapted firmware helper is staged by the runtime wrapper when
  `OPD_GPU_FIRMWARE_DIR` is set; the final builder must set that variable and
  verify delivery on the tablet.
- The external TurnipMetal plugin bundle (Turnip, metal2vulkan and the Metal
  front end) is staged by the runtime wrapper when `OPD_TURNIPMETAL_BUNDLE` is
  set, as above, but the bundle itself is still not vendored here and the
  plugin/compiler loading through the addon union is not device-validated.
  The final builder must set the environment and generate an addon.
- The GPU ICC bandwidth constants are Y700 measurements (idle average 4,728,793
  kBps including a 3,728,793 kBps display share; work peak 5,414,400 kBps).
  OPD's 3392x2400@144 panel has about 22% more pixels/s than Y700's
  3040x1904@165 panel; these values need OPD underrun validation or scaling.
  The GPU heat input (`gHeatMilliC` from the BaldurCpu equivalent) is not wired,
  so `baldur-gpu-top` stays off in the first profile.
- The current `payload.img` is 200 MiB (`size_mib = 200`). In the staging
  test, TurnipMetal plus the GPU firmware helper took the addon from
  11,952,448 B to 13,644,632 B, a 1,692,184 B (1.61 MiB) increase. The final
  builder must check the packed payload and keep any `size_mib` increase
  within OPD2513P's 224 MiB trailer limit.
- The GPU boot-argument profile in `../opd/y700/BOOT_ARGS.md` is validated by
  the compile gate but is not applied to a 4K image or `boot_a` yet. The final
  image builder must add it, keep `gpu-addon=1` and `gpu-bundle-system=1`, and
  remove the old C2 arguments (`iceland-gpu=11`, `gpu-metal=1`, `fb-gpu=1`).
