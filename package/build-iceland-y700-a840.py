#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the imported Y700 A840 GPU hardware stack against OPD's 4 KiB XNU.

This archive gate has two host modes.  --compile-only uses the CLX protocol
fixture for compile/host checks; --bootable requires a locally generated
A840ClxOpd.h with the real A840 CLX operating limits.  Neither mode links the
objects into XNU, creates a bootable image or touches the tablet.  It builds
the static first-link object set from package/turnipmetal/y700/SOURCES: the
firmware/platform service
(BaldurGpu.cpp) is included, while the native accelerator, display bridge and
glue units are excluded.  It uses the same OPD XNU compile record as the
TurnipMetal core gate.  C headers shared
between C and C++ get the same callback ptrauth annotations as the
TurnipMetal core.  The gate verifies every file listed in y700/UPSTREAM
against its SHA-256 and requires every SOURCES entry to be listed there.
It also validates the OPD GPU boot-argument profile.

The TurnipMetal kernel core is deliberately not compiled here: the existing
package/build-iceland-turnipmetal.py gate owns it.  The gate stages only the
core's A840TurnipAccelerator.h so the Y700 publish path can hand its
GpuDeviceConfig to the OPD accelerator.  The separate
package/link-iceland-y700-a840.py gate combines the two archives for the
first static link check.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from c_ptrauth_abi import annotate_c_abi_headers

DEVICE_DEFAULT = Path(__file__).resolve().parents[1]
RECORD_REL = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'

# Native kext accelerator/display/glue units are not part of the static 4K
# KMD.  The Y700 firmware/platform loader (BaldurGpu.cpp) is included as the
# OPD static startup service; OPD's runtime accelerator and display provider
# replace the native accelerator and display.  BaldurGpuTries.cpp stays
# because BaldurGpuWatch.cpp calls its none-stays counter read/write; recovery
# itself remains disabled in this first static path.
EXCLUDED = {
    'drivers/soc/gpu/baldur/BaldurGpuAccelerator.cpp',
    'drivers/soc/gpu/baldur/BaldurGpuDisplay.cpp',
    'drivers/common/kext/NativeKextGlue.cpp',
}

# Directories whose C headers are shared with C++ and get the same callback
# ptrauth ABI annotations as the core.  C++-only headers keep their native
# C++ schema.  Paths are relative to the staged source root.
PTRAUTH_HEADER_DIRS = (
    'kernel/ArmSmmu4K',
    'y700/drivers/common/scm',
    'y700/drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750',
    'y700/drivers/soc/gpu/Sm8750Gpu/kits/AdrenoPM4',
    'y700/drivers/soc/gpu/baldur/smmu',
)

# The compile-only gate uses the CLX protocol fixture; a bootable build drops
# A840_OPD_COMPILE_ONLY and supplies the locally generated A840ClxOpd.h.
#
# Y700's own builder sets a 4 ms fence-wait slice instead of the 16 ms default
# in A830Regs.h. Its docs/baldur-gpu-arguments.md records the reason: a lost
# completion interrupt then costs a wait at most 4 ms. This is a driver timing
# choice, not an OPD hardware value.
OPD_BASE_DEFINES = (
    '-DA830_FENCE_WAIT_SLICE_US=4000',
    '-DSM8750_GPU_STOCK_FIRMWARE="baldur/StockFirmware.h"',
)


def require(cond, msg):
    if not cond:
        raise SystemExit(f'FATAL: {msg}')


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cmd, **kw):
    res = subprocess.run([str(x) for x in cmd], text=True, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, **kw)
    if res.returncode != 0:
        raise SystemExit(f'Command failed ({res.returncode}): {cmd}\n{res.stdout[-8000:]}')
    return res.stdout


def read_sources(path: Path) -> list[str]:
    sources = []
    for line in path.read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if not line.startswith('drivers/'):
            raise SystemExit(f'FATAL: unexpected SOURCES entry {line!r}')
        sources.append(line)
    return sources


def verify_upstream_manifest(y700: Path):
    manifest = y700 / 'UPSTREAM'
    require(manifest.is_file(), f'missing {manifest}')
    lines = manifest.read_text().splitlines()
    try:
        start = lines.index('SHA-256:')
    except ValueError:
        raise SystemExit(f'FATAL: {manifest} has no SHA-256 section')
    entries = {}
    for lineno, raw in enumerate(lines[start + 1:], start + 2):
        line = raw.strip()
        if not line:
            continue
        if '  ' not in line:
            raise SystemExit(f'FATAL: {manifest}:{lineno}: malformed SHA-256 line')
        digest, rel = line.split('  ', 1)
        digest = digest.lower()
        rel = rel.strip()
        require(len(digest) == 64 and all(c in '0123456789abcdef' for c in digest),
                f'{manifest}:{lineno}: bad SHA-256 {digest!r}')
        require(rel and not Path(rel).is_absolute() and '..' not in Path(rel).parts,
                f'{manifest}:{lineno}: unsafe path {rel!r}')
        require(rel not in entries, f'{manifest}:{lineno}: duplicate entry {rel}')
        entries[rel] = digest
    require(entries, f'{manifest} lists no files')
    missing = []
    mismatch = []
    for rel, digest in entries.items():
        path = y700 / rel
        if not path.is_file():
            missing.append(rel)
        elif sha(path) != digest:
            mismatch.append(rel)
    require(not missing, 'UPSTREAM files missing: ' + ', '.join(missing))
    require(not mismatch, 'UPSTREAM hash mismatch: ' + ', '.join(mismatch))
    return entries, sha(manifest)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=Path.cwd())
    parser.add_argument('--device', type=Path,
                        default=Path(os.environ.get('UNIXNU_DEVICE', str(DEVICE_DEFAULT))))
    parser.add_argument('--compile-only', action='store_true',
                        help='build the archive with the CLX protocol fixture; never link it into XNU')
    parser.add_argument('--bootable', action='store_true',
                        help='build the archive with real A840 CLX operating limits; '
                             'this still only builds the archive')
    parser.add_argument('--clx-header', type=Path, default=None,
                        help='A840ClxOpd.h generated from a local A6XX catalog; '
                             'required with --bootable')
    args = parser.parse_args()
    if args.bootable and args.compile_only:
        parser.error('choose either --compile-only or --bootable')
    if args.bootable:
        if args.clx_header is None:
            parser.error('--bootable requires --clx-header')
    elif not args.compile_only:
        parser.error('one of --compile-only or --bootable is required')
    elif args.clx_header is not None:
        parser.error('--clx-header is only used with --bootable')

    tree = args.tree.resolve()
    device = args.device.resolve()
    clx_header = args.clx_header.resolve() if args.clx_header is not None else None
    package = device / 'package/turnipmetal'
    y700 = package / 'y700'
    opd = package / 'opd/y700'
    core_opd = package / 'opd'
    core = package / 'kernel'
    sources_file = y700 / 'SOURCES'
    require(y700.is_dir(), f'missing {y700}')
    require(opd.is_dir(), f'missing {opd}')
    require(core.is_dir(), f'missing {core}')
    require(sources_file.is_file(), f'missing {sources_file}')
    require((opd / 'Profile.h').is_file(), 'missing OPD Profile.h')
    require((opd / 'BaldurGpuBoard.h').is_file(), 'missing OPD BaldurGpuBoard.h')
    require((opd / 'baldur/StockFirmware.h').is_file(), 'missing OPD StockFirmware.h')
    if clx_header is not None:
        require(clx_header.is_file(), f'missing external CLX header {clx_header}')
        require(bool(re.search(r'\bkA840ClxOpd\b', clx_header.read_text())),
                f'{clx_header} does not define kA840ClxOpd')
    require((core_opd / 'A840TurnipAccelerator.h').is_file(),
            'missing OPD A840TurnipAccelerator.h')
    require((package / 'gpu_abi.h').is_file(), 'missing TurnipMetal gpu_abi.h')

    recipe_path = tree / RECORD_REL
    require(recipe_path.is_file(), f'missing XNU compile record {recipe_path}')
    rec = json.loads(recipe_path.read_text().strip().rstrip(','))
    argv = rec['arguments']
    require(not any('ICELAND_VM16K' in a for a in argv),
            'XNU compile record is VM16K; the A840 stack requires 4 KiB kernel pages')
    require(any(a == '-fapple-kext' for a in argv), 'compile record is not an XNU kext compile')
    require(any(a == '-std=gnu++2b' for a in argv), 'compile record is not the C++ XNU toolchain recipe')

    all_sources = read_sources(sources_file)
    require(all_sources, 'SOURCES is empty')
    selected = [s for s in all_sources if s not in EXCLUDED]
    excluded = [s for s in all_sources if s in EXCLUDED]
    require(len(selected) == len(all_sources) - len(EXCLUDED), 'EXCLUDED contains a missing source')
    for rel in all_sources:
        require((y700 / rel).is_file(), f'missing source {rel}')
    manifest_entries, upstream_manifest_sha = verify_upstream_manifest(y700)
    unlisted = sorted(rel for rel in all_sources if rel not in manifest_entries)
    require(not unlisted, 'SOURCES entries missing from UPSTREAM: ' + ', '.join(unlisted))
    bootargs_profile = device / 'package/turnipmetal/opd/y700/gpu-bootargs-first.txt'
    bootargs_validator = device / 'package/check-baldur-bootargs.py'
    require(bootargs_profile.is_file(), f'missing boot-argument profile {bootargs_profile}')
    require(bootargs_validator.is_file(), f'missing boot-argument validator {bootargs_validator}')
    validation = subprocess.run([sys.executable, str(bootargs_validator), '--file', str(bootargs_profile)],
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    require(validation.returncode == 0,
            'boot-argument profile failed validation:\n' + validation.stdout[-4000:])
    bootargs_output = [line for line in validation.stdout.splitlines() if line.strip()]
    stems = {}
    for rel in selected:
        stem = Path(rel).stem
        require(stem not in stems, f'duplicate object stem {stem}: {stems.get(stem)} and {rel}')
        stems[stem] = rel

    out = tree / 'build/y700-a840'
    src = out / 'src'
    objs_dir = out / 'objs'
    archive = out / 'libY700A840.a'
    report_path = out / 'build-report.json'
    bridge_c_src = out / 'c_ptrauth_bridges_y700.c'
    if src.exists():
        shutil.rmtree(src)
    if objs_dir.exists():
        shutil.rmtree(objs_dir)
    out.mkdir(parents=True, exist_ok=True)
    (src / 'y700').mkdir(parents=True)
    (src / 'opd').mkdir(parents=True)
    (src / 'kernel').mkdir(parents=True)
    shutil.copytree(y700, src / 'y700', dirs_exist_ok=True)
    shutil.copytree(opd, src / 'opd/y700', dirs_exist_ok=True)
    shutil.copytree(core, src / 'kernel', dirs_exist_ok=True)
    shutil.copy2(core_opd / 'A840TurnipAccelerator.h', src / 'opd/A840TurnipAccelerator.h')
    shutil.copy2(package / 'gpu_abi.h', src / 'gpu_abi.h')
    if clx_header is not None:
        shutil.copy2(clx_header, src / 'opd/y700/A840ClxOpd.h')
    bridge_c_src.unlink(missing_ok=True)
    archive.unlink(missing_ok=True)
    objs_dir.mkdir(parents=True, exist_ok=True)

    # The annotator rewrites C headers in place.  Work on the staged copy so
    # the checked-in vendor tree stays byte-for-byte what UPSTREAM records.
    ptrauth_dirs = [src / rel for rel in PTRAUTH_HEADER_DIRS]
    ptrauth_annotated = annotate_c_abi_headers(ptrauth_dirs, label='y700-a840',
                                               bridge_c_path=bridge_c_src)
    bridge_text = bridge_c_src.read_text() if bridge_c_src.is_file() else ''
    bridge_functions = len(re.findall(r'\b__iceland_cb_bridge_[A-Za-z0-9_]+\s*\(', bridge_text))
    bridge_includes = tuple(x for d in ptrauth_dirs for x in ('-I', str(d)))
    defines = (() if args.bootable else ('-DA840_OPD_COMPILE_ONLY',)) + OPD_BASE_DEFINES

    common_includes = [
        '-I', str(src / 'opd'),
        '-I', str(src / 'opd/y700'),
        '-I', str(src / 'y700/drivers/soc/gpu/baldur'),
        '-I', str(src / 'y700/drivers/soc/gpu/baldur/smmu'),
        '-I', str(src / 'y700/drivers/soc/gpu'),
        '-I', str(src / 'y700/drivers/soc/gpu/Sm8750Gpu'),
        '-I', str(src / 'y700/drivers/soc/gpu/Sm8750Gpu/adreno830'),
        '-I', str(src / 'y700/drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750'),
        '-I', str(src / 'y700/drivers/soc/gpu/Sm8750Gpu/board'),
        '-I', str(src / 'y700/drivers/soc/gpu/Sm8750Gpu/kits/AdrenoPM4'),
        '-I', str(src / 'y700/drivers/soc/frametrace'),
        '-I', str(src / 'y700/drivers/common/include'),
        '-I', str(src / 'y700/drivers/common/rpmh'),
        '-I', str(src / 'y700/drivers/common/scm'),
        '-I', str(src / 'kernel'),
        '-I', str(src / 'kernel/ArmSmmu4K'),
        '-I', str(src),
    ]
    osfmk_include = tree / '.cache/xnu-work/osfmk'
    if osfmk_include.is_dir():
        common_includes += ['-I', str(osfmk_include)]

    def compile_cpp(source: Path, dst: Path, extra=()):
        cmd, i = [], 0
        while i < len(argv):
            val = argv[i]
            if val == rec['file']:
                cmd.append(str(source))
            elif val == '-o':
                cmd += ['-o', str(dst)]
                i += 1
            elif val in ('-MF', '-MT', '-MQ', '-MJ'):
                i += 1
            elif val in ('-MD', '-MMD', '-MP'):
                pass
            elif val == '-Xclang' and i + 1 < len(argv) and argv[i + 1].startswith('-W'):
                i += 1
            elif not val.startswith('-W'):
                cmd.append(val)
            i += 1
        cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-missing-field-initializers',
                '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-missing-designated-field-initializers',
                '-Wno-unused-variable', '-Wno-unused-function', '-Wno-unused-const-variable',
                '-Wno-unused-but-set-variable', '-Wno-unknown-warning-option', '-Wno-overloaded-virtual',
                '-Wno-implicit-int-conversion',
                *defines,
                *common_includes, *extra]
        run(cmd, cwd=rec['directory'])

    def compile_c(source: Path, dst: Path, extra=()):
        cmd, i = [], 0
        while i < len(argv):
            val = argv[i]
            if val == rec['file']:
                cmd += ['-x', 'c', str(source)]
            elif val == '-o':
                cmd += ['-o', str(dst)]
                i += 1
            elif val in ('-MF', '-MT', '-MQ', '-MJ', '-x'):
                i += 1
            elif val == '-mllvm' and i + 1 < len(argv) and 'global-dtor' in argv[i + 1]:
                i += 1
            elif val in ('-xc++', '--driver-mode=g++', '-MD', '-MMD', '-MP', '-fno-rtti', '-fno-exceptions',
                         '-fapple-kext', '-fno-use-cxa-atexit', '-fsized-deallocation',
                         '-fc++-static-destructors=none') or val.startswith('-std=') or val.startswith('-stdlib='):
                pass
            elif val == '-Xclang' and i + 1 < len(argv) and (argv[i + 1].startswith('-W') or
                                                             'c++' in argv[i + 1]):
                i += 1
            elif not val.startswith('-W'):
                cmd.append(val)
            i += 1
        cmd += ['-std=gnu11', '-ffreestanding', '-fno-builtin', '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-Wno-unused-variable',
                '-Wno-unused-function', '-Wno-unknown-warning-option', '-Wno-unused-command-line-argument',
                '-Wno-implicit-int-conversion',
                *defines,
                *common_includes, *extra]
        # XNU compiles C with -mkernel; without it the C object gets the user
        # arm64e ABI and the link gate sees a user/kernel ABI mix.
        require('-mkernel' in cmd, 'C compile recipe lost -mkernel; arm64e ABI would be user, not kernel')
        run(cmd, cwd=rec['directory'])

    objects = []
    cpp_count = c_count = 0
    for rel in selected:
        source = src / 'y700' / rel
        if source.suffix == '.cpp':
            dst = objs_dir / (source.stem + '.o')
            compile_cpp(source, dst)
            cpp_count += 1
        elif source.suffix == '.c':
            dst = objs_dir / (source.stem + '.o')
            compile_c(source, dst)
            c_count += 1
        else:
            raise SystemExit(f'FATAL: unexpected source suffix for {rel}')
        objects.append(dst)

    bridge_objects = []
    if bridge_functions:
        bridge_obj = objs_dir / 'c_ptrauth_bridges_y700.o'
        compile_c(bridge_c_src, bridge_obj, bridge_includes)
        objects.append(bridge_obj)
        bridge_objects.append(bridge_obj.name)

    run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)])
    members = [line.strip() for line in run(['xcrun', 'ar', 't', str(archive)]).splitlines()
               if line.strip() and not line.strip().startswith('__.SYMDEF')]
    require(sorted(members) == sorted(p.name for p in objects),
            'archive members do not match compiled objects')

    source_hashes = {}
    for rel in selected:
        source_hashes[rel] = sha(y700 / rel)
    ptrauth_header_hashes = {}
    for d in ptrauth_dirs:
        for header in sorted(d.glob('*.h')):
            if '__ptrauth' in header.read_text():
                ptrauth_header_hashes[header.relative_to(src).as_posix()] = sha(header)
    report = {
        'schema_version': 1,
        'slice': 'y700-a840-bootable' if args.bootable else 'y700-a840-compile-only',
        'tree': str(tree),
        'device': str(device),
        'xnu_compile_record': RECORD_REL,
        'xnu_compile_record_sha256': sha(recipe_path),
        'xnu_compile_record_file': rec.get('file'),
        'xnu_compile_record_directory': rec.get('directory'),
        'iceland_vm16k_in_compile_record': False,
        'upstream_manifest': str((y700 / 'UPSTREAM').relative_to(device)),
        'upstream_manifest_sha256': upstream_manifest_sha,
        'upstream_files_verified': len(manifest_entries),
        'upstream_source_entries_verified': len(all_sources),
        'bootargs_profile': str(bootargs_profile.relative_to(device)),
        'bootargs_profile_sha256': sha(bootargs_profile),
        'bootargs_validation': bootargs_output,
        'sources': source_hashes,
        'source_count': len(selected),
        'excluded_sources': sorted(excluded),
        'cpp_objects': cpp_count,
        'c_objects': c_count,
        'objects': [p.name for p in objects],
        'archive': str(archive.relative_to(tree)),
        'archive_sha256': sha(archive),
        'archive_bytes': archive.stat().st_size,
        'defines': [d[2:] for d in defines],
        'bootable': bool(args.bootable),
        'clx_source': 'a6xx-catalog' if args.bootable else 'protocol-fixture',
        'clx_header': clx_header.name if clx_header is not None else None,
        'clx_header_sha256': sha(clx_header) if clx_header is not None else None,
        'ptrauth_c_abi_annotations_applied': True,
        'ptrauth_callback_declarations_annotated': ptrauth_annotated,
        'ptrauth_c_parameter_bridges': bridge_functions,
        'ptrauth_header_dirs': list(PTRAUTH_HEADER_DIRS),
        'ptrauth_header_hashes': ptrauth_header_hashes,
        'ptrauth_bridge_c': bridge_c_src.name if bridge_functions else None,
        'ptrauth_bridge_objects': bridge_objects,
        'turnipmetal_core_archive_included': False,
        'linked_into_xnu': False,
        'xnu_image_modified': False,
        'old_adreno740_linked': False,
        'device_touched': False,
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    mode = 'bootable' if args.bootable else 'compile-only'
    print(f'SUCCESS Y700 A840 {mode}: {len(selected)} source objects ({cpp_count} C++, {c_count} C), '
          f'{len(objects)} archive objects ({bridge_functions} ptrauth bridges) '
          f'-> {archive} ({archive.stat().st_size} B); report: {report_path}; no XNU link')


if __name__ == '__main__':
    main()
