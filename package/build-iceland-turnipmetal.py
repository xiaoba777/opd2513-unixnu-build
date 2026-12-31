#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the vendored TurnipMetal kernel core and display provider for OPD2513's 4 KiB XNU.

The C2 host gate is compile-only: this produces build/turnipmetal/libTurnipMetal.a
from package/turnipmetal's vendored sources and OPD display provider using the
compile arguments of an OPD XNU 4 KiB kernel build. It does not link the archive
into XNU, create a bootable image or publish a GPU service. The existing 16 KiB
NativeMetal image is left untouched.

Usage:
    python3 package/build-iceland-turnipmetal.py --tree "$TREE" --device "$DEVICE" --compile-only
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


def require(cond, msg):
    if not cond:
        raise SystemExit(f'FATAL: {msg}')


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cmd, **kw):
    res = subprocess.run([str(x) for x in cmd], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    if res.returncode != 0:
        raise SystemExit(f'Command failed ({res.returncode}): {cmd}\n{res.stdout[-6000:]}')
    return res.stdout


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
    gpu_abi = package / 'gpu_abi.h'
    kernel_dir = package / 'kernel'
    display_header = package / 'TurnipMetalDisplay.h'
    opd_dir = package / 'opd'
    require(package.is_dir(), f'missing {package}')
    require(gpu_abi.is_file(), f'missing {gpu_abi}')
    require(kernel_dir.is_dir(), f'missing {kernel_dir}')
    require(display_header.is_file(), f'missing {display_header}')
    require((opd_dir / 'TurnipMetalDisplayProvider.cpp').is_file(),
            f'missing {opd_dir}/TurnipMetalDisplayProvider.cpp')
    require(bool(re.search(r'\bGpuAbiVersion\s*=\s*2\b', gpu_abi.read_text())),
            'gpu_abi.h is not GpuAbiVersion 2')
    require((package / 'UPSTREAM').is_file(), 'missing package/turnipmetal/UPSTREAM')

    defconfig = device / 'configs/iceland_macos_defconfig'
    defconfig_vm16k = None
    if defconfig.is_file():
        defconfig_vm16k = bool(re.search(r'ICELAND_VM16K', defconfig.read_text()))

    recipe_path = tree / RECORD_REL
    require(recipe_path.is_file(), f'missing XNU compile record {recipe_path}')
    rec = json.loads(recipe_path.read_text().strip().rstrip(','))
    argv = rec['arguments']
    require(not any('ICELAND_VM16K' in a for a in argv),
            'XNU compile record is VM16K; the TurnipMetal core requires 4 KiB kernel pages')
    require(any(a == '-fapple-kext' for a in argv), 'compile record is not an XNU kext compile')
    require(any(a == '-std=gnu++2b' for a in argv), 'compile record is not the C++ XNU toolchain recipe')

    out = tree / 'build/turnipmetal'
    src = out / 'src'
    objs_dir = out / 'objs'
    bridge_c_src = out / 'c_ptrauth_bridges_turnipmetal.c'
    archive = out / 'libTurnipMetal.a'
    report_path = out / 'build-report.json'
    if src.exists():
        shutil.rmtree(src)
    if objs_dir.exists():
        shutil.rmtree(objs_dir)
    out.mkdir(parents=True, exist_ok=True)
    (src / 'kernel').mkdir(parents=True)
    shutil.copytree(kernel_dir, src / 'kernel', dirs_exist_ok=True)
    shutil.copy2(gpu_abi, src / 'gpu_abi.h')
    shutil.copy2(display_header, src / 'TurnipMetalDisplay.h')
    shutil.copytree(opd_dir, src / 'opd', dirs_exist_ok=True)
    bridge_c_src.unlink(missing_ok=True)
    archive.unlink(missing_ok=True)
    objs_dir.mkdir(parents=True, exist_ok=True)

    # The annotator rewrites C headers in place. Work on the staged copy so the
    # checked-in vendor tree stays byte-for-byte what UPSTREAM records.
    ptrauth_annotated = annotate_c_abi_headers([src / 'kernel/ArmSmmu4K'], label='turnipmetal',
                                               bridge_c_path=bridge_c_src)
    bridge_text = bridge_c_src.read_text() if bridge_c_src.is_file() else ''
    bridge_functions = len(re.findall(r'\b__iceland_cb_bridge_[A-Za-z0-9_]+\s*\(', bridge_text))

    common_includes = [
        '-I', str(src),
        '-I', str(src / 'kernel'),
        '-I', str(src / 'kernel/ArmSmmu4K'),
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
                *common_includes, *extra]
        # XNU compiles C with -mkernel; without it the C object gets the user
        # arm64e ABI and the link gate sees a user/kernel ABI mix.
        require('-mkernel' in cmd, 'C compile recipe lost -mkernel; arm64e ABI would be user, not kernel')
        run(cmd, cwd=rec['directory'])

    objects = []

    cpp_sources = sorted((src / 'kernel').glob('*.cpp'))
    opd_sources = sorted((src / 'opd').glob('*.cpp'))
    c_sources = sorted((src / 'kernel/ArmSmmu4K').glob('*.c'))
    require(cpp_sources, 'no TurnipMetal core C++ sources found')
    require(opd_sources, 'no TurnipMetal display provider C++ sources found')
    require(c_sources, 'no ArmSmmu4K C sources found')

    for source in cpp_sources:
        dst = objs_dir / (source.stem + '.o')
        compile_cpp(source, dst)
        objects.append(dst)
    for source in c_sources:
        dst = objs_dir / (source.stem + '.o')
        compile_c(source, dst)
        objects.append(dst)
    for source in opd_sources:
        dst = objs_dir / (source.stem + '.o')
        compile_cpp(source, dst)
        objects.append(dst)
    if bridge_c_src.is_file() and bridge_c_src.stat().st_size:
        bridge_obj = objs_dir / 'c_ptrauth_bridges_turnipmetal.o'
        compile_c(bridge_c_src, bridge_obj, ('-I', str(src / 'kernel/ArmSmmu4K')))
        objects.append(bridge_obj)

    run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)])
    # BSD ar also writes a __.SYMDEF SORTED symbol-table member, which is not
    # one of the compiled objects.
    members = [line.strip() for line in run(['xcrun', 'ar', 't', str(archive)]).splitlines()
               if line.strip() and not line.strip().startswith('__.SYMDEF')]
    require(sorted(members) == sorted(p.name for p in objects),
            'archive members do not match compiled objects')

    source_hashes = {}
    for path in sorted(src.rglob('*')):
        if path.is_file() and path.suffix in ('.c', '.cpp', '.h', '.hpp'):
            source_hashes[path.relative_to(src).as_posix()] = sha(path)

    report = {
        'schema_version': 1,
        'slice': 'c2-compile-only',
        'tree': str(tree),
        'device': str(device),
        'xnu_compile_record': RECORD_REL,
        'xnu_compile_record_sha256': sha(recipe_path),
        'xnu_compile_record_file': rec.get('file'),
        'xnu_compile_record_directory': rec.get('directory'),
        'iceland_vm16k_in_compile_record': False,
        'defconfig_has_iceland_vm16k': defconfig_vm16k,
        'kernel_page_size': '4 KiB (ICELAND_VM16K absent; PAGE_SIZE is a runtime variable)',
        'gpu_abi_version': 2,
        'gpu_abi_sha256': sha(gpu_abi),
        'upstream_manifest': str(package / 'UPSTREAM'),
        'upstream_manifest_sha256': sha(package / 'UPSTREAM'),
        'sources': source_hashes,
        'bridge_c': bridge_c_src.name if bridge_c_src.is_file() and bridge_c_src.stat().st_size else None,
        'ptrauth_c_abi_annotations_applied': True,
        'ptrauth_callback_declarations_annotated': ptrauth_annotated,
        'ptrauth_c_parameter_bridges': bridge_functions,
        'objects': [p.name for p in objects],
        'archive': str(archive.relative_to(tree)),
        'archive_sha256': sha(archive),
        'archive_bytes': archive.stat().st_size,
        'linked_into_xnu': False,
        'xnu_image_modified': False,
        'old_adreno740_linked': False,
        'device_touched': False,
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(f'SUCCESS TurnipMetal kernel compile-only: {len(objects)} objects -> {archive} '
          f'({archive.stat().st_size} B); report: {report_path}; no XNU link')


if __name__ == '__main__':
    main()
