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

The archive produced by this gate is not device-tested and is not sufficient
for a bootable image: the GpuRings/GpuWalker/GpuPower hardware adapter and the
display fence provider are later slices.
