# Y700 A840 4K TurnipMetal-only host profile

This is an opt-in host profile for the Y700 A840 hardware stack on OPD2513. It
uses 4 KiB XNU pages, disables the old Adreno740/NativeMetal KMD, and links the
Y700 TurnipMetal core, display surface-fence provider and legacy compatibility
archive. The repository root `board.toml` and
`configs/iceland_macos_defconfig` remain on the default 16 KiB NativeMetal
route; the 16 KiB image and fusion experiments stay as the fallback.

Two host stages have been exercised:

- the kernel-only stage through `scripts/build-iceland-y700-kernel.py`;
- the full host image stage (payload, firmware, runtime addon, boot image and AVB
  wrapper) through UniXNU's `payload`/`firmware`/`bootimg` steps and
  `scripts/pack-opd2513-bootimg.py`. R41 built the first complete
  TurnipMetal-only host images; R42 rebuilt the kernel and images with the GPU
  TSENS telemetry bridge; R43 added the committed wrapper
  `scripts/build-iceland-y700-full-image.py` for this stage, and R44 exercised
  it end to end to build the current host images.

No build command here accesses the tablet, uses `adb`/`fastboot`, or writes
`boot_a` or `/data/adb/macos`. R41 and R42 are host-only images. R44 was
RAM-booted once (R47) after explicit user approval and failed at the initial
launchd MAC/AMFI check; see [DEVICE_VALIDATION.md](DEVICE_VALIDATION.md). All
image metadata still records `hardware_tested=false`.

Related host-side references:

- [RUNTIME_BASE.md](RUNTIME_BASE.md): the required prebuilt runtime base,
  its preserved 4K OPD provenance, backups, and why a source-built base is
  rejected for this kernel.
- [UEFI_REPRODUCIBILITY.md](UEFI_REPRODUCIBILITY.md): the R42/R44 UEFI FD
  byte-difference analysis.
- [DEVICE_VALIDATION.md](DEVICE_VALIDATION.md): the R47 first-boot result,
  launchd/MAC findings, diagnostics, cleanup/recovery prerequisites and the
  observation checklist.
- [EVIDENCE.md](EVIDENCE.md): host artifact locations, manifests, host-suite
  logs and preserved fallback hashes.
- [y700-4k-debug-workflow.md](../../docs/y700-4k-debug-workflow.md): Mac build /
  Windows debugging split workflow, safety guardrails, `rawdump` capture, SSH
  checks, and R50–R56 triage steps.

## Prerequisites

- A checked-out UniXNU tree with its normal SDK/toolchain inputs. The default
  checkout path is `../UniXNU` beside this repository; use `--core-dir` when it
  differs. The core build needs Python 3.11 or newer (for `tomllib`); this
  repository's builder can be run with any Python 3.11+ interpreter.
- The external generated CLX header. The Linux `a6xx_catalog.c` and generated
  header are never committed. Generate the header from a local catalog:

  ```sh
  python3 package/turnipmetal/opd/y700/gen_clx.py \
    --catalog /path/to/a6xx_catalog.c \
    --output /path/to/A840ClxOpd.h
  ```

  The R39 values came from an excerpt of the public A840 CLX patch, not the
  maintainer's private y38 catalog; compare or regenerate before device use.
- An existing native kernel baseline in the selected output root:

  ```text
  <out-root>/iceland/macos-27.3-26C5035r/iceland_macos/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped
  ```

  The Y700 relocatable link gate uses that file as a symbol reference, not as a
  link input. It must be produced by a previous native kernel build or restored
  from local evidence before the first Y700-profile build in a clean output
  root. The default 16 KiB NativeMetal board/defconfig and fallback images are
  not modified by this profile.
- Optional prebuilt Ath12k objects for the OPD legacy display archive. On the
  Mac mini build host these are outside the repository at
  `<UniXNUBuild>/ath12k-objs`; pass that path with `--ath12k-objs`.
- For a full host image: a Mu-Silicium/UEFI checkout, a preserved Data seed,
  the cached IPSW/OS image, the external TurnipMetal bundle and metadata, the
  gen80200 GPU firmware directory, and the host tools used by UniXNU and the
  packer (`dtc`, `mformat`, `mcopy`, `zstd`, `ipsw`). The optional
  `wrap-opd2513-avb96.py` wrapper is also kept outside this repository.
- The profile sets `payload.runtime.gpu_addon = true` for the full-image stage;
  the kernel-only builder does not invoke the runtime step. A full-image run
  must export `OPD_TURNIPMETAL_BUNDLE` (and `OPD_TURNIPMETAL_METADATA` when
  `TurnipMetal.json` is not beside the bundle) and `OPD_GPU_FIRMWARE_DIR`.
  Without them a native runtime build would produce NativeMetal entries.
  Verify that the final addon has zero `GPUBundles/NativeAdrenoMetal.bundle`
  entries. The R41 full image used the previously built 4K runtime base
  addon/trust as an explicit input so it also kept the ShengAudio HAL entries;
  that base contains NativeMetal entries, and the runtime staging removed all
  of them from the final addon.

## Build

From the repository root:

```sh
python3 scripts/build-iceland-y700-kernel.py \
  --core-dir ../UniXNU \
  --clx-header /absolute/path/A840ClxOpd.h \
  --ath12k-objs /absolute/path/ath12k-objs
```

The example assumes `python3` is version 3.11 or newer. If the host's
`python3` is older, invoke the builder with an explicit 3.11+ interpreter.

The builder:

1. creates a separate Git worktree from the current commit (default:
   `<repo>-y700-4k` beside this repository) and overlays this directory's
   `board.toml` and `configs/iceland_macos_defconfig` there;
2. substitutes the CLX header path and runs UniXNU's `defconfig` and
   `build kernel` against that board;
3. exports the validated direct link inputs:

   ```sh
   XNU_EXTRA_LD_ARCHIVES="-Wl,-force_load,<tree>/build/y700-a840-link/libTurnipMetal-y700-core.a -Wl,-force_load,<tree>/build/y700-a840/libY700A840.a <tree>/build/y700-a840-compat/libY700A840Compat.a"
   ```

Do not replace those inputs with the link gate's `ld -r` combined object. It is
for symbol-closure validation only; in R39 it corrupted the ten IOSurface
adapter branch stubs and XnuPrelink rejected them.

The source checkout is not modified. The builder reads its profile files from
the new worktree's commit; uncommitted source changes are ignored, and the
builder prints a warning if the source checkout is dirty. The selected output
root is shared with a normal build (`<core>/out` by default), so a Y700-profile
build overwrites the kernel artifacts under
`out/iceland/macos-27.3-26C5035r/iceland_macos`; the 16 KiB NativeMetal
fallback images and fusion backups must be kept outside that output directory.
Use `--out DIR` to choose a separate output root, after seeding the baseline
there.

Useful options:

- `--prepare-only` creates the board worktree and checks the overlay without
  building;
- `--board-dir DIR` selects another new worktree path; it must not already
  exist;
- `--target DEBUG|RELEASE` (default `DEBUG`), `-j N` and `--out DIR`;
- `--core-dir DIR` overrides the default sibling `../UniXNU`.

After the build, remove the board worktree with:

```sh
git worktree remove <board-dir>
```

## Full host image (R41)

R43's wrapper automates this stage; the R41 manual sequence below remains the
validated command reference and the provenance of the R41 images.

The kernel-only wrapper above stops after the kernel. A full host image needs
the runtime/payload and firmware stages as well. The R41 image reused the R40
kernel (`60633425...`) and an already-built package, then rebuilt payload and
firmware with the final runtime inputs:

- `BOARD`: the materialized board worktree printed by the kernel builder;
- `CORE`: the UniXNU checkout;
- `UEFI`: the Mu-Silicium checkout;
- `SEED`: the preserved Data seed (`data-seed.dbr`);
- `RUNTIME_BASE`: the prebuilt 4K runtime base addon/trust. The R41 inputs were
  3,572,136 B base addon (SHA-256 `a1786df4...`) and 451,752 B base trust
  (SHA-256 `5a2e21bc...`). That base contains the bootshims and ShengAudio HAL
  entries and NativeMetal GPU entries; the runtime staging below removed all
  NativeMetal GPU entries and installed TurnipMetal. Without `--gpu-addon` and
  `--owner-trust-cache`, UniXNU builds a fresh NativeMetal base from source
  (requiring the NativeMetal/Rust build inputs) before stripping it. That
  source-built-base path cannot be used with the TurnipMetal-only kernel:
  UniXNU's source-addon ABI guard requires a kernel NativeMetal ABI record,
  and this kernel is built with `CONFIG_XNU_NATIVE_ADRENO=n` (R45; see below).
  The base's provenance and backups are in
  [RUNTIME_BASE.md](RUNTIME_BASE.md).

Set the external runtime inputs:

```sh
export OPD_TURNIPMETAL_BUNDLE=/absolute/path/TurnipMetal.bundle
export OPD_TURNIPMETAL_METADATA=/absolute/path/TurnipMetal.json
export OPD_GPU_FIRMWARE_DIR=/absolute/path/gpu-fw
```

Then, with the kernel and package outputs present in the same output root:

```sh
# OUT is a new directory for the packed host images.
OUT=/absolute/path/to/y700-full-image-output
mkdir -p "$OUT"
cd "$CORE"
python3 ./unixnu ipsw fetch -D "$BOARD" --out "$CORE/out" --target DEBUG
python3 ./unixnu build payload firmware -D "$BOARD" --out "$CORE/out" \
  --target DEBUG --uefi "$UEFI" --data-ramdisk "$SEED" \
  --unique-chip-id 25130001 \
  --gpu-addon "$RUNTIME_BASE/base-gpu-addon.bin" \
  --owner-trust-cache "$RUNTIME_BASE/base-owner-trust.bundle"
python3 ./unixnu bootimg -D "$BOARD" --out "$CORE/out" --uefi "$UEFI" --target DEBUG
python3 "$BOARD/scripts/pack-opd2513-bootimg.py" \
  --core "$CORE" --uefi "$UEFI" --board "$BOARD" --target DEBUG \
  --output "$OUT/boot-opd2513-embedded.img"
python3 /absolute/path/to/wrap-opd2513-avb96.py \
  "$OUT/boot-opd2513-embedded.img" "$OUT/boot-macos-opd2513-local.img"
```

On a clean output root, build the kernel and package first. The R41 image
reused the R40 kernel and package; payload/firmware and the boot images were
rebuilt with the final runtime settings. At R41 this stage was manual; R43 adds
the wrapper described below.

R41 checks:

- final addon: 66 entries, 13,644,632 B, zero NativeMetal entries, five
  TurnipMetal entries, three ShengAudio entries, one bootshim, six GPU-firmware
  entries and eleven `apps/` entries; SHA-256 `13cfa8ec...`;
- owner trust: 451,880 B, 7 modules, valid loader format, containing both
  TurnipMetal CDHashes and the `adreno-firmware` helper CDHash;
- runtime reports `gpu_abi=2`, chip `0x44050a31`;
- payload: 200 MiB, SHA-256 `d46ec71a...`, kernel SHA-256 `60633425...`;
- `boot.img`: 210,612,224 B, SHA-256 `807b1874...`;
- embedded boot image: 66,744,320 B, SHA-256 `d04c4065...`, 4096-byte pages;
- 96 MiB AVB image: 100,663,296 B, SHA-256 `a7788b18...`, verified by the AVB
  wrapper;
- the DarwinBoot command line is 991 bytes; both the 210,612,224 B boot image
  and the embedded image size field (212,861,152 B) stay below the 224 MiB
  trailer limit;
- all boot-image metadata records `hardware_tested=false`; no tablet access,
  `adb`/`fastboot`, or `/data/adb/macos` write was performed.

The R41 host suite including `Y700ProfileTest` passed; its log is
`turnipmetal-opd/logs/y700-full-image-host-tests.log` (`PreemptA840Test` remains
skipped for the missing upstream checkout).

The R41 artifacts are preserved under
`turnipmetal-opd/artifacts/y700-4k-full-image-r41/` and on the Mac mini at
`.../UniXNUBuild/backups/y700-4k-full-image-r41/`.

### Boot-argument budget

DarwinBoot rejects a kernel command line longer than 1000 bytes. The original
Y700 profile was 1049 bytes, so the full-image profile drops `no-lc=1` (no
current bootloader/kernel consumer found), `msgbuf=1048576`, `debug=0x14e` and
`opd2513-panic-reboot=1`; the resulting line is 991 bytes. The first three are
diagnostic/buffer-size settings. The last one is not a disable switch: the
kernel source initializes `opd2513-panic-reboot` to 1 when the argument is
absent, so only an explicit `opd2513-panic-reboot=0` disables the PSCI reset.
The R47 panic reset the tablet to Android, matching that default.

The Y700 GPU arguments (`gpu-metal=2`, `gpu-addon=1`, `gpu-bundle-system=1`,
`baldur-gpu-platform=12`, `baldur-gpu-db=1`, `baldur-gpu-idle=300`,
`baldur-gpu-idle-host=1`, `baldur-gpu-irq=1`, `baldur-gpu-active=1`),
`use_contiguous_hint=0`, `interrupt-masked-debug-mode=0`,
`sched_preemption_disable_debug_mode=0`, `window-auto=0`, `-no_slto_panic`,
`-v` and `serial=3` are retained. `tests/Y700ProfileTest.py` enforces the
1000-byte limit and these retained flags.

## R42 GPU TSENS telemetry and full host image

R42 rebuilt the 4K kernel from commit `d8b5737` with the Y700 compatibility
archive's live GPU TSENS bridge, then rebuilt the host images with UniXNU's
`payload`/`firmware`/`bootimg` steps, the packer and the AVB wrapper. It reused
the R41 package and the prebuilt 4K runtime base addon/trust; the runtime and
UEFI firmware were regenerated, so the addon, trust cache and FD hashes differ
from R41. No command here accessed the tablet, used `adb`/`fastboot`, rebooted
the device or wrote `boot_a` or `/data/adb/macos`.

- Kernel: 145,899,520 B, SHA-256
  `1c57eeca1a661f5e60214819cc47b6ff3c10cecdea670a464eef49040724c66d`;
  `mapping_complete=true`, `missing={}`, 817 retained original branches. The
  gate again resolved 464/464 with 0 allowlisted; the filtered core + Y700
  combined object is identical to R40 (`d45900ee...`). The two new TSENS log
  strings are present in the kernel, and the compat archive's hooks after
  `iceland_gpu_telemetry` moved by 0x2b4 bytes.
- `payload.img`: 200 MiB, SHA-256
  `4cc0733b90ba8c2116d37df0c4d4a65d0d13d6a47387df61d5fd9f06307e0a69`,
  containing kernel SHA-256 `1c57eeca...`.
- `boot.img`: 210,608,128 B, SHA-256
  `44176b78c29a1ca40ea30eefcb9bd8aff52e36f1ceb45671e9c824cbfee5a409`,
  header version 4. The UEFI FD SHA-256 is `0a924e84...` (R41 was
  `4f611f14...`); the payload kernel hash is the authoritative XNU identity.
- `boot-opd2513-embedded.img`: 66,744,320 B, SHA-256
  `8533fe4cbbba980af9d70a76bf0133845cbd41f359d6e4f479bf2de48d72dae5`,
  4096-byte pages, internal size field 212,861,152 B.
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
- The kernel command line is still 991 bytes; `baldur-gpu-top` and the old C2
  GPU arguments are absent. All image metadata records `hardware_tested=false`.

The TSENS bridge's behavior and remaining thermal limits are documented in
`package/turnipmetal/y700/PORTING.md`. `baldur-gpu-top` remains off: the
private y38 CLX catalog expected by Y700's `baldur_clx.py` was not found in the
available local or Mac mini checkouts, the command line has no room for the
argument without removing a retained one, and no device validation had run at
that stage.

The R42 evidence is under `turnipmetal-opd/artifacts/y700-4k-full-image-r42/`
and on the Mac mini at `.../UniXNUBuild/backups/y700-4k-full-image-r42/`;
kernel-only evidence is under `turnipmetal-opd/artifacts/y700-4k-kernel-r42/`
and `.../backups/y700-4k-kernel-r42/`. The R42 host suite log is
`turnipmetal-opd/logs/y700-thermal-bridge-host-tests.log`.

## Full-image wrapper (R43)

`scripts/build-iceland-y700-full-image.py` automates the full-image stage
above. It consumes the board worktree and kernel/package outputs produced by
`scripts/build-iceland-y700-kernel.py`; it does not rebuild the kernel. It
requires the same external inputs as the R41/R42 runs (UEFI checkout, seed,
prebuilt runtime base addon/trust, TurnipMetal bundle and metadata, gen80200
firmware directory and the external AVB wrapper).

The wrapper:

- validates that the materialized board is the verified 4K Y700 profile
  (required Y700 GPU boot arguments, `payload.runtime.gpu_addon=true`, the
  4K/NativeMetal-off defconfig and the 1000-byte command-line limit) and that
  `kernel.json` reports a 4096-byte, completely mapped `MH_FILESET`;
- runs `ipsw fetch` (unless `--skip-ipsw-fetch`), `build payload firmware`,
  `bootimg`, `pack-opd2513-bootimg.py` and the 96 MiB AVB wrapper in order,
  using the direct Y700 link archives and runtime environment of the R42 build;
- refuses to overwrite an existing `--out` and fails if the full-image stage
  changes `kernel.macho`;
- collects the images, metadata, addon, owner trust cache, runtime reports and
  a copy of the board profile into the new output directory; verifies hashes
  and sizes, the 224 MiB trailer limit, `hardware_tested=false`, the 991-byte
  command line, the absence of old C2 GPU arguments, zero NativeMetal addon
  entries, the TurnipMetal bundle files and hashes, the ShengAudio and bootshim
  entries, the GPU firmware files and helper, and the owner trust cache's
  loader format with both TurnipMetal CDHashes and the helper CDHash; and
  writes `summary.json` and `SHA256SUMS`;
- is host-only. It never calls `adb`/`fastboot`, never boots or reboots a
  device, and never writes `boot_a` or `/data/adb/macos`. It does not enable
  `baldur-gpu-top`; that stays whatever the materialized profile specifies.

Example (the kernel must already be built, and paths must be absolute without
shell-unsafe characters):

```sh
python3 scripts/build-iceland-y700-full-image.py \
  --core-dir ../UniXNU --board-dir ../opd2513-unixnu-build-y700-4k \
  --out-root ../UniXNU/out --target DEBUG \
  --uefi ../uefi-iceland --seed ../data-seed.dbr \
  --runtime-base ../inputs/y700-runtime-base-4k \
  --turnipmetal-bundle /absolute/path/TurnipMetal.bundle \
  --turnipmetal-metadata /absolute/path/TurnipMetal.json \
  --gpu-firmware-dir ../inputs/gpu-fw \
  --avb-wrapper /absolute/path/wrap-opd2513-avb96.py \
  --out ../dist-y700-r44
```

Use `--dry-run` to validate the inputs and print the commands without building.
The wrapper needs an explicit prebuilt runtime base. A source-built runtime
base is rejected for this TurnipMetal-only kernel by UniXNU's source-addon ABI
guard; R45 confirmed this before any NativeMetal compile or image output. See
the R45 section below.

`tests/Y700FullImageTest.py` is part of `scripts/test-gpu-policy.sh` and covers
the profile/argument guards, command plan, environment, output verification
(including negative cases), summary/checksums (including the normalized OS
build and UEFI commit fields) and a CLI dry-run. The wrapper was also run with
`--dry-run` against the actual R42 board and kernel, and its verifier was run
against the actual R42 full-image evidence; both passed. No new host image was
produced in R43. R44 then ran the wrapper end to end on the Mac mini and built
`dist-y700-r44`; see the R44 section below. The latest host suite log is
`turnipmetal-opd/logs/y700-review-wrapup-host-tests.log`.

After R44, the wrapper summary gained `os_profile`, `os_version`, `os_build`,
`runtime_target`, `uefi_commit` and `uefi_dirty`, plus a path-independent
`normalized` block with OS target/build, kernel args size, base/image/UEFI FD
hashes and UEFI commit/dirty. The missing-base error now names the
`require_adreno_abi` guard. R44's summary predates those fields; its UEFI commit
is preserved in `uefi/uefi-commit.txt` and in [EVIDENCE.md](EVIDENCE.md). A
metadata-only check against the real R44 outputs and UEFI checkout resolved
`os_build=26C5035r`, `uefi_commit=4972f097...` and `uefi_dirty=false`, and
produced the expected `normalized` values without rebuilding the image.

## R44 wrapper-driven full-image rebuild

R44 was the first complete image build driven by
`scripts/build-iceland-y700-full-image.py` (commit `2de3b2c`, wrapper SHA-256
`c3c021a9ad862ccf4921dcb9945aec8a36f2726221edd046a08f20da7354803c`) on the Mac
mini. It ran `ipsw fetch`, rebuilt payload and UEFI firmware, packed `boot.img`
and the embedded image, and built the 96 MiB AVB image. It reused the R42 kernel
and the prebuilt runtime base addon/trust (base addon SHA-256 `a1786df4...`,
base trust SHA-256 `5a2e21bc...`). The run needed no `WORKSPACE_ROOT` or
`ICELAND_ATH12K_OBJS_DIR` environment beyond the toolchain `PATH` and
`DEVELOPER_DIR`. The wrapper's `summary.json` records `hardware_tested=false`,
no device/adb/fastboot/reboot operation and no `boot_a` or `/data/adb/macos`
write.

- Kernel: unchanged R42 image, 145,899,520 B, SHA-256
  `1c57eeca1a661f5e60214819cc47b6ff3c10cecdea670a464eef49040724c66d`;
  `mapping_complete=true` and 817 retained original branches.
- `payload.img`: 200 MiB, SHA-256
  `7c060181d381234a688bede7d8abf6046e607232556d5e66f499e800c4a90e23`,
  carrying kernel `1c57eeca...`.
- `boot.img`: 210,612,224 B, SHA-256
  `a2f1053940f697d8e7aa38d28116952c8ce2998d5d7f764a22dc0f8a10a54ad2`,
  header version 4. The regenerated UEFI FD SHA-256 is
  `6785ee7ec9c9874161ce5bcbf0ff03d0fe85498fff8e7380c4c7ed04a3001b37` (R42:
  `0a924e84...`), so payload/boot/embedded/AVB hashes differ from R42 while the
  kernel, addon and trust hashes are unchanged.
- `boot-opd2513-embedded.img`: 66,748,416 B, SHA-256
  `ed4c1b6ca415719e5945afd338d61adba6a4c52a78dd62b29f7048d46e6861f7`,
  4096-byte pages, internal size field 212,861,152 B.
- `boot-macos-opd2513-local.img`: 100,663,296 B (96 MiB AVB), SHA-256
  `074ae072a6c4c6204a1a14ac561977dafbc0505f8dc9472ed3ee008541673182`.
- Addon and trust are byte-identical to R42: 66 entries / 13,644,624 B, SHA-256
  `03761f2fc48f39a6d0f117ead2c86ee7b4ac33092a925dc6414b55710f2b6112`,
  zero NativeMetal; owner trust 451,932 B, 8 modules / 18,821 CDHashes,
  SHA-256 `ea4b4bde2015ff8dbf83138c9271f3b910db1b2da1d98834827cf5fbeea692fa`,
  with both TurnipMetal CDHashes and the firmware helper CDHash present.
- The command line remains 991 bytes; `baldur-gpu-top` remains off. The wrapper
  summary SHA-256 is
  `c629c4e75dcdd241bd2aafc61d0d2631360e86c3e82621ac0d4783b624db9735`, the
  output `SHA256SUMS` SHA-256 is
  `f9ded446eac0bd25b4f7135b316e23d1b1540e644c6f63aba8347dc915bb921f`, and the
  wrapper build log is
  `turnipmetal-opd/artifacts/y700-4k-full-image-r44/logs/wrapper-build.log`
  (8,690 B, SHA-256 `7f3bb19f...`).

The R44 evidence is under `turnipmetal-opd/artifacts/y700-4k-full-image-r44/`
and on the Mac mini at `.../UniXNUBuild/backups/y700-4k-full-image-r44/`. R44
was later RAM-booted once (R47) after explicit user approval; that attempt
failed at the launchd MAC/AMFI check (see below). Any further boot or reboot
requires explicit user approval first.

The R44 UEFI checkout was commit
`4972f097dbd28a88a7480f5cb3e0f20e0a7c6c4d`, with target macOS 27.3 build
`26C5035r`. R42 and R44 used the same UEFI commit; their FD difference is
isolated in [UEFI_REPRODUCIBILITY.md](UEFI_REPRODUCIBILITY.md).

## R47 first RAM boot of R44

R47 was the first device boot of the 4K R44 image. After explicit user approval
the tablet was restarted into the bootloader and R44's embedded image was
loaded with RAM-only `fastboot boot` (`Sending OKAY`, `Booting OKAY`, 1.771 s).
It reached XNU but panicked in `psignal_internal` because initproc/launchd
received a SIGKILL with `OS_REASON_EXEC` / `EXEC_EXIT_REASON_SECURITY_POLICY`;
the matching refusal is the `imgp->ip_mac_return != 0` branch of
`process_signature`. The tablet reset to Android.

The target 26C5035r `/sbin/launchd` CDHash `b779f3ae...` is present in the
target trust cache and the R44 owner trust cache, and the AMFI 26C5035r
`PAGE_SHIFT_CONST` binding is present. The failure is therefore a runtime
AMFI/MAC refusal rather than a missing launchd hash in the trust bundle. No
successful macOS, GPU/Metal, or Maps/thermal result exists. No `fastboot flash`
was used and `boot_a` and `/data/adb/macos` were unchanged.

The command line omits `opd2513-panic-reboot`, which the kernel defaults to 1:
the panic auto-reset is enabled and was observed. Only an explicit `=0` would
disable it. The attempt used the existing `/Library/GPUBundles`; cleanup was
not authorized or performed.

Full details, the rawdump evidence and the next diagnostic options are in
[DEVICE_VALIDATION.md](DEVICE_VALIDATION.md) and
[EVIDENCE.md](EVIDENCE.md).

A host-only R48 follow-up diagnostic image has been built from the same R44
kernel. It removes `kt_fixed_zones=120` and adds `amfi_get_out_of_my_way=1`,
giving a 997-byte command line. It has not been booted and is diagnostic-only.
See [DEVICE_VALIDATION.md](DEVICE_VALIDATION.md) and
[EVIDENCE.md](EVIDENCE.md).

## R45 from-source runtime-base ABI finding

R45 tested a prototype wrapper option that would let UniXNU build the runtime
base from source without an explicit `--gpu-addon`/`--owner-trust-cache`. The
NativeMetal/Rust/Mesa environment check passed, the prototype passed the full
host suite, and a real-environment dry-run passed. The actual build stopped
before any image or base addon was produced:

> `unixnu: The kernel does not match the Adreno ABI used by the source-built GPU addon. Run unixnu build kernel runtime payload with the same OS and Data seed.`

The guard is `scripts/unixnu/kernel.py:require_adreno_abi`, reached from
`scripts/unixnu/cli.py` when no explicit GPU addon is supplied. It requires the
kernel's `adreno_abi_sha256` to match the hash of
`drivers/Adreno740/NativeAdrenoABI.h` (`94c04889...`). The TurnipMetal-only 4K
Y700 kernel is built with `CONFIG_XNU_NATIVE_ADRENO=n`, so its `kernel.json`
has `adreno_abi_sha256=null`; the build is rejected before the NativeMetal
plugin is compiled. Supplying the explicit prebuilt base skips that
source-addon check, and the OPD runtime wrapper still strips every NativeMetal
entry and stages TurnipMetal. R44 remains the latest host candidate.

The prototype was not committed; its diff and logs are under
`turnipmetal-opd/artifacts/y700-source-base-r45/` and on the Mac mini at
`.../UniXNUBuild/backups/y700-source-base-r45/` (manifest SHA-256
`12f85b82...`). No device operation was performed.

## Post-R45 host-side wrap-up

This pass did not build a new host image; R44 remains the current host
candidate. It completed the host-only follow-ups:

- preserved the runtime base with its 4K OPD generation scripts/build log and
  created a dedicated archive on the local machine and Mac mini
  ([RUNTIME_BASE.md](RUNTIME_BASE.md));
- isolated the R42/R44 UEFI FD difference to an 8-byte `PcdDxe` CodeView debug
  identifier ([UEFI_REPRODUCIBILITY.md](UEFI_REPRODUCIBILITY.md));
- extended the wrapper summary and explicit-base preflight, with the host suite
  at `turnipmetal-opd/logs/y700-review-wrapup-host-tests.log` and the metadata
  check at `turnipmetal-opd/logs/y700-review-wrapup-wrapper-metadata.log`;
- compiled the device-side cleanup, recovery and first-boot observation
  checklist in [DEVICE_VALIDATION.md](DEVICE_VALIDATION.md), and the backup /
  manifest index in [EVIDENCE.md](EVIDENCE.md).

The R44 summary produced before this pass does not contain the new OS-build /
UEFI-commit fields; its UEFI commit is in the R44 evidence. Device validation
was later approved and attempted once in R47; that first boot failed at
launchd. See [DEVICE_VALIDATION.md](DEVICE_VALIDATION.md). The next diagnostic
boot requires explicit user approval.

## Output and limits

The default output kernel is:

```text
<core>/out/iceland/macos-27.3-26C5035r/iceland_macos/kernel/kernel.macho
```

The builder prints its SHA-256 and the prelink mapping result. The R39 candidate
was 145,883,136 B, SHA-256
`3ebf16d5c6fa6afd5053c352fa03f8d1d1c26f7aaf32afcef37d8a238ac6305c`,
with `mapping_complete=true` and 10/10 IOSurface redirects to
`com.apple.iokit.IOSurface`.

The tracked profile builder was exercised on the Mac mini at commit `7c05fbe`.
It rebuilt a 145,883,136 B kernel with SHA-256
`60633425a6650f50f05a8b697c8ba54893e1cb1ae7aa64eb604e387716202b43`; the gate
still resolved 464/464 with 0 allowlisted, `mapping_complete=true`, all 10
generated IOSurface adapters resolved to `com.apple.iokit.IOSurface`, and the
expected symbols and device patches were present. The hash differs from the
R39 candidate, so do not require bitwise identity between builds; compare the
gate, prelink mapping and symbol/patch evidence. The R40 rebuild is preserved
under `y700-4k-kernel-r40-profile` in the host backups and the local
`turnipmetal-opd/artifacts/` evidence.

The compatibility archive's 17 retired C2/NativeMetal hooks remain defined.
Sixteen remain inactive; `iceland_gpu_telemetry` now maps live.dts
`tsens5@0x0c22e000` and reports the hottest valid GPU sensor as deci-C to OPD
thermal leveling and the battery probe, and feeds the Y700 idle top's
`baldur_gpu_heat` input at up to 1 Hz. The top remains off because the private
y38 CLX limits are not verified and no successful device validation has run.
The R44 (and
earlier R42) host images contain the R42 kernel, the regenerated
TurnipMetal-only addon, payload and boot images. R44 has one failed RAM-only
first boot (R47) at launchd; no successful device validation has run and the
image metadata still records `hardware_tested=false`. Any further device
validation requires explicit user approval first. See
[DEVICE_VALIDATION.md](DEVICE_VALIDATION.md) and
`package/turnipmetal/y700/PORTING.md` for the full porting state and evidence.
