#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the imported Y700 A840 GPU hardware stack against OPD's 4 KiB XNU.

This is a compile-only gate.  It builds the static first-link object set of
the Y700 A840 stack (the source list in package/turnipmetal/y700/SOURCES,
minus the native-kext service/accelerator/display/glue units), using the
same OPD XNU compile record as the TurnipMetal core gate.  It never links the
objects into XNU, creates a bootable image or touches the tablet.

The TurnipMetal kernel core is deliberately not compiled here: the existing
package/build-iceland-turnipmetal.py gate owns it.  A later link-only gate
must combine the two archives.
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

DEVICE_DEFAULT = Path(__file__).resolve().parents[1]
RECORD_REL = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'

# Native kext service/accelerator/display/glue units are not part of the
# static 4K KMD.  The OPD runtime accelerator and display provider replace
# them.  BaldurGpuTries.cpp stays because BaldurGpuWatch.cpp calls its
# none-stays counter read/write; recovery itself remains disabled in this
# first static path.
EXCLUDED = {
    'drivers/soc/gpu/baldur/BaldurGpu.cpp',
    'drivers/soc/gpu/baldur/BaldurGpuAccelerator.cpp',
    'drivers/soc/gpu/baldur/BaldurGpuDisplay.cpp',
    'drivers/common/kext/NativeKextGlue.cpp',
}

# C headers that cross C/C++ TUs may still need the same ptrauth ABI
# annotations the core gate applies.  This first compile gate does not apply
# them; the report records that explicitly.
PTRAUTH_ANNOTATIONS_APPLIED = False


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=Path.cwd())
    parser.add_argument('--device', type=Path,
                        default=Path(os.environ.get('UNIXNU_DEVICE', str(DEVICE_DEFAULT))))
    parser.add_argument('--compile-only', action='store_true',
                        help='required: build the archive only; never link it into XNU')
    args = parser.parse_args()
    if not args.compile_only:
        parser.error('this batch only supports --compile-only; it never links the archive into XNU')

    tree = args.tree.resolve()
    device = args.device.resolve()
    package = device / 'package/turnipmetal'
    y700 = package / 'y700'
    opd = package / 'opd/y700'
    core = package / 'kernel'
    sources_file = y700 / 'SOURCES'
    require(y700.is_dir(), f'missing {y700}')
    require(opd.is_dir(), f'missing {opd}')
    require(core.is_dir(), f'missing {core}')
    require(sources_file.is_file(), f'missing {sources_file}')
    require((opd / 'Profile.h').is_file(), 'missing OPD Profile.h')
    require((opd / 'BaldurGpuBoard.h').is_file(), 'missing OPD BaldurGpuBoard.h')
    require((opd / 'baldur/StockFirmware.h').is_file(), 'missing OPD StockFirmware.h')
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
    shutil.copy2(package / 'gpu_abi.h', src / 'gpu_abi.h')
    archive.unlink(missing_ok=True)
    objs_dir.mkdir(parents=True, exist_ok=True)

    common_includes = [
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
                '-DA840_OPD_COMPILE_ONLY', '-DA830_FENCE_WAIT_SLICE_US=4000',
                '-DSM8750_GPU_STOCK_FIRMWARE="baldur/StockFirmware.h"',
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
                         '-fapple-kext', '-fno-use-cxa-atexit', '-mkernel', '-fsized-deallocation',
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
                '-DA840_OPD_COMPILE_ONLY', '-DA830_FENCE_WAIT_SLICE_US=4000',
                '-DSM8750_GPU_STOCK_FIRMWARE="baldur/StockFirmware.h"',
                *common_includes, *extra]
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

    run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)])
    members = [line.strip() for line in run(['xcrun', 'ar', 't', str(archive)]).splitlines()
               if line.strip() and not line.strip().startswith('__.SYMDEF')]
    require(sorted(members) == sorted(p.name for p in objects),
            'archive members do not match compiled objects')

    source_hashes = {}
    for rel in selected:
        source_hashes[rel] = sha(y700 / rel)
    report = {
        'schema_version': 1,
        'slice': 'y700-a840-compile-only',
        'tree': str(tree),
        'device': str(device),
        'xnu_compile_record': RECORD_REL,
        'xnu_compile_record_sha256': sha(recipe_path),
        'xnu_compile_record_file': rec.get('file'),
        'xnu_compile_record_directory': rec.get('directory'),
        'iceland_vm16k_in_compile_record': False,
        'sources': source_hashes,
        'source_count': len(selected),
        'excluded_sources': sorted(excluded),
        'cpp_objects': cpp_count,
        'c_objects': c_count,
        'objects': [p.name for p in objects],
        'archive': str(archive.relative_to(tree)),
        'archive_sha256': sha(archive),
        'archive_bytes': archive.stat().st_size,
        'defines': ['A840_OPD_COMPILE_ONLY', 'A830_FENCE_WAIT_SLICE_US=4000',
                    'SM8750_GPU_STOCK_FIRMWARE="baldur/StockFirmware.h"'],
        'ptrauth_c_abi_annotations_applied': PTRAUTH_ANNOTATIONS_APPLIED,
        'turnipmetal_core_archive_included': False,
        'linked_into_xnu': False,
        'xnu_image_modified': False,
        'old_adreno740_linked': False,
        'device_touched': False,
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(f'SUCCESS Y700 A840 compile-only: {len(objects)} objects ({cpp_count} C++, {c_count} C) '
          f'-> {archive} ({archive.stat().st_size} B); report: {report_path}; no XNU link')


if __name__ == '__main__':
    main()
