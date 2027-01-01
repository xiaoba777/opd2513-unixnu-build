# Y700 A840 GPU boot arguments for the OPD 4K first link

Status 2027-01-01 (R44). This is the GPU-argument contract for the first static
Y700 link on OPD2513. The R42 host profile has this profile in
`payload.kernel_args` and removes the old C2 GPU arguments (`iceland-gpu=11`,
`gpu-metal=1`, `fb-gpu=1`). The R42 and R44 host boot images were built from
the R42 kernel with this profile and a TurnipMetal-only addon. R44 was later
RAM-booted once (R47) and failed at launchd with
`OS_REASON_EXEC`/`SECURITY_POLICY`; no successful device validation has run.
Future full 4K images must keep this profile on the kernel command line and
keep the old arguments out. The profile's `gpu-metal=2`
replaces mode 1 and selects the OPD TurnipMetal surface-fence provider. The old
C2 GPU-addon flags (`gpu-addon=1`, `gpu-bundle-system=1`) are kept: the GPU
addon delivers `GPUBundles/TurnipMetal.bundle`, and the system union exposes it
under `/System/Library/Extensions`. The R42 and R44 host boot images are recorded in the
host evidence; this repository's committed scripts do not write these arguments
to a device, a boot argument store or `boot_a`. The 16 KiB NativeMetal fallback
keeps its own command line unchanged.

The driver defaults are all off. Without `baldur-gpu-platform` the Y700
platform does not start; if it starts without idle it holds its 826 MHz start
row and the launch bandwidth vote. The rules here mirror the Y700 source at
`c542ef4`: `BaldurGpuWatch.h` (`parts()`), `BaldurGpuIdle.cpp`,
`BaldurGpuPlatform.cpp`, and `A840Catalog.cpp` for the OPD AOP database; the
display provider uses `NativeLegacyDisplay.cpp`'s `gpu-metal=2` selection.

## First static profile

The profile is [gpu-bootargs-first.txt](gpu-bootargs-first.txt):

```text
gpu-metal=2 gpu-addon=1 gpu-bundle-system=1 baldur-gpu-platform=12 baldur-gpu-db=1 baldur-gpu-idle=300 baldur-gpu-idle-host=1 baldur-gpu-irq=1 baldur-gpu-active=1
```

| Argument | What it does | Why in this profile |
| --- | --- | --- |
| `gpu-metal=2` | `NativeLegacyDisplay` selects the OPD TurnipMetal surface-fence provider. Mode 1 or the default keeps the old NativeMetal path. | The TurnipMetal route needs the fixed provider; the old C2 command line's `gpu-metal=1` must be removed rather than kept. |
| `gpu-addon=1` | Installs the boot payload's GPU addon under `/Library/GPUBundles` and enables its owner shader-cache view. | The R42 and R44 host images deliver `GPUBundles/TurnipMetal.bundle` and the GPU firmware helper/images through a 66-entry addon; without it neither the plugin nor the firmware loader is installed. OPD2513's 16 KiB NativeMetal boot uses the same flag. |
| `gpu-bundle-system=1` | Shows the addon bundles as a read-only union over `/System/Library/Extensions` and covers `/Library/GPUBundles` with an empty directory. | `libsystem_sandbox` allows code mapping only from `/System/Library/Extensions` for WebKit's GPU process and replayd. The 16 KiB boot log records the union and reaches WindowServer with NativeMetal; the TurnipMetal plugin and compiler through this view still need device validation. |
| `baldur-gpu-platform=12` | Runs the Y700 platform provider through publish. Level 13 adds the probe report; levels 5-9 are refused. | Without it `platformSteps` returns null. Level 12 is the Y700 daily value; level 13 is only for a probe session. |
| `baldur-gpu-db=1` | `A840Catalog` loads the live OPD AOP command DB (`requested()` requires exactly 1). | OPD's rails/BCMs come from that database; the catalog must load it. |
| `baldur-gpu-idle=300` | Starts the idle worker (300 ms). It drops the GMU row and host bandwidth vote when the GPU has nothing to do. | Y700 daily value. Without it the GPU stays at the start row, which is the overheating pattern the review called out. |
| `baldur-gpu-idle-host=1` | Lets the host bandwidth vote follow the idle worker. | Needed for the low-row/low-bandwidth idle behaviour; requires `baldur-gpu-idle`. |
| `baldur-gpu-irq=1` | Uses the CP completion interrupt for fences instead of polling. | The review asked for it in the default set; it requires `baldur-gpu-idle`. It still needs OPD validation. |
| `baldur-gpu-active=1` | While the GPU works, its row follows load between 461 and 826 MHz. | Reduces power under light work without raising the 826 MHz ceiling; requires `baldur-gpu-idle`. It still needs OPD validation. |

The old C2 command line's `iceland-gpu=11`, `gpu-metal=1` and `fb-gpu=1` are
not part of this profile: `iceland-gpu` is reported as a legacy warning,
`gpu-metal=1` and `fb-gpu` are errors. `fb-gpu=1` is the old C2 display GPU
hand-off; the Y700 TurnipMetal fence provider is selected by `gpu-metal=2`,
and the 16 KiB fallback's `fb-gpu=1` must not be copied here.

The macOS addon-ready probe in the profile patches only accepted NativeMetal's
`Info.plist`, so a TurnipMetal-only addon would stay at `GPUBundles stage 1`
and skip the union. The device patch
`patches/xnu-12377/iceland-turnipmetal-gpu-addon-probe.patch` now also accepts
`TurnipMetal.bundle/Contents/Info.plist`. It is built into the R42 kernel used by
the R42 and R44 host images, whose compiled `kern_exec.c` accepts the TurnipMetal bundle
probe. The runtime behavior still needs device validation.

The Y700 board's daily `data_args` at this commit has platform=12, db=1,
idle=300, idle-host=1, dark-bw=1, restart=20 and `baldur-heat=1`; it does not
have irq/active in that string. This OPD first profile adds irq/active as the
review requested and leaves dark-bw/restart/heat off for the reasons below.
The values are copied from Y700 policy and are not yet OPD-validated.
The R42 compatibility bridge feeds the GPU idle top's `baldur_gpu_heat` input
from `tsens5@0x0c22e000` at up to 1 Hz; `baldur-heat=1` itself still has no
consumer here because the Y700 BaldurCpu/BaldurThermal service is not imported.

## Deferred arguments

| Argument | Why it stays off for the first static profile |
| --- | --- |
| `baldur-gpu-top=MHz` | Goes above the 826 MHz boot row (902/1000/1050/1200 in Y700). It needs idle and a GPU heat input. The R42 compat archive maps `tsens5@0x0c22e000` and feeds `baldur_gpu_heat` at up to 1 Hz, so the idle top now has a heat guard. It stays off because the CLX limits come from the public A840 patch excerpt rather than the private y38 catalog, the 991-byte command line has no room for it without removing a retained argument, and no successful device validation has run. |
| `baldur-gpu-recover=1`, `baldur-gpu-restart=5..600` | Recovery needs the interrupt and a restart value; the first static path leaves automatic recovery off. A reboot-loop policy on OPD needs its own validation. |
| `baldur-gpu-dark-bw=1` | Low bandwidth with the display dark needs idle, idle-host and a display signal that the timing engines are stopped. The OPD display provider's dark/timing wiring is not validated. |
| `baldur-gpu-dark-off=1` | Needs recover, idle-host and dark-bw; it inherits all of their open items. |
| `baldur-gpu-need=1`, `baldur-gpu-storage=1` | Need idle and idle-host. The bandwidth policy still uses Y700 measurements; see the bandwidth note below. |
| `baldur-gpu-rings=2` | Needs the interrupt; one ring is enough for the first bring-up. |
| `baldur-gpu-usb-bw=1/2` | Needs dark-bw and `baldur-usb-rest=1`; the USB rest integration is not part of this first profile. |
| `baldur-heat=1` / BaldurCpu | The Y700 CPU/GPU thermal governor (BaldurCpu) and sensor service (BaldurThermal) are not imported. The R42 compat bridge supplies only the GPU heat input consumed by the idle top; this boot argument has no consumer in this profile. OPD's own CPU thermal leveling remains in force. |
| TurnipMetal userland bundle | Not a boot argument. The runtime wrapper can stage an external prebuilt bundle from `OPD_TURNIPMETAL_BUNDLE` and add its CDHashes to the owner trust cache. The bundle is not vendored in this repository, and its plugin/compiler loading through the addon union is still not validated on OPD. |

## Combination rules

The checker encodes the Y700 source dependencies:

- The profile requires `gpu-metal=2`; mode 1 or the default leaves the
  display on the old NativeMetal path.
- The profile requires `gpu-addon=1` and `gpu-bundle-system=1`; both must be
  exactly 1. They mount the GPU addon and expose its bundles to IOGPU and the
  sandboxed processes.
- `fb-gpu` is refused: it is the retired C2 display GPU hand-off. The old
  `iceland-gpu` is reported as a warning; `gpu-metal=1` is an error.
- `baldur-gpu-irq=1` and `baldur-gpu-active=1` need `baldur-gpu-idle=<ms>`
  with ms > 0.
- `baldur-gpu-idle-host=1` needs the idle worker; `baldur-gpu-dark-bw=1`,
  `baldur-gpu-need=1` and `baldur-gpu-storage=1` need idle and idle-host.
- `baldur-gpu-top` needs idle; the OPD profile leaves it off. The heat input is
  now bridged from `tsens5`, but the private y38 CLX limits are not verified and
  the profile has no command-line room for the argument.
- `baldur-gpu-recover=1` needs `baldur-gpu-irq=1` and
  `baldur-gpu-restart=5..600`; `baldur-gpu-rings=2` needs the interrupt.
- `baldur-gpu-dark-off=1` needs recover, idle-host and dark-bw.
- `baldur-gpu-usb-bw=1` or `2` needs dark-bw and `baldur-usb-rest=1`.
- Platform levels are 0-4 and 10-13; this first profile requires 12 or 13.
  `baldur-gpu-db` must be exactly 1.
- Duplicate GPU arguments are rejected. `iceland-gpu` is reported as a legacy
  warning; `gpu-metal=1` and `fb-gpu` are errors. `gpu-addon` and
  `gpu-bundle-system` are required, not retired.

The driver only logs these missing needs through `parts()` and keeps running.
The OPD compile gate runs the checker against the profile and fails the build
if the profile violates an error rule.

## Command-line budget

DarwinBoot copies the kernel command line into a 1024-byte buffer and rejects
more than 1000 bytes. The Y700 arguments took this profile to 1049 bytes, so
the R42 full-image profile omits `no-lc=1` (no consumer found in the current
bootloader/kernel sources), `msgbuf=1048576`, `debug=0x14e` and
`opd2513-panic-reboot=1`. The resulting line is 991 bytes. The last one is not
a disable switch: the kernel source defaults `opd2513-panic-reboot` to 1 when
the argument is absent, and only an explicit `=0` disables the PSCI reset. The
R47 panic reset the tablet to Android, matching that default. The nine Y700 GPU
arguments, `use_contiguous_hint=0`, `interrupt-masked-debug-mode=0`,
`sched_preemption_disable_debug_mode=0`, `window-auto=0`, `-no_slto_panic`,
`-v` and `serial=3` are retained. `tests/Y700ProfileTest.py` enforces the
1000-byte limit; any new argument must be balanced by removing another one.

## Validation

```sh
python3 package/check-baldur-bootargs.py
python3 package/check-baldur-bootargs.py --file package/turnipmetal/opd/y700/gpu-bootargs-first.txt
python3 package/check-baldur-bootargs.py "gpu-metal=2 gpu-addon=1 gpu-bundle-system=1 baldur-gpu-platform=12 baldur-gpu-db=1 baldur-gpu-idle=300 baldur-gpu-idle-host=1 baldur-gpu-irq=1"
```

The command prints `OK` or `FAILED`, with warnings and errors. The OPD first
profile is validated by `package/build-iceland-y700-a840.py`.

## Outstanding integration

- `GpuStart` now enforces a single owner: the core returns
  `kIOReturnBusy` on a repeated or concurrent start. The OPD runtime
  `AGXAccelerator` is the only owner of the static 4K GPU: the Y700 platform's
  level-12 publish now calls `A840TurnipAcceleratorPublish(device, config)`
  with the rings/space/power configuration and no longer creates
  `NativeAdrenoGpuPublished` or calls `GpuStart`; the link gate enforces this
  per object. The static Y700 archive now includes the firmware/platform
  service (`BaldurGpu.cpp`) and exports `baldur_gpu_probe()`, which registers
  the `BaldurGpu` service when `baldur-gpu-platform` is present. The OPD display
  gate has an opt-in `--y700-gpu` mode that calls `baldur_gpu_probe()` and
  writes its archive to
  `build/native-legacy-display-y700/libNativeLegacyDisplay.late.a`; the default
  display build still calls the old C2 GPU probe. The R42 kernel and the R42/R44 host images
  use the Y700 display archive. The OPD-adapted
  `adreno-firmware` helper and its launchd
  plist are in `package/turnipmetal/opd/y700/firmware/`;
  `scripts/build-opd2513-runtime.py` builds/signs it, verifies and stages the
  four gen80200 files when `OPD_GPU_FIRMWARE_DIR` is set, and adds its CDHash to
  trust. The R42 and R44 host images contain the GPU firmware helper and images in the
  TurnipMetal-only addon; device delivery still needs a boot test.
- The prebuilt Turnip, metal2vulkan and Metal plugin bundle is still not
  vendored. `scripts/build-opd2513-runtime.py` can stage an external bundle
  when `OPD_TURNIPMETAL_BUNDLE` is set: it checks `gpu_abi=2`,
  chip `0x44050a31`, the file hashes and 4 KiB arm64e signatures, strips the
  NativeMetal GPU entries, installs `GPUBundles/TurnipMetal.bundle`, and adds
  the plugin/compiler CDHashes to the owner trust cache. On the real OPD 4K
  runtime addon this removed 314 NativeMetal entries, added 5 TurnipMetal files
  and one trust module, took the addon from 11,952,448 B to 13,492,144 B
  (60 entries), and preserved 55 unrelated entries. A second pass is
  byte-identical and adds no trust module. The R42 kernel and the R42/R44 host images have
  the Y700 display archive, the Y700 A840 archive and
  `iceland-turnipmetal-gpu-addon-probe.patch`. The R42/R44 addon contains five
  TurnipMetal entries and zero NativeMetal entries, so `gpu-bundle-system=1`
  can see the TurnipMetal plugin. Device-side loading of the
  TurnipMetal plugin and compiler through the addon union is still unverified;
  the 16 KiB NativeMetal boot with the same addon/union flags reached
  WindowServer but does not prove the TurnipMetal compiler path. See
  `../../y700/PORTING.md`.
- The R44 host `payload.img` is 200 MiB (`size_mib = 200`), `boot.img` is
  210,612,224 B and the embedded image's internal size field is 212,861,152 B
  (R42 `boot.img`: 210,608,128 B), below OPD2513P's 224 MiB trailer limit. Any
  future payload increase must still be checked against that limit.
- The current ICC bandwidth constants are Y700 measurements (`kIdleAvgKbps`
  4,728,793 including 3,728,793 display; `kWorkPeakKbps` 5,414,400). OPD's
  3392x2400@144 panel has about 22% more pixels/s than Y700's
  3040x1904@165 panel. They need OPD measurement or underrun validation.
- The A840 CLX operating-limit header can be generated locally with
  `package/turnipmetal/opd/y700/gen_clx.py` and the Y700 archive builder's
  `--bootable --clx-header` mode; the R42 kernel and the R42/R44 host images were
  built with it and completed the XNU link/prelink. The generated header is kept
  outside Git. Device validation remains.
- The old C2 GPU arguments (`iceland-gpu=11`, `gpu-metal=1`, `fb-gpu=1`) must
  not appear in the 4K boot command line. The R42 and R44 host boot images use this
  profile and contains none of them; `boot_a` was not touched, and the 16 KiB
  fallback stays as it is.
