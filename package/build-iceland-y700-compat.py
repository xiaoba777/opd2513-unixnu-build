#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the legacy ArmSmmu4K compatibility archive for the Y700 4K link.

The Y700 GPU stack uses the newer ArmSmmu4K subset in
package/turnipmetal/kernel/ArmSmmu4K.  OPD's IrisMmu video driver still uses
the upstream 4K kit's Live/Program API, whose signatures were removed or
changed in the newer kit.  This archive compiles the upstream kit's Context,
Program and Live objects and renames the three symbols that collide with the
new kit, so both generations can coexist in the final XNU image.  This builder
does not run the final XNU link or touch the tablet.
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
RENAMES = {
    'ArmSmmu4KEncodeContext': 'ArmSmmu4KLegacyEncodeContext',
    'ArmSmmu4KSyncContextTlb': 'ArmSmmu4KLegacySyncContextTlb',
    'ArmSmmu4KSyncContextTlbPages': 'ArmSmmu4KLegacySyncContextTlbPages',
}
SOURCES = ('ArmSmmu4KContext.c', 'ArmSmmu4KProgram.c', 'ArmSmmu4KLive.c')
COMPAT_SOURCE = 'package/turnipmetal/opd/compat/IcelandLegacyGpuCompat.cpp'
LEGACY_GPU_HOOKS = (
    '_iceland_adreno840_irq_diag', '_iceland_gpu_display_latched', '_iceland_gpu_input_boost',
    '_iceland_gpu_limit_status', '_iceland_gpu_panel_sample', '_iceland_gpu_policy_telemetry',
    '_iceland_gpu_real_mhz', '_iceland_gpu_sleep', '_iceland_gpu_telemetry',
    '_native_adreno_arm_display_watch', '_native_adreno_disarm_display_watch',
    '_native_adreno_fences', '_native_adreno_fences_detail',
    '_native_adreno_register_display_wake', '_native_adreno_surface_fence',
    '_native_gpu_trace_enabled', '_native_gpu_trace_record',
)
REQUIRED_EXPORTS = (
    '_ArmSmmu4KDisableOwnedContext',
    '_ArmSmmu4KLiveAudit',
    '_ArmSmmu4KLiveMapContextBatchExclusive',
    '_ArmSmmu4KLivePrepare',
    '_ArmSmmu4KLiveUpdateContextBatch',
    '_ArmSmmu4KProgramDisabledContext',
    '_ArmSmmu4KValidateContextReadback',
    '_ArmSmmu4KLegacyEncodeContext',
    '_ArmSmmu4KLegacySyncContextTlb',
    '_ArmSmmu4KLegacySyncContextTlbPages',
    *LEGACY_GPU_HOOKS,
)
FORBIDDEN_EXPORTS = ('_ArmSmmu4KEncodeContext', '_ArmSmmu4KSyncContextTlb',
                     '_ArmSmmu4KSyncContextTlbPages')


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=Path.cwd())
    parser.add_argument('--device', type=Path,
                        default=Path(os.environ.get('UNIXNU_DEVICE', str(DEVICE_DEFAULT))))
    args = parser.parse_args()

    tree = args.tree.resolve()
    device = args.device.resolve()
    unixnu = (device.parent / 'UniXNU').resolve()
    kit_dir = tree / 'kits/ArmSmmu4K'
    if not kit_dir.is_dir():
        kit_dir = unixnu / 'kits/ArmSmmu4K'
    for rel in SOURCES:
        require((kit_dir / rel).is_file(), f'missing legacy kit source {kit_dir / rel}')
    compat_source = device / COMPAT_SOURCE
    require(compat_source.is_file(), f'missing compatibility source {compat_source}')

    recipe_path = tree / RECORD_REL
    require(recipe_path.is_file(), f'missing XNU compile record {recipe_path}')
    rec = json.loads(recipe_path.read_text().strip().rstrip(','))
    argv = rec['arguments']
    require(not any('ICELAND_VM16K' in arg for arg in argv),
            'XNU compile record is VM16K; the compatibility objects require 4 KiB kernel pages')
    require(any(arg == '-fapple-kext' for arg in argv),
            'compile record is not an XNU kext compile')

    out = tree / 'build/y700-a840-compat'
    objs_dir = out / 'objs'
    archive = out / 'libY700A840Compat.a'
    report_path = out / 'build-report.json'
    bridge_c_src = out / 'c_ptrauth_bridges_y700_compat.c'
    if objs_dir.exists():
        shutil.rmtree(objs_dir)
    objs_dir.mkdir(parents=True, exist_ok=True)
    bridge_c_src.unlink(missing_ok=True)
    archive.unlink(missing_ok=True)

    annotate_c_abi_headers([kit_dir], label='y700-smmu-compat',
                           bridge_c_path=bridge_c_src)
    bridge_functions = len(re.findall(r'\b__iceland_cb_bridge_[A-Za-z0-9_]+\s*\(',
                                      bridge_c_src.read_text() if bridge_c_src.is_file() else ''))

    common_includes = ['-I', str(kit_dir)]
    osfmk_include = tree / '.cache/xnu-work/osfmk'
    if osfmk_include.is_dir():
        common_includes += ['-I', str(osfmk_include)]

    rename_defines = tuple(f'-D{old}={new}' for old, new in RENAMES.items())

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
            elif val in ('-xc++', '--driver-mode=g++', '-MD', '-MMD', '-MP', '-fno-rtti',
                         '-fno-exceptions', '-fapple-kext', '-fno-use-cxa-atexit',
                         '-fsized-deallocation', '-fc++-static-destructors=none') or \
                    val.startswith('-std=') or val.startswith('-stdlib='):
                pass
            elif val == '-Xclang' and i + 1 < len(argv) and \
                    (argv[i + 1].startswith('-W') or 'c++' in argv[i + 1]):
                i += 1
            elif not val.startswith('-W'):
                cmd.append(val)
            i += 1
        cmd += ['-std=gnu11', '-ffreestanding', '-fno-builtin', '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-Wno-unused-variable',
                '-Wno-unused-function', '-Wno-unknown-warning-option',
                '-Wno-unused-command-line-argument', *rename_defines, *common_includes, *extra]
        require('-mkernel' in cmd, 'C compile recipe lost -mkernel')
        run(cmd, cwd=rec['directory'])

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
        cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                '-Wno-missing-field-initializers', '-Wno-unnecessary-virtual-specifier',
                '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-missing-designated-field-initializers',
                '-Wno-unused-variable', '-Wno-unused-function', '-Wno-unused-const-variable',
                '-Wno-unused-but-set-variable', '-Wno-unknown-warning-option',
                '-Wno-overloaded-virtual', *common_includes, *extra]
        require('-mkernel' in cmd, 'C++ compile recipe lost -mkernel')
        run(cmd, cwd=rec['directory'])

    objects = []
    for rel in SOURCES:
        src = kit_dir / rel
        dst = objs_dir / (Path(rel).stem + '.o')
        compile_c(src, dst)
        objects.append(dst)
    compat_obj = objs_dir / 'IcelandLegacyGpuCompat.o'
    compile_cpp(compat_source, compat_obj)
    objects.append(compat_obj)
    if bridge_functions:
        raise SystemExit('FATAL: legacy SMMU annotations generated unexpected C parameter bridges')
    run(['xcrun', 'ar', 'rcs', archive, *map(str, objects)])
    members = [line.strip() for line in run(['xcrun', 'ar', 't', archive]).splitlines()
               if line.strip() and 'SYMDEF' not in line]
    require(sorted(members) == sorted(p.name for p in objects),
            'archive members do not match compiled objects')

    defined = set()
    for line in run(['xcrun', 'nm', '-gU', archive]).splitlines():
        parts = line.split()
        if len(parts) >= 3:
            defined.add(parts[-1])
    missing = sorted(set(REQUIRED_EXPORTS) - defined)
    require(not missing, f'compat archive is missing required exports: {missing}')
    forbidden = sorted(set(FORBIDDEN_EXPORTS) & defined)
    require(not forbidden, f'compat archive still exports conflicting symbols: {forbidden}')

    report = {
        'schema_version': 1,
        'slice': 'y700-a840-smmu-compat',
        'tree': str(tree),
        'device': str(device),
        'xnu_compile_record': RECORD_REL,
        'xnu_compile_record_sha256': sha(recipe_path),
        'legacy_kit': str(kit_dir),
        'legacy_kit_source_sha256': {rel: sha(kit_dir / rel) for rel in SOURCES},
        'compat_source': COMPAT_SOURCE,
        'compat_source_sha256': sha(compat_source),
        'symbol_renames': dict(RENAMES),
        'objects': [p.name for p in objects],
        'archive': str(archive.relative_to(tree)),
        'archive_sha256': sha(archive),
        'archive_bytes': archive.stat().st_size,
        'required_exports': sorted(REQUIRED_EXPORTS),
        'legacy_gpu_hook_exports': sorted(LEGACY_GPU_HOOKS),
        'forbidden_exports': sorted(FORBIDDEN_EXPORTS),
        'ptrauth_c_parameter_bridges': bridge_functions,
        'linked_into_xnu': False,
        'xnu_image_modified': False,
        'device_touched': False,
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(f'SUCCESS Y700 A840 SMMU compatibility: {len(objects)} objects -> {archive} '
          f'({archive.stat().st_size} B); renamed {len(RENAMES)} symbols; report: {report_path}')


if __name__ == '__main__':
    main()
