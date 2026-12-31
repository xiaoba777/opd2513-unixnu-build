# Y700 4K first-boot validation checklist

This is a host-side preparation document. It does not execute or authorize any
tablet operation. Any device access, reboot, `fastboot boot`, Data-volume
cleanup, or other device-side write needs explicit user approval first. The
current host candidate is still not hardware-tested.

## Candidate and host-only state

- R44 is the current host candidate. Its 4K kernel is SHA-256
  `1c57eeca...`; the addon has 66 entries and zero NativeMetal entries; the
  owner trust has 8 modules and 18,821 CDHashes.
- The image metadata records `hardware_tested=false`.
- The default 16 KiB NativeMetal image and the fusion backups remain outside
  the TurnipMetal route. Their host checksums are listed in
  [EVIDENCE.md](EVIDENCE.md).
- No device operation has been performed.

## Diagnostics available today

The R44 command line is 991 bytes (of 1,000), with 62 arguments. It retains
`-v` and `serial=3`. It does not include `msgbuf=1048576`, `debug=0x14e`, or
`opd2513-panic-reboot=1`; automatic reboot on panic is disabled.

- `msgbuf` and `debug` were removed before R42 to fit DarwinBoot's 1,000-byte
  limit (the R42 trim removed those plus `no-lc=1` and
  `opd2513-panic-reboot=1`).
- Without `msgbuf`/`debug`, a panic leaves less postmortem data. The serial
  command line options are present, but this repository does not record the
  physical/host procedure for capturing the serial console; confirm that path
  before relying on it.
- A diagnostic image would need to swap existing arguments to make room:
  `msgbuf=1048576` (14 chars) and `debug=0x14e` (11 chars) add 27 bytes
  including separators. The current 9-byte margin means at least 18 bytes must
  be freed. For example, removing `kt_fixed_zones=120` frees 19 bytes including
  its separator; removing the two zero-valued
  `interrupt-masked-debug-mode=0` / `sched_preemption_disable_debug_mode=0`
  arguments frees more, but all of these choices can change behavior. No
  diagnostic arguments were changed in R44 or in the post-R45 host wrap-up, and
  no diagnostic image was built.
- Adding `opd2513-panic-reboot=1` is a separate recovery-policy decision. It is
  currently absent and automatic panic reboot should not be enabled without
  explicit approval.

## Device-side steps requiring approval

1. Confirm the exact boot path and whether it uses `fastboot boot`, an existing
   dual-boot mechanism, or another transport. Do not assume the host build
   validated a device launch path.
2. Before the first TurnipMetal boot, start with a clean
   `/Library/GPUBundles` on Data or explicitly remove old
   `NativeAdrenoMetal.bundle` files there. The kernel's additive installer does
   not delete files omitted from a new addon, and the trust cache is
   append-only; stale NativeMetal files could otherwise be mistaken for the
   R44 addon. This is a device-side write and needs approval.
3. Confirm the recovery/fallback image and loading path before rebooting. The
   host-side fallback files are recorded in [EVIDENCE.md](EVIDENCE.md).
4. Capture the boot/serial or other available logs for the first boot before
   drawing conclusions.

## First-boot observation checklist (not yet run)

| Area | What to observe or verify |
| --- | --- |
| Boot/kernel | 4 KiB kernel boots; command line is the 991-byte profile; no unexpected panic; log transport works |
| GPU addon install | 66 entries, zero `GPUBundles/NativeAdrenoMetal.bundle`; TurnipMetal bundle, ShengAudio HAL, bootshim, GPU firmware files and helper are installed |
| Trust cache | TurnipMetal and GPU-helper CDHashes load; owner `NativeAdrenoMetal.cache`/GPUBundles stage behavior is observed rather than assumed |
| GPU bring-up | `BaldurGpu`/`baldur_gpu_probe` registration; `A840TurnipAccelerator`/`GpuStart` single-owner handoff; no repeated-owner failure |
| GPU firmware | `adreno-firmware` helper/launchd job runs; gen80200 images are used without trust or launch failures |
| Metal userland | TurnipMetal plugin and compiler load through the boot addon union; the compiler-service path accepts the intended location and rejects `/Library/GPUBundles` as designed |
| Memory/IOMMU | QMP/RPMh shared-lock handoff; SMMU ACTLR readback and GPU IOVA behavior match the expected stage |
| Power/thermal | GPU TSENS5 (`tsens5@0x0c22e000`, `gpuss-0..10`) is read; `baldur_gpu_heat` updates at up to 1 Hz; OPD thermal leveling sees the GPU temperature |
| CPU idle | cpuidle hold mask and wake behavior; no stuck hold across display/GPU activity |
| Radios/audio | WCN/ADSP, ShengAudio and Bluetooth behavior after the 4K boot; compare against the previously validated 16 KiB path |
| Display | 120/144 Hz panel cadence, fence waits, underrun, and dark/light transitions |
| Maps/thermal goal | Actual Maps responsiveness, GPU frequency/thermal behavior, and device temperature over a representative session |

The last row is the actual objective; it remains unverified until the device
test is done. The host note `package/turnipmetal/y700/PORTING.md` lists the
remaining device-only questions.

## Known post-boot gaps

- `baldur-gpu-top` remains off: the private y38 CLX catalog is unavailable and
  the 991-byte command line has no spare room. The image still uses the Y700 ICC
  bandwidth measurements, which are about 22% short of the OPD panel's
  pixel-throughput demand per the recorded notes.
- Input-boost/sleep-hook wiring and the CPU-side BaldurCpu/BaldurThermal path
  are not part of these host images.
- These gaps are not failures of the first boot; they are the work that follows
  it. The first boot should establish the basic TurnipMetal path, firmware
  delivery, and the thermal telemetry before changing them.
