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
from OPD's live AOP command DB at runtime. The AOP profile should not contain
Y700's compiled private `kPower`/`kArcAddress`/`kSh1` values; Y700's
`A840Catalog` comparison must become an OPD runtime AOP decode. The A840 CLX
operating limits come from the local A6XX catalog; the Linux `a6xx_catalog.c`
is GPL-2.0-only and must not be copied into this repo. Generate CLX at build
time from a local catalog, or otherwise keep those values out of Git.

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

Two OPD adaptations remain in the imported code:

- `A840Windows::rscc()` uses `gmuBase` as the RSCC upper bound. On OPD,
  `gmuBase` is 0x3d37000 while the RSCC window is 0x3d50000-0x3d60000, so the
  check must use the `rsccBytes` field added to the generated header instead.
  The GMU register access already uses `gpuBase + 4*dw`; no register address
  changes are needed for the GMU node base.
- The ACTLR evidence was clarified by the imported `A830Regs.h`:
  `A830_SMMU_ACTLR_DEFAULT` is 0x303 and `A830_SMMU_ACTLR_DT` is 0x32b, with
  a note that writing the DT value and requiring exact readback fails. The old
  OPD direct-write readback showed 0x301 after 0x303; use the driver default
  0x303 with the Y700 SMMU kit and check the readback on OPD hardware.

## Still open

- `evidence/phase0/HARDWARE_BASELINE.md` is still absent. The live tree
  resolves the IRQ and window data above and the OPD IDR2/IRQ-list match gives
  confidence in the SMMU geometry, but SMMU NUMCB/NUMSMRG 21/24 and the GPU
  ACTLR readback still need direct OPD confirmation.
- Y700's `A840Profile` also contains CLX limits from the local A6XX catalog.
  OPD needs that generated `kClx` input; it is not committed here. The full
  OPD `Profile.h` wrapper and the runtime AOP catalog are not built yet.
- The imported `A840Windows::rscc()` check still needs the OPD
  `rsccBase + rsccBytes` adaptation; the generated board header supplies the
  field. The full A840 sources need the OPD 4K XNU headers/IOKit include set
  (the board/static-assert headers compile host-side already).
- The Y700 `A840Platform` needs its Provider services. The user chose the full
  Y700 GPU platform, so `XNU_DEPS.md` lists the XNU RPMh/QMP/shared-word
  dependencies to port; the exact minimal set is not verified yet.
- The first static KMD needs an OPD bootstrap (in place of the Y700 native
  kext matching/setProperties path) and must make sure `GpuStart` has one
  owner: the Y700 platform or OPD's runtime accelerator, not both.
