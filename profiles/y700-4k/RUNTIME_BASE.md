# Y700 4K runtime base: provenance and backups

The full-image wrapper `scripts/build-iceland-y700-full-image.py` requires an
explicit 4 KiB runtime base addon/trust. The base is not stored in Git. It was
generated before R41 and is still the input used by the R42 and R44 host images.
This note records its identity, origin, why it is required, and where copies are
kept.

## Identity

| Item | Value |
| --- | --- |
| base addon | `base-gpu-addon.bin`, 3,572,136 B, SHA-256 `a1786df429351e81b193eecd0529afa1e8f835f1b72cc4816d978ba6f2af4f85` |
| base owner trust | `base-owner-trust.bundle`, 451,752 B, SHA-256 `5a2e21bc2a5b39512f6c8abeca4e46b6b5637d749209f4a9bc6a1b7bc2e441f5` |
| base request | `base-request.json`, SHA-256 `218ec7cea7b1905880bfeb6daf472b7e1eb2fa0e1d9562642181a40e80b35859` |
| generated output | `base-generated.json`, SHA-256 `a593bc268f4b6d1d2d62f1ab69056dd95c8a4528f20996f2b94b8a1440e2ce24` |
| input record | `base-inputs.json`, SHA-256 `2e84b66728c2d70a37e809cecc79546aac6e6a6b525eb11f5c9a615bc8cb0965` |

The base addon contains 318 entries: 314 entries matched the runtime's
NativeMetal filter (including the owner ShaderCache register plist), three
ShengAudio HAL entries, and one bootshim. It contains no `apps/` entries. The
base owner trust contains 5 modules and 18,817 CDHashes.

The OPD runtime wrapper adds the app/OSK and GPU-firmware entries, strips those
314 NativeMetal entries, and adds the five TurnipMetal bundle files. The final
R42/R44 addon is 66 entries / 13,644,624 B, SHA-256
`03761f2fc48f39a6d0f117ead2c86ee7b4ac33092a925dc6414b55710f2b6112`,
with zero NativeMetal entries. Its owner trust is 451,932 B, 8 modules and
18,821 CDHashes, SHA-256
`ea4b4bde2015ff8dbf83138c9271f3b910db1b2da1d98834827cf5fbeea692fa`.

## Why the base is required

The base carries the ShengAudio HAL and the bootshim while keeping the final
addon on the TurnipMetal-only KMD path. The base request records
`gpu_addon: null`, `gpu_addon_enabled: true`, `gpu_backend: native`,
`page_size: 4096`, `boot_shims: true`, and `audio_tool:
scripts/build-opd2513-audio-hal.py`; it was a source-built NativeMetal runtime
base.

R45 showed that the current TurnipMetal-only 4K kernel cannot use the no-base
path. `kernel.json` has `adreno_abi_sha256=null` because the kernel is built
with `CONFIG_XNU_NATIVE_ADRENO=n`, while UniXNU's `require_adreno_abi` guard
requires the hash of `drivers/Adreno740/NativeAdrenoABI.h` for a source-built
NativeMetal GPU addon. The guard rejected the build before any base or image was
written. Passing the explicit prebuilt base bypasses that source-addon check;
the OPD runtime then removes all NativeMetal entries before installing
TurnipMetal. R45 evidence is in `turnipmetal-opd/artifacts/y700-source-base-r45/`
and the Mac mini backup of the same name.

Do not fabricate `adreno_abi_sha256` to bypass the guard.

## Recorded generation

The base was produced by the 4 KiB OPD experiment on the Mac mini on 2026-12-30.
`run-4k-opd-20261231.sh` removed `-DICELAND_VM16K=1` from the board defconfig,
backed up the previous VM16K target objects, and ran `build-local.sh`.
`build-local.sh` temporarily set NativeMetal `gpu_addon=true` with
`size_mib=200`, added the Adreno 840 boot arguments, staged the Adreno740 ABI
headers, and ran the UniXNU kernel/package/firmware/payload build. The runtime
base files are from that build.

The recorded build facts are:

- start `2026-12-30T23:22:57-0800`, Mac mini;
- board repository/checkout commit
  `ebf9ff0bc003dd9e9f9693e69265f48ad1451e61` (`UniXNU-iceland` and the old
  `opd2513-unixnu-build` checkout);
- Xcode 26.3, build 17C519; rustc 1.98.0; IPSW 26C5035r;
- the preserved 4K kernel was 146,571,264 B, SHA-256
  `b88926c040f4008b3146bb5d59a36e871e87d7ae7469ba14a0c2221d8aa6a70a`;
- `NativeMetal` was present at `.../UniXNUBuild/NativeMetal`;
- the base addon came from the runtime's `gpuaddon.bin`; the trust came from
  the same runtime.

This base is not the current TurnipMetal 4K kernel. The current R42/R44 kernel
is 145,899,520 B with SHA-256 `1c57eeca...` and `adreno_abi_sha256=null`.

## Preserved copies

| Location | Contents |
| --- | --- |
| `turnipmetal-opd/artifacts/y700-runtime-base-4k/` | Base addon/trust, request/generated/inputs, original 4K OPD scripts and build log, and this provenance manifest |
| `.../UniXNUBuild/backups/y700-runtime-base-4k/` | Mac mini copy of the archive above (manifest SHA-256 `41c4b8e56b8864a10f90f1b78a3bade1d4eed05d17fa971ecbd2a92829efe0b2`) |
| `.../UniXNUBuild/inputs/y700-runtime-base-4k/` | Primary build input used by the wrapper |
| `.../UniXNUBuild/backups/pre-y700-full-runtime-r41/` | Pre-R41 runtime snapshot: `gpuaddon.bin`, trust, request, generated/input records |
| `turnipmetal-opd/artifacts/y700-4k-full-image-r42/inputs/` and `.../r44/inputs/` | Base addon/trust copies inside the R42/R44 evidence |
| `.../UniXNUBuild/backups/4k-opd-20261231/` | Original 4K OPD kernel, boot images, build log, config diff and `BUILD-INFO.txt` |

The dedicated local and Mac mini archives were created during the post-R45
host-side wrap-up. Their files are hashed in the archive `manifest.json`; the
archive includes the original `run-4k-opd-20261231.sh`, `build-local.sh`,
`build-local-4k-20261231.log`, `BUILD-INFO.txt`, `sha256-4k.txt`,
`config-4k.diff`, and the pre-R41 runtime input record.

## Verification

From the directory containing the two base files (for example the archive's
`base/` subdirectory):

```sh
shasum -a 256 base-gpu-addon.bin base-owner-trust.bundle
```

The expected values are `a1786df4...` and `5a2e21bc...` above. The R42/R44
wrapper verification rejects any final addon with NativeMetal entries or
missing ShengAudio/bootshim/TurnipMetal/firmware entries.

## Limits and options

- The original 4K OPD NativeMetal build has not been re-run since it was
  recorded. Rebuilding this base needs the preserved NativeMetal-enabled 4K
  environment; the current TurnipMetal-only kernel cannot regenerate it.
- A real NativeMetal-ABI 4K kernel could regenerate a base from source, but it
  would reintroduce the NativeMetal KMD path that this route is replacing; that
  needs a separate decision and device validation.
- A TurnipMetal-only bootshims/audio staging path would require a runtime
  change because audio is currently staged only inside the upstream GPU-addon
  branch. It is not implemented.
- Keep the base and its hashes with any future IPSW or Data-seed migration.
  The final-image wrapper still records the base input hashes in its summary.
