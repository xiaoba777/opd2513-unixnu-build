# Y700 A840 stack to OPD 4K XNU: port plan

Status 2027-01-01 (R45). Source tree: Y700 `c542ef4`; TurnipMetal core `20f5184`
plus the OPD surface-wait additions in `package/turnipmetal/kernel/`. The R42 4K
Y700 kernel and the R44 full host boot images are the latest built images; no
device validation has run. R42 added the live GPU TSENS bridge, R43 added the
committed full-image wrapper, and R44 ran it end to end. R45 confirmed that
UniXNU's source-addon ABI guard rejects a from-source runtime base for this
TurnipMetal-only kernel.

## First 4K link: static, not a native kext

The first OPD 4K Y700 image statically links the Y700 GPU hardware layer.
OPD's runtime `A840TurnipAccelerator` (`opd/A840TurnipAccelerator.cpp`, which
registers the `AGXAccelerator` OS class name at runtime) and its
`TurnipMetalDisplayProvider` stay; the Y700 native-kext JSON/vtable/accelerator
and the old compile-time `AGXAccelerator` class are not part of the image.
OPD's board/display support and the 16 KiB NativeMetal fallback stay unchanged.

The R39 candidate is a single prelinked MH_FILESET `kernel.macho`: the rebuilt
native kernel entry plus retained Apple kexts, including
`com.apple.iokit.IOSurface`. It contains the Y700 static GPU layer; the old C2
`_iceland_adreno840_probe` and old compile-time `AGXAccelerator` class are
absent. It has no separate Y700 GPU kext payload. The Y700 link is into the
native kernel entry, not a loadable Y700 kext. Calls from that entry to a
retained kext use XnuPrelink `N_ABS .original` adapter stubs; the 10 IOSurface
methods use that mechanism and were retargeted by the final prelink (below).

Not linked into the kernel entry:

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
- The conflicting symbols of the old OPD ArmSmmu4K kit from the C2 path. The
  Y700 A840 context uses the new `ArmSmmu4KProgram`, `ArmSmmu4KContext` and
  `ArmSmmu4KPaged` objects from `package/turnipmetal/kernel/ArmSmmu4K`; the
  link gate keeps these. OPD's IrisMmu video driver still needs the upstream
  4K Live/Program API, so a separate compatibility archive compiles those
  three source files with three colliding names renamed (below).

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
no unresolved symbols; the R39 final kernel link and prelink include this
stack (see above).

## Final 4K Y700 kernel candidate (R39)

R39 produced the first full 4K Y700 kernel link and prelink. This is a host
kernel candidate, not a complete boot image: no host payload, `boot.img`, GPU
addon, trust cache or runtime image has been built from it, and no device was
touched.

- Kernel: `.../out/iceland/macos-27.3-26C5035r/iceland_macos/kernel/kernel.macho`,
  145,883,136 B, SHA-256
  `3ebf16d5c6fa6afd5053c352fa03f8d1d1c26f7aaf32afcef37d8a238ac6305c`;
  MH_FILESET, page size 4096.
- Prelink: `kernel.json` reports `mapping_complete=true`, `missing={}` and
  `allow_missing=false`; all **10/10** IOSurface `.original` redirects target
  `com.apple.iokit.IOSurface`; 817 native original branches are retained. The
  prelink input `mach.development.bcm2837.unstripped.noctf` has SHA-256
  `a9118683d687b72df2972f66e9d22b6f6f41af79ad0b7512527f49404d758cc6`.
- Symbols: `_baldur_gpu_probe`, `a840::A840TurnipAcceleratorPublish`,
  `A840TurnipAcceleratorPublished`, `GpuStart`, `_sm8750_qmp_owner` and
  `_sm8750_rpmh_drv2_owner` are present; the old C2
  `_iceland_adreno840_probe` and compile-time `AGXAccelerator` class symbols
  are absent. The runtime A840 accelerator registers the AGXAccelerator class
  name at runtime.
- Device patches: the compiled `iceland_cpuidle.c` contains the
  `iceland_cpuidle_hold_mask` check, and the compiled `kern_exec.c` accepts
  `/Library/GPUBundles/TurnipMetal.bundle/Contents/Info.plist` in the GPU
  addon probe.
- Archives: TurnipMetal core 25 objects / 1,604,928 B; bootable Y700 A840
  46 objects / 3,916,176 B, CLX header SHA-256
  `c591274a1ea369a5b3654ddceb3b496d97d8a2db21f198c41b438267f4c84fd9`;
  legacy compat 4 objects / 123,704 B; OPD Y700 display archive 14,442,024 B,
  SHA-256
  `0d9dc7e09c529589d4a6e604fac015296c2ebf29ef028c14b8fab23b1e0b830c`,
  built with `--y700-gpu --output-dir build/native-legacy-display`.
- Link gate: 20 of 25 core objects selected + 46 Y700 objects = 66; 464
  undefined, 464 resolved against the baseline kernel (SHA-256
  `34eb6a402292b6b2016af592f75eb3d1ccab0564b92ba0c64e60a3c2ca4c25ff`,
  symbol reference only), 0 not in the baseline, 0 allowlisted; bootable
  required and present; only `core/A840TurnipAccelerator.o` calls `GpuStart`.
  The gate's combined object is 886,956 B, SHA-256
  `d45900ee70ccb1da7bb625dd6ccd828be83673df11bef0fb3887deeea24dae2d`.

At the time of the R39 build the host worktree was based on `989c752` with these
profile overlays uncommitted (saved in evidence `profile/`):

- `configs/iceland_macos_defconfig`: 4K (`CONFIG_XNU_ARM64_16K_PAGES=n`) and
  `CONFIG_XNU_NATIVE_ADRENO=n`; no `ICELAND_VM16K` compile flag.
- `board.toml` archives, in order: Y700 legacy display
  (`--y700-gpu --output-dir build/native-legacy-display`), TurnipMetal core
  (`--compile-only`), bootable Y700 (`--bootable --clx-header
  /Users/xiao/Documents/unixnu-opd2513/inputs/y700-clx/A840ClxOpd.h`), Y700
  link gate (`--link-only --require-bootable`), compat builder, and
  `prepare-iceland-y700-link.py` last. The old C2 GPU archive and
  `iceland-gpu-dcvs` target are removed. The first GPU boot-argument profile is
  already in `payload.kernel_args`, with the old C2 arguments removed;
  `payload.runtime.gpu_addon` is still `false`.
- `run-y700-final-kernel.sh` sets the final link inputs:

```sh
XNU_EXTRA_LD_ARCHIVES="-Wl,-force_load,$TREE/build/y700-a840-link/libTurnipMetal-y700-core.a -Wl,-force_load,$TREE/build/y700-a840/libY700A840.a $TREE/build/y700-a840-compat/libY700A840Compat.a"
```

These two overlays are now tracked under `profiles/y700-4k/`.
`scripts/build-iceland-y700-kernel.py` materializes them in a separate board
worktree and runs the kernel build; the root `board.toml` and
`configs/iceland_macos_defconfig` remain the default 16 KiB NativeMetal route.
The external CLX header path is injected through `--clx-header`, and the sample
build is documented in `profiles/y700-4k/README.md`.

**Final-link rule.** Do not pass the gate's `ld -r` combined object
(`build/y700-a840-link/libTurnipMetalY700A840.o`) to the final XNU link. In
R39 its 10 IOSurface adapter stubs lost their branch immediates and the final
link resolved them to a common unrelated target, which XnuPrelink rejected
(`Original stub disagrees with absolute symbol`). Directly force-loading the
filtered core and Y700 archives (with the compat archive) fixed the prelink.
The combined object remains a symbol-closure gate only.

The gate needs an existing native kernel as a symbol baseline. Do not delete
`build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837*` before
the gate. `scripts/prepare-iceland-y700-link.py` removes the previous link
outputs after the gate so that the final XNU link is rebuilt.

The R39 gate baseline was the previous 4K prelink output
(`mach...unstripped`, SHA-256 `34eb6a40...`); the final prelink input has
SHA-256 `a9118683...` and the final prelinked kernel has SHA-256 `3ebf16d5...`.
The complete final evidence is under
`/Users/xiao/Documents/turnipmetal-opd/artifacts/y700-4k-kernel-final/` and
on the Mac mini at
`/Users/xiao/Documents/unixnu-opd2513/UniXNUBuild/backups/y700-4k-kernel-final-20261231/`.
The host-suite log for the R41 profile update is
`turnipmetal-opd/logs/y700-full-image-host-tests.log`.

R40 exercised the checked-in profile builder at commit `7c05fbe`:
`scripts/build-iceland-y700-kernel.py` materialized the board worktree and
rebuilt the kernel at 145,883,136 B, SHA-256
`60633425a6650f50f05a8b697c8ba54893e1cb1ae7aa64eb604e387716202b43`. The gate
again resolved 464/464 with 0 allowlisted, the prelink reported
`mapping_complete=true` and 10/10 generated IOSurface adapters with owner
`com.apple.iokit.IOSurface`, and the expected symbols and device patches were
present. The R40 evidence is preserved at
`turnipmetal-opd/artifacts/y700-4k-kernel-r40-profile/` and
`.../UniXNUBuild/backups/y700-4k-kernel-r40-profile/`; the R39 candidate
backup remains intact. The two kernel hashes differ, so the build is not
bit-for-bit reproducible across these runs; compare the gate, mapping and
symbol/patch evidence rather than requiring the same SHA-256.

## R41 full host boot images

R41 built the first host boot images that include the Y700 4K kernel, a
TurnipMetal-only GPU/audio/boot-shims addon and the GPU firmware loader. It
reused the R40 kernel and package, rebuilt payload and firmware with the final
runtime profile, and did not touch the tablet.

- `payload.img`: 209,715,200 B, SHA-256
  `d46ec71a251fe67368e9156636f1444a1613caa74b2e1163805410530578ad1a`,
  containing kernel SHA-256 `60633425...`.
- `boot.img`: 210,612,224 B, SHA-256
  `807b18744176c77bc125d488a32672a70fe9a8a1e22d079281e7422f475dac45`,
  header version 4.
- `boot-opd2513-embedded.img`: 66,744,320 B, SHA-256
  `d04c4065a883f20fb5c5d2bff23a0aa71fda1d99e237140f04e0927a6a4fef51`;
  its internal size field is 212,861,152 B.
- `boot-macos-opd2513-local.img`: 100,663,296 B (96 MiB AVB), SHA-256
  `a7788b1882923b1a6cb252f4ccd9f124335e7522acc80827076731f8a4122bc6`.
- GPU addon: 66 entries / 13,644,632 B, SHA-256
  `13cfa8ec38e8d485f2c099533fd49483e19a43563ecb4c5f8718ee98959c26df`;
  zero NativeMetal entries, five TurnipMetal entries, three ShengAudio entries,
  one bootshim and six GPU-firmware entries. Owner trust: 451,880 B, 7 modules,
  SHA-256
  `9420d965f0c4e1b962f67ac5a1da50fc2dbb7863676b9fd6ec33c6c8d8f1e2f5`,
  containing both TurnipMetal CDHashes and the `adreno-firmware` helper
  CDHash.
- The kernel command line is 991 bytes after omitting `no-lc=1`,
  `msgbuf=1048576`, `debug=0x14e` and `opd2513-panic-reboot=1` to satisfy
  DarwinBoot's 1000-byte limit. The nine Y700 GPU arguments,
  `use_contiguous_hint=0`, `interrupt-masked-debug-mode=0`,
  `sched_preemption_disable_debug_mode=0`, `window-auto=0`, `-no_slto_panic`,
  `-v` and `serial=3` are retained. The kernel source defaults
  `opd2513-panic-reboot` to 1 when it is absent; only an explicit `=0` disables
  the PSCI reset. The R47 panic reset the tablet to Android, matching that
  default.
- The boot image is 210,612,224 B and the embedded size field is 212,861,152 B,
  both below the 224 MiB trailer limit. All image metadata records
  `hardware_tested=false`; no `adb`/`fastboot`, device reboot or
  `/data/adb/macos` write was performed.

The full-image run used an explicit prebuilt 4K runtime base addon/trust so the
final image kept the ShengAudio HAL while still stripping all NativeMetal GPU
entries. It used the R40 kernel (the kernel-only wrapper
`scripts/build-iceland-y700-kernel.py` still stops at the kernel); the exact
full-image host command is documented in `profiles/y700-4k/README.md`. The
R41 evidence is under
`turnipmetal-opd/artifacts/y700-4k-full-image-r41/` and
`.../UniXNUBuild/backups/y700-4k-full-image-r41/` (manifest, boot images,
payload, addon, trust, UEFI and logs). The R41 host suite log is
`turnipmetal-opd/logs/y700-full-image-host-tests.log`.

## R42 GPU TSENS bridge and full host images

R42 rebuilt the 4K kernel from commit `d8b5737` with the compat archive's GPU
TSENS bridge and regenerated the runtime/firmware host images. It did not touch
the tablet. The R41 package was reused; the runtime and UEFI firmware were
rebuilt, so the R42 addon, trust cache and firmware FD hashes differ from R41.

- Kernel: 145,899,520 B, SHA-256
  `1c57eeca1a661f5e60214819cc47b6ff3c10cecdea670a464eef49040724c66d`;
  `mapping_complete=true`, `missing={}`, 817 retained original branches. The
  link gate again resolved 464/464 with 0 allowlisted; the filtered core +
  Y700 combined object is identical to R40 (`d45900ee...`). Compat archive:
  201,032 B, SHA-256
  `bc97055d78c955caa51e13b07a855d2f43c6e7199d184f61785c3235c41c73ed`;
  compat source SHA-256
  `d93458d7193e230b2090c5f6958971fc49ccf85b69498234b1bf74cb0201c734`.
  The two new GPU TSENS log strings are present in the kernel.
- `payload.img`: 200 MiB, SHA-256
  `4cc0733b90ba8c2116d37df0c4d4a65d0d13d6a47387df61d5fd9f06307e0a69`,
  containing kernel SHA-256 `1c57eeca...`.
- `boot.img`: 210,608,128 B, SHA-256
  `44176b78c29a1ca40ea30eefcb9bd8aff52e36f1ceb45671e9c824cbfee5a409`,
  header version 4. The UEFI FD SHA-256 is `0a924e84...` (R41 was
  `4f611f14...`); the payload kernel hash is the authoritative XNU identity.
- `boot-opd2513-embedded.img`: 66,744,320 B, SHA-256
  `8533fe4cbbba980af9d70a76bf0133845cbd41f359d6e4f479bf2de48d72dae5`,
  internal size field 212,861,152 B.
- `boot-macos-opd2513-local.img`: 100,663,296 B (96 MiB AVB), SHA-256
  `b57a9a36af3e7faf6d3524f9378f828adee1603defd712653697b334ae14cee0`,
  verified by the AVB wrapper.
- GPU addon: 66 entries / 13,644,624 B, SHA-256
  `03761f2fc48f39a6d0f117ead2c86ee7b4ac33092a925dc6414b55710f2b6112`;
  zero NativeMetal entries, five TurnipMetal entries, three ShengAudio entries,
  one bootshim, six GPU-firmware entries and eleven `apps/` entries. Owner
  trust: 451,932 B, 8 modules, 18,821 CDHashes, SHA-256
  `ea4b4bde2015ff8dbf83138c9271f3b910db1b2da1d98834827cf5fbeea692fa`,
  valid loader format; both TurnipMetal CDHashes and the `adreno-firmware`
  helper CDHash `4501acfd...` are present.
- `payload.kernel_args` is 991 bytes; no `baldur-gpu-top` or old C2 GPU
  arguments. All image metadata records `hardware_tested=false`; no
  `adb`/`fastboot`, device reboot or `/data/adb/macos` write was performed.

The R42 evidence is under `turnipmetal-opd/artifacts/y700-4k-full-image-r42/`
and `.../UniXNUBuild/backups/y700-4k-full-image-r42/`; kernel-only evidence is
under `turnipmetal-opd/artifacts/y700-4k-kernel-r42/` and
`.../UniXNUBuild/backups/y700-4k-kernel-r42/`. The R42 host suite log is
`turnipmetal-opd/logs/y700-thermal-bridge-host-tests.log`.

The R44 evidence is under `turnipmetal-opd/artifacts/y700-4k-full-image-r44/`
and `.../UniXNUBuild/backups/y700-4k-full-image-r44/`; its wrapper build log is
`turnipmetal-opd/artifacts/y700-4k-full-image-r44/logs/wrapper-build.log`.

## R43 full-image wrapper

R43 adds `scripts/build-iceland-y700-full-image.py`, which wraps the full-image
stages validated in R41/R42: `ipsw fetch`, `build payload firmware`, `bootimg`,
`pack-opd2513-bootimg.py` and the 96 MiB AVB wrapper. It consumes the
materialized 4K Y700 board and the kernel/package outputs of
`scripts/build-iceland-y700-kernel.py`; it does not rebuild the kernel and does
not support a from-source runtime base. UniXNU's source-GPU-addon guard
requires the kernel's NativeMetal ABI record, which this TurnipMetal-only
kernel does not carry (R45; see below).

The wrapper rejects the default 16 KiB/NativeMetal board, a non-4096 or
incompletely mapped kernel, an existing output directory and an unexpected
kernel change. It verifies hashes and sizes, the 224 MiB trailer limit,
`hardware_tested=false`, the 991-byte command line, the absence of old C2 GPU
arguments, zero NativeMetal addon entries, the TurnipMetal bundle files and
hashes, the ShengAudio and bootshim entries, the GPU firmware files and helper,
and the owner trust cache's loader format with both TurnipMetal CDHashes and the
helper CDHash. It writes `summary.json` and `SHA256SUMS` in the new output
directory. It is host-only and never calls `adb`/`fastboot` or touches a device.

Host validation: `tests/Y700FullImageTest.py` is included in
`scripts/test-gpu-policy.sh`; `--dry-run` was run against the actual R42 board
and kernel, and the verifier was run against the actual R42 full-image
evidence. Both passed. R44 then ran the wrapper end to end on the Mac mini and
built `dist-y700-r44`, reusing the R42 kernel and addon/trust with a regenerated
UEFI FD; R44 is now the latest host image. The R43 host suite log is
`turnipmetal-opd/logs/y700-full-image-wrapper-host-tests.log`.

## R45 runtime-base ABI finding

R45 tested the no-base path for the full-image wrapper. The NativeMetal/Rust/
Mesa host environment check, the prototype host suite and a real-environment
dry-run passed, but the build failed at
`scripts/unixnu/kernel.py:require_adreno_abi`: a source-built NativeMetal GPU
addon requires `kernel.json` `adreno_abi_sha256` to match
`drivers/Adreno740/NativeAdrenoABI.h` (`94c04889...`), while the
TurnipMetal-only 4K kernel has `adreno_abi_sha256=null`
(`CONFIG_XNU_NATIVE_ADRENO=n`). An explicit prebuilt base skips that
source-addon guard; the runtime still strips all NativeMetal entries. The
wrapper therefore keeps requiring an explicit prebuilt base, and R44 remains
the latest image. Evidence:
`turnipmetal-opd/artifacts/y700-source-base-r45/` and
`.../UniXNUBuild/backups/y700-source-base-r45/`. The base provenance and backup
archive are in `profiles/y700-4k/RUNTIME_BASE.md`; the R42/R44 UEFI FD
reproducibility analysis is in
`profiles/y700-4k/UEFI_REPRODUCIBILITY.md`. The wrapper now records the OS
build/UEFI commit/dirty state in its summary and rejects a missing explicit
base with the ABI-guard reason. No device was touched.

## Legacy GPU/SMMU compatibility archive

The R39 final kernel also links
`build/y700-a840-compat/libY700A840Compat.a`, built by
`package/build-iceland-y700-compat.py` from 4 objects:

- the upstream `ArmSmmu4KContext.c`, `ArmSmmu4KProgram.c` and
  `ArmSmmu4KLive.c` sources, with
  `ArmSmmu4KEncodeContext`, `ArmSmmu4KSyncContextTlb` and
  `ArmSmmu4KSyncContextTlbPages` renamed to their `ArmSmmu4KLegacy*` names so
  they coexist with the new Y700 kit;
- `package/turnipmetal/opd/compat/IcelandLegacyGpuCompat.cpp`, which defines
  the 17 retired C2/NativeMetal hooks that XNU still references from OPD
  display/power code. The retired C2 DCVS and NativeMetal paths remain
  inactive, but one hook now carries live data:
  - `iceland_gpu_telemetry` maps OPD2513 live.dts `tsens5@0x0c22e000` (12
    sensors; `gpuss-0..gpuss-10` at indices 0..10 and DDR at index 11) and
    reports the hottest valid signed-12-bit deci-C word in output slot 3; the
    other five slots stay zero. Mapping/read failure reports -1000, which OPD's
    existing `>0 && <1500` filter treats as absent. The same sample calls
    `baldur_gpu_heat()` with milli-C, uptime milliseconds and the battery
    42.0 C limit (2 C hysteresis) at most once per second.
  - `iceland_gpu_policy_telemetry` reports zeros; `iceland_gpu_panel_sample`,
    `iceland_gpu_limit_status` and `iceland_gpu_real_mhz` return zero;
    `iceland_gpu_sleep`, `iceland_gpu_input_boost` and
    `iceland_gpu_display_latched` are no-ops.
  - `native_adreno_fences`, `native_adreno_fences_detail` and
    `native_adreno_surface_fence` return false; the old NativeMetal display
    watch/wake hooks and `native_gpu_trace_*` are disabled.
  - OPD thermal leveling and the battery probe now receive the live GPU
    temperature through their existing weak hooks; the absent-input fallback
    still applies if the TSENS mapping or read fails. The Y700 idle top's GPU
    heat input is now fed, but `baldur-gpu-top` remains off: the CLX limits
    come from the public A840 patch excerpt and have not been checked against
    the private y38 catalog, and no successful device validation has run. The
    old C2 DCVS/boost/sleep/fence paths are not active in this route.

`package/IcelandLegacyDisplayProbe.cpp` makes the optional old
`iceland_adreno840_irq_diag` call a weak import and guards it. The final XNU
link cannot leave even weak imports unresolved, so the compat archive also
defines all 17 hooks. The contract is checked by
`tests/Y700CompatContractTest.py`.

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

Final R39 result: 20 selected core objects + 46 Y700 objects = **66 objects**;
combined object 886,956 bytes, SHA-256
`d45900ee70ccb1da7bb625dd6ccd828be83673df11bef0fb3887deeea24dae2d`. (The
gate rebuilds its filtered-core archive on each run, so the report records the
combined object's per-run SHA-256.) `ld -r` is clean: no warnings (including
arm64e ABI mismatches), no duplicate strong symbols. The combined object has
464 undefined symbols; all 464 are defined by the baseline kernel image, and 0
are not. `LINK_UNRESOLVED.txt` is empty; 0 are unexpected and 0 allowlist
entries are stale.
The only `GpuStart` caller among the selected objects is
`core/A840TurnipAccelerator.o`.

The R39 final bootable pass used the generated CLX header and has the same
66-object and 464/464/0 counts. With `--require-bootable` the gate refuses a
Y700 archive built from the protocol fixture; the final Y700 archive has 46
objects, 3,916,176 B and CLX header SHA-256
`c591274a1ea369a5b3654ddceb3b496d97d8a2db21f198c41b438267f4c84fd9`.
Compile-only evidence is retained under
`turnipmetal-opd/artifacts/c2-slice-y700-a840*/` and
`turnipmetal-opd/logs/c2-slice-y700-a840*`; bootable evidence is under
`turnipmetal-opd/artifacts/y700-a840-bootable*/` and
`turnipmetal-opd/logs/y700-a840-bootable-*`; full-kernel evidence is under
`turnipmetal-opd/artifacts/y700-4k-kernel-final/`.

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
new patch is in the device series and is built into the R39 final kernel; the
compiled `.cache/xnu-work/osfmk/arm64/iceland_cpuidle.c` contains the hold-mask
load/check. `tests/CpuIdleBridgeTest.cpp` checks the reference count, eight-slot
exhaustion and invalid releases.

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
`__TEXT_EXEC` segment. The link gate passes with the adapters selected, and the
R39 final Y700 XnuPrelink succeeded: `kernel.json` reports 10/10 targets owned
by `com.apple.iokit.IOSurface`, 817 native original branches and
`mapping_complete=true`. The host test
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
The final build rebuilt the OPD Y700 display archive with these changes
(14,442,024 B, SHA-256
`0d9dc7e09c529589d4a6e604fac015296c2ebf29ef028c14b8fab23b1e0b830c`); the
R39 final link includes it with the core owner-word objects. The display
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

The gate's baseline symbol reference is the previous 4K prelink output
`build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped`
(R39 gate SHA-256
`34eb6a402292b6b2016af592f75eb3d1ccab0564b92ba0c64e60a3c2ca4c25ff`); its role
is symbol lookup only. After the gate,
`scripts/prepare-iceland-y700-link.py` removes the old link outputs so the final
XNU relink runs against the freshly built archives. The R39 final candidate and
its prelink are described above. Earlier slice evidence is kept outside Git under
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
R39 final profile uses
`--y700-gpu --output-dir build/native-legacy-display` so build-xnu's
`build/native-legacy-display/` input is the Y700-probe archive. The final kernel
link includes that archive.

## GPU boot arguments

The first static profile is `../opd/y700/gpu-bootargs-first.txt`; the argument
rationale, deferred options and combination rules are in
`../opd/y700/BOOT_ARGS.md`. It enables the Y700 platform (level 12), the OPD
AOP database, the idle worker, host bandwidth votes, the completion interrupt
and the active row, plus `gpu-metal=2` for the OPD TurnipMetal display
provider and `gpu-addon=1 gpu-bundle-system=1` for the GPU addon that delivers
TurnipMetal.bundle. It refuses `fb-gpu=1`, the old C2 display GPU hand-off.
`package/check-baldur-bootargs.py` checks the source-level combinations, and
the Y700 compile gate runs it against the profile. The R42 full-image profile
keeps these arguments in `payload.kernel_args` and removes the old C2 arguments
(`iceland-gpu=11`, `gpu-metal=1`, `fb-gpu=1`). Its `payload.runtime.gpu_addon` is
true for the runtime stage, and the R42/R44 host images were built with the
TurnipMetal and GPU-firmware environment variables set. Four base arguments were
removed to fit DarwinBoot's 1000-byte command-line limit (see
`../opd/y700/BOOT_ARGS.md`); the GPU arguments, `use_contiguous_hint=0`, the
machine-timeout debug-mode disables, `-v` and `serial=3` remain. `boot_a` was not
touched; the 16 KiB fallback keeps its own command line.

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
4K `kern_exec.c` in a dry run, and the R39 final kernel was built with the
device series; its compiled `kern_exec.c` accepts the TurnipMetal bundle probe.
Without the patch a TurnipMetal-only addon never reaches stage 5 and
`gpu-bundle-system=1` has no effect; the patched behavior still needs a device
boot. The apply log is
`turnipmetal-opd/logs/y700-turnipmetal-gpu-addon-probe.log`.

The same device series now includes
`patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch` directly after
`iceland-psci-cpuidle.patch`. The base OPD PSCI patch stored
`iceland_cpuidle_hold_mask` but `iceland_cpuidle_enter` never checked it, so
`armcpu_psci_idle_hold` did not affect CPU idle. The new patch makes the idle
entry fall through to WFI while any hold bit is set; the Y700
`CpuIdleBridge.o` and the OPD USB hold rely on it. It applied and reverse-applied
cleanly on a copy of the current 4K `iceland_cpuidle.c`, and the R39 final kernel
was built with the device series; its compiled `iceland_cpuidle.c` contains the
hold-mask check. The apply log is
`turnipmetal-opd/logs/y700-cpuidle-hold-mask-patch.log`.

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
Git. The R41, R42 and R44 host images used this path with `OPD_GPU_FIRMWARE_DIR`.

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
the missing upstream checkout. The latest full-suite log is
`turnipmetal-opd/logs/y700-review-wrapup-host-tests.log`; it includes the
A840 CLX extraction test, `Y700CompatContractTest`, `Y700ProfileTest` and
`Y700FullImageTest`. The R42 kernel and the R44 host image contain the
regenerated addon and firmware chain; the image includes the 25-object core
archive, the 46-object Y700 archive, the 4-object compat archive and the
rebuilt display archive (see the candidate, R41, R42 and R44 sections above).
No device boot has run: `BaldurGpu` service registration, the
root IORegistry property set, launchd execution from Data and the platform's
firmware preparation still need device validation.

## Still open

- The R39 Y700 profile overlays are checked in as `profiles/y700-4k/`; the R42
  full-image profile adds the 991-byte boot argument set and
  `payload.runtime.gpu_addon=true`. `scripts/build-iceland-y700-kernel.py` builds
  the kernel in a separate board worktree while the 16 KiB NativeMetal default
  stays untouched. The R42 host boot images and the R44 wrapper-driven host
  images are built, and the R43 full-image wrapper is committed and host-tested;
  device validation remains, and the Y700 link gate still needs a native
  kernel baseline under the selected output root.
- `evidence/phase0/HARDWARE_BASELINE.md` is still absent. The live tree
  resolves the IRQ and window data above and the OPD IDR2/IRQ-list match gives
  confidence in the SMMU geometry, but SMMU NUMCB/NUMSMRG 21/24 and the GPU
  ACTLR readback still need direct OPD confirmation.
- The A840 CLX generator `package/turnipmetal/opd/y700/gen_clx.py` and the
  archive builder's `--bootable --clx-header` mode are now in place; the R42
  kernel was built with this bootable archive and its prelink is complete. The
  local catalog excerpt came from the public A840 CLX patch and is kept outside
  Git; the private y38 catalog expected by Y700's
  `tools/build-support/baldur_clx.py` was not found in the available local or
  Mac mini checkouts (`private/` is absent and no `a6xx_catalog.c` was found),
  so that comparison remains open. If the private catalog is provided,
  regenerate the header and rebuild. Device validation remains; the host
  prelink input came from the 4K compile record and emitted a page-4096
  MH_FILESET, but a device boot is still the first real page-size check.
- The runtime AOP catalog code compiles in the Y700 gate, the boot profile
  sets `baldur-gpu-db=1`, and the included `BaldurGpu::prepare` calls
  `A840Catalog::load()`. The runtime wrapper can now stage the firmware helper
  and images (above); the service and delivery still need a device boot.
- The R42 kernel link/prelink and the R44 host boot images are complete (see
  above), including the Y700 display archive, the core owner-word objects, the
  legacy compat archive and the TurnipMetal-only addon. The shared QMP/RPMh lock
  integration and the Y700 GPU stack still need a device boot;
  `LINK_UNRESOLVED.txt` must remain empty. The compat archive now bridges the
  live GPU temperature and GPU heat input; the remaining legacy GPU hooks and
  the Y700 CPU/GPU thermal policy remain open (see the compatibility section
  above).
- Both device patches are built into the R39, R40 and R42 kernels; the R42/R44
  host images use the R42 kernel (compiled-source checks above). Their runtime effect still
  needs a device boot; future rebuilds must keep the device series applied.
- The Y700 `A840Platform`'s Provider services and its XNU RPMh/QMP names are
  part of the final link. The names are supplied by the core bridge and OPD's
  shared owner-lock changes rather than Y700's kernel RPMh/QMP patches; the
  GCC/SCM shared words are owned by `SharedWords.cpp` in the static stack.
  Runtime behavior still needs a device boot.
- The first static KMD's level-12 publish now hands the Y700 config to the OPD
  runtime accelerator, and the link gate requires
  `core/A840TurnipAccelerator.o` to be the only `GpuStart` caller. `GpuStart`
  also returns `kIOReturnBusy` on a repeated or concurrent start. The static
  archive now includes the Y700 firmware/platform service (`BaldurGpu.cpp`) and
  exports `baldur_gpu_probe()`. The display gate now has an opt-in
  `--y700-gpu` mode that selects `baldur_gpu_probe` and writes its own archive;
  the default display archive still calls the old C2 probe. The R42 kernel and
  the R42/R44 host images use the Y700 display archive and link the Y700 and core
  archives; the level-12 handoff and `baldur_gpu_probe` are present.
  The OPD-adapted firmware helper is staged by the runtime wrapper when
  `OPD_GPU_FIRMWARE_DIR` is set; the R42/R44 host addon contains the helper and four
  firmware images. Device delivery still needs a boot test.
- The external TurnipMetal plugin bundle (Turnip, metal2vulkan and the Metal
  front end) is staged by the runtime wrapper when `OPD_TURNIPMETAL_BUNDLE` is
  set, as above, but the bundle itself is still not vendored here and the
  plugin/compiler loading through the addon union is not device-validated.
  The R42 kernel has the addon-probe patch and the R42/R44 host addon has five
  TurnipMetal entries and zero NativeMetal entries. Any future full image must
  set `OPD_TURNIPMETAL_BUNDLE` and `OPD_GPU_FIRMWARE_DIR` and verify that no
  NativeMetal entry remains.
- The GPU ICC bandwidth constants are Y700 measurements (idle average 4,728,793
  kBps including a 3,728,793 kBps display share; work peak 5,414,400 kBps).
  OPD's 3392x2400@144 panel has about 22% more pixels/s than Y700's
  3040x1904@165 panel; these values need OPD underrun validation or scaling.
  The R42 compat archive (carried into R44) feeds the GPU heat input from
  `tsens5` at up to 1 Hz, so the idle top has a heat guard.
  `baldur-gpu-top` still stays off: the
  CLX limits come from the public A840 patch excerpt and have not been checked
  against the private y38 catalog, and the 991-byte command line has no room
  for the argument without removing another retained one.
- The R41, R42 and R44 host images used a prebuilt 4K runtime base addon/trust to
  keep the ShengAudio HAL, then stripped all NativeMetal entries. A from-source
  runtime base is not usable for this TurnipMetal-only kernel: UniXNU's
  source-addon ABI guard rejects it (R45). The R42 runtime and UEFI firmware
  were regenerated, so its addon, trust cache and FD hashes differ from R41;
  R44 regenerated the UEFI firmware again, changing the FD and boot-image
  hashes, while its addon and trust cache are identical to R42. The R44 boot
  images record
  `hardware_tested=false`. R44 was later RAM-booted once (R47) with explicit
  approval; the attempt failed at the initial launchd exec with
  `OS_REASON_EXEC`/`SECURITY_POLICY` and returned to Android. The target
  launchd CDHash is present in the trust cache; see
  `profiles/y700-4k/DEVICE_VALIDATION.md`. The kernel defaults
  `opd2513-panic-reboot` to 1 when absent; only an explicit `=0` disables the
  PSCI reset, and the R47 panic reset the tablet as that default implies. Any
  further device boot requires explicit user approval.
- The R44 host `payload.img` is 200 MiB, `boot.img` is 210,612,224 B and the
  embedded image size field is 212,861,152 B (R42: 210,608,128 B), all below
  OPD2513P's 224 MiB trailer limit. Future payload increases must be rechecked.
- The GPU boot-argument profile in `../opd/y700/BOOT_ARGS.md` is validated by
  the compile gate and is in the R44 host image's `payload.kernel_args`; its
  full command line is 991 bytes and keeps `gpu-addon=1` and
  `gpu-bundle-system=1`. Future changes must stay within DarwinBoot's 1000-byte
  limit (see `../opd/y700/BOOT_ARGS.md`). `boot_a` was not touched.
