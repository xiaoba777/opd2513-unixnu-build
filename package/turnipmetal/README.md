# TurnipMetal C2 port (OPD2513)

This directory is the C2 port of TurnipMetal's kernel side to OPD2513. The
existing 16 KiB NativeMetal image remains the fallback until TurnipMetal is
validated on the tablet. The experimental path is a separate 4 KiB XNU image
with TurnipMetal only; the old Adreno740 KMD is not linked with this core
(both define `AGXDeviceUserClient` and other symbols).

## Slice 1: host-only compile gate

`kernel/`, `gpu_abi.h` and `tests/kernel/` are vendored from TurnipMetal. See
`UPSTREAM` for the commit, the Y700 A840 patch, the test-only scheduler fix
and per-file SHA-256 values, and `LICENSE` for the licences.

Linux host tests (also run by the `turnipmetal-kernel-host` CI job):

```sh
bash package/turnipmetal/tests/run-kernel-host.sh
```

Compile the core with an OPD XNU 4 KiB compile record:

```sh
python3 package/build-iceland-turnipmetal.py \
  --tree "$TREE" --device "$DEVICE" --compile-only
```

The script copies the core under `$TREE/build/turnipmetal/src`, annotates the
staged ArmSmmu4K C headers for C/C++ ptrauth callbacks, and writes
`$TREE/build/turnipmetal/libTurnipMetal.a` plus `build-report.json`. It rejects
a compile record containing `ICELAND_VM16K`. It never links the archive into
XNU, never creates an image and never touches the tablet. The checked-in
`configs/iceland_macos_defconfig` stays the daily 16 KiB definition; the 4 KiB
variant is built by temporarily removing its `-DICELAND_VM16K=1` flag.

## Slice 2: display surface-fence provider

`TurnipMetalDisplay.h` is the C ABI shared by the display and the KMD display
provider in `opd/`. A frame snapshots its surfaces once into opaque tokens; later
polls check only those captured writes and never sleep or re-snapshot. The core
adds the non-blocking `GpuSurfaceWait` API in `kernel/GpuDevice.h`,
`GpuResidency.cpp` and `GpuPlatform.h`, covered by
`tests/kernel/surface-snapshot.cpp`.

`NativeLegacyDisplay.cpp` selects this provider only with `gpu-metal=2` and
keeps the existing NativeMetal fence path for `gpu-metal=1` and the default.
With mode 2 it registers no old display wake or watch; a missing provider,
unknown surface, lost GPU or contended lock holds the previous frame and arms
the 200 us poll timer. The KMD-side `turnipmetal_display_provider()` now lives
in `opd/TurnipMetalDisplayProvider.cpp` (Slice 3) and is compiled into the
host-only archive; it is not linked into a bootable image yet, so mode 2 still
has no provider on existing images.

Host coverage for the frame ABI is `tests/TurnipMetalDisplayTest.cpp` (also
run by `scripts/test-gpu-policy.sh`); the display object and its vtable/PAC
checks compile with the existing display build recipe.

## Slice 3: KMD display provider (host-only)

The provider wraps `GpuStarted()` and the core snapshot API. Snapshot returns
Complete for a surface with no pending write; a pending surface stores its
retained `GpuSurfaceWait` in a fixed 16-slot lock-free token table and returns
Pending. Poll checks only that captured wait, and release frees the token. A
full token table or contended device lock returns Busy, an unregistered surface
Unknown; the display's latch policy holds the frame for any non-Busy failure
until the request changes or is cancelled.

Host tests: `tests/kernel/display-provider.cpp` drives the real provider over
the fake GPU; `package/turnipmetal/tests/run-kernel-host.sh` builds and runs it.
The compile-only archive includes the provider, but no bootable image links it
yet.

The archive produced by this gate is not device-tested and is not sufficient
for a bootable image: the GpuRings/GpuWalker/GpuPower hardware adapter and boot
integration are later slices.
