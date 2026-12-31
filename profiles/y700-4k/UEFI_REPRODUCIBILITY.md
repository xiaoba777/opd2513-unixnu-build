# Y700 4K UEFI FD reproducibility: R42 vs R44

The R42 and R44 host images used the same UEFI source checkout commit
`4972f097dbd28a88a7480f5cb3e0f20e0a7c6c4d`, target `DEBUG`, and IPSW
`26C5035r`. Rebuilding the UEFI firmware changed the FD file hash and the
downstream boot-image size. This note isolates the difference.

## Result

| Item | R42 | R44 |
| --- | --- | --- |
| `SILICIUM_UEFI.fd` size | 3,145,728 B | 3,145,728 B |
| FD SHA-256 | `0a924e84f4aadbb8d6d86d5a38101a01c322bdf583ebf33d4916c060a55e0152` | `6785ee7ec9c9874161ce5bcbf0ff03d0fe85498fff8e7380c4c7ed04a3001b37` |
| decompressed FVMAIN size | 6,029,320 B | 6,029,320 B |
| FVMAIN SHA-256 | `93fe73869fc33406da32a705211c6039db264806b13eabae4aacdc862fd3337f` | `709d243dcf4f268ae0c00479df819ff691332a576ea2b6ab7448cfc46172af7a` |
| FVMAIN after zeroing the differing 8 bytes | `e71dab097075ae51eff9a2c1237ce471a7774dcb5bb4ff2ca3132b6c22c7c152` | same |

The R42 and R44 FD files differ on the surface by 770,760 changed bytes, but
almost all of that is LZMA compression divergence. The decompressed FVMAIN
images are equal except for exactly eight bytes at offset `0x3add0..0x3add7`.

## What those eight bytes are

The two FVs contain 46 PE images. All common PE headers and TimeDateStamp fields
match; no PE timestamp changed. The eight-byte difference is in the CodeView
(`RSDS`) debug record of the PcdDxe module (`PcdDxe.pdb`):

- `RSDS` record at FVMAIN offset `0x3adcc`; PE image at `0x34e08`;
- R42 debug GUID prefix `b9cd804ac7f53318`, R44
  `b1ece030d996b692`;
- the remaining eight bytes of the 16-byte record are the same fixed ASCII
  marker `LLD PDB.` (and age 1);
- the PDB path embedded after the record is the same Mac mini build path.

This is a build/link-specific debug identifier, not a timestamp and not a
source-level change. After zeroing the eight differing bytes in both FVMAIN
images, the two images are byte-for-byte equal.

## Why the raw FD diff is large

The FD contains two LZMA guided sections (GUID
`EE4E5898-3914-4259-9D6E-DC7BD79403CF`). The second one starts at `0x79018`
(its size field changes from `0x0cef54` to `0x0cf3e7`) and holds the compressed
FVMAIN. A small change in the uncompressed debug record changes the LZMA
stream and therefore the compressed bytes from `0x8b581` through the end of
that section. The 10-byte change at `0x79010..0x79019` is the FFS/section
header metadata that follows the new section size. The first LZMA section is
identical.

The boot image's kernel section is gzip(BootShim + UEFI FD) + DTB. The changed
FD therefore changes the boot-kernel section hash and its gzip output; both
`boot.img` and the embedded image grew by 4,096 bytes in R44. The embedded
image's internal size field remained 212,861,152 B and both images remain well
below the 224 MiB trailer limit. The payload's rebuilt ADT is a separate
payload-stage change, not part of this FD comparison.

## Impact and options

The UEFI firmware content is functionally identical between R42 and R44 except
for the per-build debug identifier. There is no evidence that the FD difference
is a source or runtime behavior change.

For byte-for-byte reproducibility, the UEFI build would need a deterministic
CodeView/PDB identifier (for example a reproducible-linker option) or PDB debug
information removed from the FD, and the embedded absolute PDB path would need
normalization for cross-host builds. Any such change should be built and
verified separately; it is not required for the current device-validation
candidate. Until then, the wrapper summary records the UEFI checkout commit and
dirty state so that reviewers can distinguish a source change from this
linker-generated variance.

## Reproduce

The source FDs and these values are in the R42/R44 evidence directories. To
repeat the extraction with Python's standard `lzma` module:

```python
sec = 0x79018
size = int.from_bytes(fd[sec:sec + 3], "little")
payload = fd[sec + 0x18:sec + size]
fvmain = lzma.decompress(payload, format=lzma.FORMAT_ALONE)
```

Then compare `fvmain` from the two FDs, or zero bytes `0x3add0..0x3add7` in
both before hashing. The raw `SILICIUM_UEFI.fd` files remain in the repository's
host-artifact area, not in Git.
