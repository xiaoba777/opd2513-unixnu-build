# Y700 4K host and device evidence and backups

The full device evidence, evidence bundles and build logs are kept outside Git,
as required for binaries, images, and host artifacts. This file is the tracked
index of their locations and manifest hashes. On the Mac mini,
`.../UniXNUBuild` below is
`/Users/xiao/Documents/unixnu-opd2513/UniXNUBuild`; local artifacts are under
`/Users/xiao/Documents/turnipmetal-opd/artifacts`.

## Recent host images and kernel

| Bundle | Local evidence | Mac mini backup | Manifest SHA-256 |
| --- | --- | --- | --- |
| R41 full image | `turnipmetal-opd/artifacts/y700-4k-full-image-r41/` | `.../backups/y700-4k-full-image-r41/` | `c68bb8dc14cdea235b9e4147a242c0b268479cbf0a9dbaf301f3c93d20cf4b78` |
| R42 kernel | `turnipmetal-opd/artifacts/y700-4k-kernel-r42/` | `.../backups/y700-4k-kernel-r42/` | `manifest.txt`: `caf0e3286229b4d23b1cdf4be59ca59ba62f421323aad4dc6aa52d0650c4b2f0` |
| R42 full image | `turnipmetal-opd/artifacts/y700-4k-full-image-r42/` | `.../backups/y700-4k-full-image-r42/` | `0d9104e0bf19da15aae39278b5c85b1b8428c01ef73ff4b25eba24434fc14f36` |
| R43 wrapper validation | `turnipmetal-opd/artifacts/y700-full-image-wrapper-r43/` | `.../backups/y700-full-image-wrapper-r43/` | `529333141c35de46e8b3a26aa71892f0d68677a3fd416af98c9b56020aa31a37` |
| R44 full image (current host candidate; first boot failed at launchd) | `turnipmetal-opd/artifacts/y700-4k-full-image-r44/` | `.../backups/y700-4k-full-image-r44/` | `312f5a0703f366028f91c1e271b9608734420c95b6d755960db9c14c05376090` |
| R45 source-base ABI experiment | `turnipmetal-opd/artifacts/y700-source-base-r45/` | `.../backups/y700-source-base-r45/` | `12f85b821c29ffd17f85bf8915607a54aec8c73c4bb13a9cab360dd397beabaf` |
| Runtime base archive | `turnipmetal-opd/artifacts/y700-runtime-base-4k/` | `.../backups/y700-runtime-base-4k/` | `41c4b8e56b8864a10f90f1b78a3bade1d4eed05d17fa971ecbd2a92829efe0b2` |

R44 details:

- target `DEBUG`, unique chip ID `25130001`, IPSW/OS build `26C5035r`, UEFI
  checkout commit `4972f097dbd28a88a7480f5cb3e0f20e0a7c6c4d`;
- kernel `1c57eeca...`; addon `03761f2f...` (66 entries, zero NativeMetal);
  trust `ea4b4bde...` (8 modules / 18,821 CDHashes);
- `summary.json`: SHA-256
  `c629c4e75dcdd241bd2aafc61d0d2631360e86c3e82621ac0d4783b624db9735`;
- wrapper build log: `logs/wrapper-build.log`, SHA-256
  `7f3bb19fd048a3a9688014099d4f2447205c4ebd09bde8f66aab9cd28a300eac`;
- UEFI FD: SHA-256
  `6785ee7ec9c9874161ce5bcbf0ff03d0fe85498fff8e7380c4c7ed04a3001b37`;
- evidence `summary.json` was produced by the wrapper before the post-R45
  `os_build`/`uefi_commit` and `normalized` summary fields were added. The UEFI
  commit above is preserved in `uefi/uefi-commit.txt` in the same evidence
  directory.

R44 was built with wrapper SHA-256
`c3c021a9ad862ccf4921dcb9945aec8a36f2726221edd046a08f20da7354803c`. The
post-R45 wrapper version is
`49016613e72bfd19ecfa4ed808952c7383e13a02a0cebe448c7da1536bf2e6dd`; its changes
are metadata/preflight additions, including the `normalized` block, and it has
not produced a new host image.

## First RAM boot evidence (R47)

R44 was RAM-booted once on the tablet after explicit user approval. It failed
at the initial launchd MAC/AMFI policy check and reset to Android; see
[DEVICE_VALIDATION.md](DEVICE_VALIDATION.md). No successful macOS, GPU/Metal, or
Maps/thermal validation exists.

| Bundle | Local evidence | Mac mini backup | Manifest SHA-256 |
| --- | --- | --- | --- |
| First RAM boot (R47) | `turnipmetal-opd/artifacts/y700-4k-first-boot-r47/` | `.../backups/y700-4k-first-boot-r47/` | `2246d9c5814eb0ca5d9755527fdeb6c747ad52c904523687314443180c8cc361` |

- rawdump first 8 MiB: `rawdump/rawdump-first-8m.bin`, SHA-256
  `a6e24247702a9c6987bc93cd43a723cd13c2780f575c6dc04b080385827f0ac8`;
- extracted current body: `rawdump/panic-body.bin`, SHA-256
  `9fa9e6d8bad5bebe4a5c5435919b592cdc5f8207d390012f67b44d288560c10b`;
- the bundle's 17 files are listed in its `manifest.json` and include the
  rawdump header/body, boot and read-only logs, the target launchd/CDHash
  checks, and the read-only `boot_a` and `/data/adb/macos` integrity evidence.

## R48 host-only AMFI diagnostic image

R48 is a host-only probe for the R47 launchd refusal. It was built from the
unchanged R44 kernel with `amfi_get_out_of_my_way=1` and without
`kt_fixed_zones=120` (62 arguments, 997-byte command line). No tablet operation
was part of the build, it has not been booted, and `hardware_tested=false`. R44
remains the current host candidate. See
[DEVICE_VALIDATION.md](DEVICE_VALIDATION.md).

| Bundle | Local evidence | Mac mini backup | Manifest SHA-256 |
| --- | --- | --- | --- |
| R48 AMFI diagnostic | `turnipmetal-opd/artifacts/y700-4k-amfi-diag-r48/` | `.../backups/y700-4k-amfi-diag-r48/` | `7f09c33178bf1f2650bc90c8bf8b8a4807185b7aba26e016b1de98b232cb4163` |

- `boot-opd2513-embedded.img`: SHA-256
  `505a10729b30448ccc25968801a01b1bdd06a778bf85a14ed3b02e0ce4662111`;
- 96 MiB AVB image: SHA-256
  `5638e205b5751779f6aed27a1f65f8941954786db9879527a471c598dda08cee`;
- payload `2d1d7e7a...`, boot.img `45054059...`, UEFI FD `408b83d3...`;
- the full 713 MB output directory remains on the Mac mini at
  `.../dist-y700-r48-amfi/`. The local and Mac mini evidence bundles contain
  the command, wrapper, profile before/after, reports, build logs and both boot
  images.
- This is a diagnostic-only AMFI bypass; it is not a final configuration.

R45 details:

- native-build environment check, prototype test suite and real dry-run passed;
  the final build was rejected by `require_adreno_abi`;
- failed build log `logs/wrapper-build-failure.log` SHA-256
  `cd281de4d9d5ad9bd371af0ce250a1db671b8900dacbed3667fcae3ae97193c0`;
- the prototype diff and wrapper copy are preserved under `prototype/` in the
  R45 bundle.

## Runtime base

The base addon/trust hashes, the recorded 4K OPD generation environment, and
every known backup location are in [RUNTIME_BASE.md](RUNTIME_BASE.md). The
dedicated local and Mac mini archives share manifest SHA-256
`41c4b8e56b8864a10f90f1b78a3bade1d4eed05d17fa971ecbd2a92829efe0b2`.

## Host test and verification logs

| Run | Log | Size | SHA-256 |
| --- | --- | --- | --- |
| R42 | `turnipmetal-opd/logs/y700-thermal-bridge-host-tests.log` | 2,650 B | `2fa86386e0a69949b35ac53b40b91db9d8088b3d141f1c48e5f317587f97e7aa` |
| R43 wrapper | `turnipmetal-opd/logs/y700-full-image-wrapper-host-tests.log` | 2,690 B | `d5c181212eff1446279954448e0f073d7765cafc4f793e40847b586a61d83bf7` |
| R45 source-base prototype | `turnipmetal-opd/logs/y700-source-base-wrapper-host-tests.log` | 2,690 B | `a49cc1514072a5f746ce78475927793f80dffb106d7573c114142cce22c40511` |
| Post-R45 host wrap-up | `turnipmetal-opd/logs/y700-review-wrapup-host-tests.log` | 2,690 B | `2d3fb3ebdae9d3057d8ca98054810e77737593289aa404fe03f8b45422527344` |
| Post-R45 wrapper metadata check | `turnipmetal-opd/logs/y700-review-wrapup-wrapper-metadata.log` | 6,221 B | `687821dd1b4d6ee9cc9dab2c4f5858743fa0ac38413c52d530337e3e15625f6f` |

The post-R45 suite covers the wrapper's OS build/UEFI commit summary fields and
the explicit-base error path. The metadata check used the real R44 outputs and
UEFI checkout without rebuilding: it resolved `os_build=26C5035r`,
`uefi_commit=4972f097dbd28a88a7480f5cb3e0f20e0a7c6c4d`, `uefi_dirty=false`,
the expected base hashes, the expected `normalized` values with no path-like
entries, and preserved the R44 output values. The dry-run and missing-base
check logs are part of the same metadata-check log.
`PreemptA840Test` remains skipped because the upstream
`drivers/Adreno740/NativeAdrenoPreempt.h` is absent.

## UEFI reproducibility

R42 and R44 UEFI commits were both `4972f097...`. The raw FDs and their
decompressed FVMAIN difference are analyzed in
[UEFI_REPRODUCIBILITY.md](UEFI_REPRODUCIBILITY.md). The R42 FD hash is
`0a924e84f4aadbb8d6d86d5a38101a01c322bdf583ebf33d4916c060a55e0152`.

## Preserved fallback images

These are the Mac mini backups under `.../backups/`; each image is 100,663,296 B.

| Backup directory | SHA-256 |
| --- | --- |
| `pre-4k-20261231` | `c0441e7a3ec0eadda93c143970a6b7337593964cfaf05262d94a53730f92a9da` |
| `fusion-exp1-20261231` | `c0441e7a3ec0eadda93c143970a6b7337593964cfaf05262d94a53730f92a9da` |
| `fusion-detail-20261231` | `776bd3f9f202c575517fc1dfee8bc6a07bf5111419f5c40f80f439293288de4e` |
| `fusion-trim-20261231` | `befaa3ce003ac0c4fc152a0a99d59a0f02cf08016c7b3237fbaffa787b1e4bcc` |

The pre-4k and fusion-exp1 images are byte-identical. The R39/R40 kernel
backups (`y700-4k-kernel-final-20261231`, `y700-4k-kernel-r40-profile`) and the
pre-R42 baseline also remain on the Mac mini under `.../backups/`.

## Verification

Check a manifest with `shasum -a 256 manifest.json` (or `manifest.txt` for the
kernel bundle). The manifests themselves list every file and hash in each
bundle. The image and firmware files stay outside Git.
