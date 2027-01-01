# Y700 A840 4K device-validation record

This file records what has and has not been validated on the OPD2513. It does
not itself authorize any tablet operation. Each future device access, reboot,
`fastboot boot`, Data-volume cleanup, or other device-side write still needs
explicit user approval. R44 has not completed a successful boot; its generated
metadata still records `hardware_tested=false`.

## Candidate and state

- R44 is the current host candidate. Its 4K kernel is SHA-256
  `1c57eeca...`; the addon has 66 entries and zero NativeMetal entries; the
  owner trust has 8 modules and 18,821 CDHashes.
- R44 was RAM-booted once (R47) after explicit user approval. It reached XNU
  but panicked while initproc/launchd was being exec'd, then reset to Android.
  No GPU/Metal, firmware/launchd delivery, network, or Maps/thermal result was
  obtained.
- A host-only R48 AMFI diagnostic image has been built from the R44 kernel; it
  has not been booted or used on the tablet.
- The R47 attempt did not clean `/Library/GPUBundles`; that cleanup remains a
  separate, unapproved device write. The failure happened before GPU addon
  loading.
- The default 16 KiB NativeMetal image and the fusion backups remain outside
  the TurnipMetal route. Their host checksums are listed in
  [EVIDENCE.md](EVIDENCE.md).

## R47 first RAM boot result

Date: 2026-12-31 23:12 PST / 2027-01-01 15:12 +0800. Device: OPD2513, serial
`409f5e4d`, bootloader slot `_a`, unlocked. Host: Mac mini (`10.10.10.253`).

- Entered the bootloader with `adb -s 409f5e4d reboot bootloader`.
- Ran RAM-only `fastboot -s 409f5e4d boot
  .../dist-y700-r44/boot-opd2513-embedded.img` (66,748,416 B, SHA-256
  `ed4c1b6ca415719e5945afd338d61adba6a4c52a78dd62b29f7048d46e6861f7`):
  `Sending 'boot.img' ... OKAY`, `Booting OKAY`, 1.771 s.
- No `fastboot flash`; `boot_a` and `/data/adb/macos` were not written.
- After 180 s of observation there was no ping response from `10.10.10.171`.
  The device was back in Android; `ro.boot.bootreason=bootloader`.
- The read-only UFS rawdump capture (first 8 MiB, SHA-256
  `a6e24247702a9c6987bc93cd43a723cd13c2780f575c6dc04b080385827f0ac8`) has the
  `OPD2513LOG01` header, version 1, stage 4 (PANIC), flags 7, tag
  `xnu-panic-v3`, `log_bytes=5660`, `panic_bytes=0`, first LBA 49736 and 2048
  sectors. The log body starts at offset `0x1000`.
- The body's kernel line is `Darwin Kernel Version 25.5.0: Wed Dec 30
  23:24:33 PST 2026; xiao:ios-obj/DEVELOPMENT_ARM64_BCM2837`, matching the R44
  4K kernel. The pre-4K 16 KiB kernel is a different build (00:27:29), and the
  4K boot's 1,499,301 free pages are 4 KiB-page shaped.
- Checkpoints: XNU_EARLY, pre/post-iokit, post-spllo, pre/post-lockdown,
  pre-bsd, BSD_INIT, pre/post-mountroot, then `stage=EARLY_PANIC` and
  `stage=PANIC`.
- The body ends with:

  ```text
  [opd2513] EARLY_PANIC caller=0xfffffff00c5e3d40: unexpected SIGKILL of launchd  with reason -- namespace 9 code 0x8 description none
  [opd2513] PANIC: unexpected SIGKILL of %s %s with reason -- namespace %d code 0x%llx description %.800s
  ```

  Namespace 9 is `OS_REASON_EXEC`; code 0x8 is
  `EXEC_EXIT_REASON_SECURITY_POLICY`. The guard is `psignal_internal` in
  `bsd/kern/kern_sig.c` (`p == initproc`). The matching refusal site in
  `process_signature` is the `imgp->ip_mac_return != 0` branch, which the
  kernel labels `exec MAC policy REFUSED`.
- The target 26C5035r DMG `141-22233-021.dmg` (read-only mount on the Mac mini)
  contains `/sbin/launchd` with file SHA-256
  `33cb5981d59aa60db3c27fd309a9aa95bf77ae1bef8369beffa3e9ba37f926bc` and
  CDHash `b779f3aea3d6d43ec86b6df216b576a0af4d8f8c`; it has no
  `/usr/appleinternal/sbin/launchd.development`. That CDHash is present in the
  target trust cache (`141-22233-021.dmg.aea.trustcache`) and in both the base
  and final R44 owner trust bundles.
- UniXNU's `kits/XnuPrelink/fixtures/fileset-26C5035r-symbols.json` binds
  AMFI's `PAGE_SHIFT_CONST` GOT slot to `_unixnu_kernel_stack_shift`; the R44
  kernel exports that symbol and contains the AMFI/OSEntitlements code. The
  known 4K AMFI-stack binding is therefore present.
- Conclusion: launchd's CDHash is not missing from the trust bundle and the
  AMFI stack binding is present. The MAC refusal needs runtime diagnosis:
  whether the kernel/AMFI actually loads and uses the owner trust cache,
  whether the executed launchd differs from the target DMG, or whether another
  MAC policy refuses it.

Evidence: local `turnipmetal-opd/artifacts/y700-4k-first-boot-r47/` and Mac
mini `.../UniXNUBuild/backups/y700-4k-first-boot-r47/`; manifest SHA-256
`2246d9c5814eb0ca5d9755527fdeb6c747ad52c904523687314443180c8cc361`. The
bundle contains the rawdump, header/body, boot and read-only logs, and the
launchd/CDHash and AMFI checks; see [EVIDENCE.md](EVIDENCE.md).

## Device write-integrity checks

- `boot_a` SHA-256
  `0459d38fa65d4e0ef6cb52a2c76c2bbf4a969c18d2d1a3fd923a1af31f4df05b`, equal
  to `/data/adb/macos/boot-android-stock-a.img`.
- `/data/adb/macos/boot-macos-opd2513.img` SHA-256
  `31d6481d0cbcabf576376b378c4d8244f6749595c583a93dfba081025c60e8f3`, equal
  to the content of its `.sha256` file.
- The `/data/adb/macos` file mtimes (2026-12-31 08:34/08:36 +0800) predate the
  attempt (15:12 +0800) and are unchanged.
- The failure left the tablet in Android; no pending device operation remains.

## Command line, panic behavior and diagnostics

The R44 command line is 991 bytes (of 1,000), with 62 arguments. It retains
`-v` and `serial=3`; it does not include `msgbuf=1048576`, `debug=0x14e`, or
`opd2513-panic-reboot`.

Correction to the earlier note: the kernel source initializes
`panic_reboot = 1` and only sets it from
`PE_parse_boot_argn("opd2513-panic-reboot", ...)`. An absent argument therefore
leaves automatic PSCI reset **enabled**; only an explicit
`opd2513-panic-reboot=0` disables it. The R47 panic reset the tablet to
Android, as expected from that default. The statement that removing
`opd2513-panic-reboot=1` disabled automatic reset was wrong and is removed.

- `msgbuf` and `debug` were removed before R42 to fit DarwinBoot's 1,000-byte
  limit. Without them a panic leaves less postmortem data; R47 used the
  separate persistent rawdump writer instead.
- The R44 command line has a 9-byte margin. Adding `msgbuf=1048576` and
  `debug=0x14e` plus separators adds 27 bytes, so at least 18 bytes must be
  freed first. Any trim can change behavior and must be validated.
- Holding a panic on screen would need `opd2513-panic-reboot=0` and a manual
  power cycle. That is a recovery-policy change and needs explicit approval.
- The direct AMFI test is now built as the host-only R48 diagnostic image
  described below; it replaces `kt_fixed_zones=120` with
  `amfi_get_out_of_my_way=1` and has a 997-byte command line. It has not been
  booted. The safer alternative, rawdump instrumentation for the attempted init
  path, `imgp->ip_mac_return`, `imgp->ip_csflags`, and the AMFI trust-cache load
  result, has not been built.
- The serial command line options are present, but no host serial path for the
  tablet has been confirmed. The rawdump capture path is the one that worked.

## R48 host-only AMFI diagnostic image

R48 is a host-only probe for the R47 launchd refusal. It was built on the Mac
mini from 2026-12-31 23:58:14 to 23:59:22 PST from commit `a113d6d` with
wrapper `49016613...`; it reused the R44 kernel `1c57eeca...` and the same
26C5035r runtime base. The build made no device access and the image has not
been booted. `hardware_tested=false`.

- The temporary, materialized board profile removes `kt_fixed_zones=120` and
  adds `amfi_get_out_of_my_way=1`; the command line is 62 arguments / 997 bytes
  and retains all wrapper-required Y700 GPU/base arguments. The tracked
  `profiles/y700-4k` source is not changed.
- `boot-opd2513-embedded.img`: 66,748,416 B, SHA-256
  `505a10729b30448ccc25968801a01b1bdd06a778bf85a14ed3b02e0ce4662111`;
  96 MiB AVB image: 100,663,296 B, SHA-256
  `5638e205b5751779f6aed27a1f65f8941954786db9879527a471c598dda08cee`;
  payload SHA-256 `2d1d7e7a...`; boot.img SHA-256 `45054059...`; the rebuilt
  UEFI FD is `408b83d3...`.
- Evidence: local `turnipmetal-opd/artifacts/y700-4k-amfi-diag-r48/` and Mac
  mini `.../backups/y700-4k-amfi-diag-r48/`; manifest SHA-256
  `7f09c33178bf1f2650bc90c8bf8b8a4807185b7aba26e016b1de98b232cb4163`. The
  full output remains on the Mac mini at `.../dist-y700-r48-amfi/`. See
  [EVIDENCE.md](EVIDENCE.md).
- This image disables AMFI enforcement for the probe only; it is not a final
  configuration. If it reaches userland, the next step is to fix the actual
  AMFI/trust-cache loading or selection issue.
- Boot still requires explicit user approval. The planned path is `adb -s
  409f5e4d reboot bootloader` then RAM-only `fastboot -s 409f5e4d boot
  .../boot-opd2513-embedded.img`; no `fastboot flash`, no `boot_a` or
  `/data/adb/macos` writes. As in R47, the command line omits
  `opd2513-panic-reboot` and a panic will auto-reset.

## Device-side steps requiring approval

1. An R48 host-only diagnostic image is built; any `fastboot boot`/reboot using
   it (or any other image) needs explicit user approval. The safer
   rawdump-instrumentation variant has not been built.
2. `/Library/GPUBundles` cleanup was not performed in R47 and still needs a
   separate decision before a later addon/GPU test. It is not part of the file
   protection boundary, but it is a device-side write.
3. Confirm the recovery/fallback image and loading path before each test. The
   fallback images are recorded in [EVIDENCE.md](EVIDENCE.md).
4. Use rawdump on each test; the R47 procedure and evidence are recorded above.
5. If a variant is intended to hold a panic instead of resetting, agree first on
   its `opd2513-panic-reboot=0` behavior and the required manual recovery.

## Post-launchd observation checklist (not reached by R47)

R47 stopped at the launchd exec, so none of the rows below have run:

| Area | What to observe or verify |
| --- | --- |
| Boot/kernel | 4 KiB kernel boots; command line is the 991-byte profile; no unexpected panic; log transport works |
| Launchd/system | `/sbin/launchd` is accepted; userland starts and the owner Data mount completes |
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

The last row is the actual objective; it remains unverified until a successful
device boot and test. The host note `package/turnipmetal/y700/PORTING.md` lists
the remaining device-only questions.

## Known post-boot gaps

- `baldur-gpu-top` remains off: the private y38 CLX catalog is unavailable and
  the 991-byte command line has no spare room. The image still uses the Y700 ICC
  bandwidth measurements, which are about 22% short of the OPD panel's
  pixel-throughput demand per the recorded notes.
- Input-boost/sleep-hook wiring and the CPU-side BaldurCpu/BaldurThermal path
  are not part of these host images.
- These gaps are not failures of the R47 launchd refusal; they are the work
  that follows a successful boot. The next successful boot should establish the
  basic TurnipMetal path, firmware delivery, and the thermal telemetry before
  changing them.
