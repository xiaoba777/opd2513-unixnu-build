# Y700 A840 stack to OPD 4K XNU: port plan

Status 2026-12-31. Source tree: Y700 `c542ef4`; TurnipMetal core `20f5184`
plus the OPD surface-wait additions in `package/turnipmetal/kernel/`.

## First 4K link: static, not a native kext

The first OPD 4K image will statically link the Y700 GPU hardware layer. OPD's
existing runtime `AGXAccelerator` (`opd/A840TurnipAccelerator.cpp`) and its
`TurnipMetalDisplayProvider` stay; Y700's native-kext JSON/vtable and
`AGXAccelerator` are not part of the image. OPD's board/display support and
the 16 KiB NativeMetal fallback stay unchanged.

Not linked into that first 4K image:

- Y700 `BaldurGpuAccelerator.cpp`, `BaldurGpuDisplay.cpp`,
  `BaldurGpuTries.cpp`, `BaldurGpu.json` and `NativeKextGlue.cpp`.
- The legacy NativeMetal user path (`legacy/` and old client/accelerator
  publish sources).
- The old OPD 4K GPU objects: `package/adreno840`, `libAdreno740`, and the
  C2 `A840GpuAdapter`, `A840GpuRing`, `A840GpuSmmu` and
  `A840TurnipGpuContext` units. Their sources and host tests may remain for
  reference, but they must not share the link with the Y700 hardware layer.
- The old ArmSmmu4K kit on the 4K path. The Y700 A840 context uses the new
  ArmSmmu4K kit from `package/turnipmetal/kernel/ArmSmmu4K`.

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
`pmap_has_managed_page` and `ml_memory_probe`. It does not have the Y700
`sm8750_rpmh_write_batch`, `sm8750_qmp_owner`, `sm8750_scm_owner`,
`sm8750_gcc_vote_owner` or `sm8750_rpmh_drv2_owner` support.

## GPU platform scope (chosen)

The user chose the full Y700 GPU platform on 2026-12-31: `A840Platform`'s GPU
power-up, clocks, ICC/RSC/DRV-2 and completion/IRQ support, not a subset that
tries to keep OPD's old GPU power path. Y700's board/display code and the
16 KiB NativeMetal image still stay out of the new 4K path; OPD board/display
support is retained. The required Y700 GPU-power/XNU dependencies are listed
in `XNU_DEPS.md`. Adding them to OPD's 4K XNU is in scope, but they are not
applied yet.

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
macro and must provide `A840ClxOpd.h` with `kA840ClxOpd` generated from a
local A6XX catalog; the GPL source values stay out of Git. Without that
generated header the build fails instead of silently using the fixture.

## Y700 A840 compile-only gate

`package/build-iceland-y700-a840.py` builds the first static Y700 A840 object
set with the OPD 4 KiB XNU compile record: **41 objects (33 C++, 8 C)** with
no compiler warnings, archived as `build/y700-a840/libY700A840.a`
(3,496,560 bytes, SHA-256
`0ed4d22c8e51d681d394147a48480972f3c6c896c85a2bfe477d35a4516ad76c` at this
run). The gate uses the OPD `Profile.h`, `BaldurGpuBoard.h`,
`A840_OPD_COMPILE_ONLY`, OPD firmware metadata and the imported Y700 sources.

Excluded from the static set: `BaldurGpu.cpp` (native-kext entry/firmware
service), `BaldurGpuAccelerator.cpp`, `BaldurGpuDisplay.cpp` and
`NativeKextGlue.cpp`. `BaldurGpuTries.cpp` stays because `BaldurGpuWatch.cpp`
reads/writes its none-stays counter; automatic recovery itself remains off in
the first static path. The TurnipMetal core is not compiled by this gate; the
separate core gate owns it and the final link must combine both object sets.

The gate does not apply the core's C-ABI ptrauth annotations to the Y700 C
kit headers (the report records `ptrauth_c_abi_annotations_applied: false`).
That ABI pass and a relocatable/link-only check of core + Y700 are still
required before an XNU image. The archive and report are kept outside Git
under `turnipmetal-opd/artifacts/c2-slice-y700-a840/` and
`turnipmetal-opd/logs/c2-slice-y700-a840-*`.

## Still open

- `evidence/phase0/HARDWARE_BASELINE.md` is still absent. The live tree
  resolves the IRQ and window data above and the OPD IDR2/IRQ-list match gives
  confidence in the SMMU geometry, but SMMU NUMCB/NUMSMRG 21/24 and the GPU
  ACTLR readback still need direct OPD confirmation.
- The real A840 CLX operating limits are not available in this checkout. A
  bootable image must generate `A840ClxOpd.h` from a local A6XX catalog; the
  compile-only protocol fixture is not hardware data.
- The runtime AOP catalog code compiles in the Y700 gate, but the final boot
  arg/backend still needs to set `baldur-gpu-db=1` and call
  `A840Catalog::load()`.
- The Y700 A840 static archive is compile-only. The C-ABI ptrauth annotations
  for its C kit headers, a combined core + Y700 relocatable/link-only gate,
  and the final XNU link are still outstanding.
- The Y700 `A840Platform` needs its Provider services. The user chose the full
  Y700 GPU platform, so `XNU_DEPS.md` lists the XNU RPMh/QMP/shared-word
  dependencies to port; the exact minimal set is not verified yet.
- The first static KMD needs an OPD bootstrap (in place of the Y700 native
  kext matching/setProperties path) and must make sure `GpuStart` has one
  owner: the Y700 platform or OPD's runtime accelerator, not both.
