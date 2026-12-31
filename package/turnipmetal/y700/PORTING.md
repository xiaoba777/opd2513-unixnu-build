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

## Still open

- `evidence/phase0/HARDWARE_BASELINE.md` is still absent. The live tree
  resolves the IRQ and window data above, but the SMMU
  `stream_groups`/`context_banks`/`va_bits`/`ipa_bits`, the GPU ACTLR value
  and the exact GMU/RSCC window convention have not been confirmed against
  OPD.
- The Y700 `A840Windows` layout assumes its own `gmuBase` ordering
  (RSCC below the GMU base). OPD's GMU node starts at 0x03d37000 and its
  RSCC at 0x03d50000; the Y700 assumptions need an OPD adaptation, not a
  copied board header.
- Y700 requires CB ACTLR 0x303. The old OPD GPU boot log reads back 0x301
  after writing 0x303, while OPD's live tree lists `qcom,actlr` value 0x32b
  for the GPU stream IDs. This needs hardware confirmation before a 4K image
  is enabled.
- The Y700 `A840Profile` rail/BCM and CLX inputs are generated from private
  Y700 data. OPD needs its own profile from OPD's AOP command DB, OPPs and
  catalog; Y700's generated profile is not available and must not be used.
- Y700's `A840Platform` is not a standalone SMMU/context library: it owns
  GPU power-up, clocks, ICC/RSC/DRV-2 and the completion/IRQ state machine.
  Using it needs its Provider services and either OPD's own provider adapter
  or the Y700 GPU-power/XNU-lock support. That choice is pending.
- The first static KMD needs an OPD bootstrap (in place of the Y700 native
  kext matching/setProperties path) and must make sure `GpuStart` has one
  owner: the Y700 platform or OPD's runtime accelerator, not both.
