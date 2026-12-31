# Y700 A840 4K TurnipMetal-only kernel profile

This is an opt-in host profile for the Y700 A840 hardware stack on OPD2513. It
uses 4 KiB XNU pages, disables the old Adreno740/NativeMetal KMD, and links the
Y700 TurnipMetal core, display surface-fence provider and legacy compatibility
archive. The repository root `board.toml` and
`configs/iceland_macos_defconfig` remain on the default 16 KiB NativeMetal
route; the 16 KiB image and fusion experiments stay as the fallback.

The profile is a kernel candidate builder, not a bootable image builder:
`payload.runtime.gpu_addon` is still false, and this profile does not pack a
payload, GPU addon or `boot.img`. No command here accesses the tablet, uses
`adb`/`fastboot`, or writes `boot_a` or `/data/adb/macos`.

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

The compatibility archive's 17 old C2/NativeMetal hooks are inactive: OPD
thermal leveling sees no GPU temperature, and the Y700 GPU heat input
(`gHeatMilliC`) is still unwired. Do not treat this kernel candidate as a
finished thermal/power policy. A full host GPU addon, payload and boot image
are still to be built, and any device validation requires explicit user
approval first. See `package/turnipmetal/y700/PORTING.md` for the full porting
state and evidence.
