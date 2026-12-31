#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Relocatable link-only gate for TurnipMetal core + Y700 A840 objects.

The gate loads the intended first static core selection and the Y700 compile
gate archive into one arm64e relocatable object with `ld -r`.  The retired C2
A840GpuAdapter, A840GpuRing, A840GpuSmmu, A840TurnipGpuContext and
A840GpuHangMonitor objects are removed from the core archive before linking.
The old hang monitor is retired with them: the Y700 BaldurGpuWatch path owns
hang sampling in this route.  This gate does not run the final XNU link, build
a bootable image or touch the tablet.  The existing 4K XNU kernel image is read
only as a symbol reference for unresolved-symbol classification.

The `ld -r` combined object is a validation-only artifact.  Do not pass it to
the final XNU link: in R39 its 10 IOSurface N_ABS `.original` adapter stubs lost
their branch immediates and XnuPrelink rejected the result.  The final link
must force-load the filtered core archive and Y700 archive directly and add the
legacy compatibility archive; see `package/turnipmetal/y700/PORTING.md`.

Checks:
- both archive reports match the archive contents and record the C-ABI
  ptrauth annotation pass;
- the excluded Y700 native-kext accelerator/display/glue objects are absent,
  BaldurGpu.o is present, and the combined object defines baldur_gpu_probe;
- the retired C2 core objects are filtered out and the required OPD
  accelerator/display and new ArmSmmu4K objects are present;
- only the core A840TurnipAccelerator object references GpuStart; the Y700
  platform hands its config to it instead of starting a second device;
- ld -r succeeds with no warnings (including arm64e ABI mismatches or duplicate
  strong symbols);
- every undefined symbol not defined by the 4K XNU baseline is in
  package/turnipmetal/y700/LINK_UNRESOLVED.txt.  Both a new unexpected
  unresolved symbol and a stale allowlist entry fail the gate; trim the
  allowlist when a dependency is resolved.
- with --require-bootable, the Y700 report must record the real A6XX-catalog
  CLX source and must not define A840_OPD_COMPILE_ONLY.

Usage:
    python3 package/link-iceland-y700-a840.py --tree "$TREE" --device "$DEVICE" --link-only
    python3 package/link-iceland-y700-a840.py --tree "$TREE" --device "$DEVICE" --link-only --require-bootable
"""
import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

DEVICE_DEFAULT = Path(__file__).resolve().parents[1]
RECORD_REL = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
CORE_ARCHIVE_REL = 'build/turnipmetal/libTurnipMetal.a'
CORE_REPORT_REL = 'build/turnipmetal/build-report.json'
Y700_ARCHIVE_REL = 'build/y700-a840/libY700A840.a'
Y700_REPORT_REL = 'build/y700-a840/build-report.json'
BASELINE_KERNEL_REL = ('build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/'
                       'mach.development.bcm2837.unstripped')
OUT_REL = 'build/y700-a840-link'
ALLOWLIST_REL = 'package/turnipmetal/y700/LINK_UNRESOLVED.txt'

EXCLUDED_OBJECTS = (
    'BaldurGpuAccelerator.o',
    'BaldurGpuDisplay.o',
    'NativeKextGlue.o',
)
EXCLUDED_SOURCES = (
    'drivers/soc/gpu/baldur/BaldurGpuAccelerator.cpp',
    'drivers/soc/gpu/baldur/BaldurGpuDisplay.cpp',
    'drivers/common/kext/NativeKextGlue.cpp',
)
REQUIRED_Y700_OBJECTS = (
    'BaldurGpu.o',
)

BOOTSTRAP_PROBE_SYMBOL = '_baldur_gpu_probe'

# The first Y700 static link keeps the core Gpu*/ArmSmmu4K objects, OPD's
# runtime accelerator and the display provider.  The old C2 GPU hardware layer
# and its A840GpuHangMonitor may stay in the core compile archive for
# reference/host tests, but they must not share the link with the Y700 hardware
# layer.  Y700's BaldurGpuWatch owns hang sampling in this route.
EXCLUDED_CORE_OBJECTS = (
    'A840GpuAdapter.o',
    'A840GpuRing.o',
    'A840GpuSmmu.o',
    'A840TurnipGpuContext.o',
    'A840GpuHangMonitor.o',
)
REQUIRED_CORE_OBJECTS = (
    'A840TurnipAccelerator.o',
    'TurnipMetalDisplayProvider.o',
    'ArmSmmu4KContext.o',
    'ArmSmmu4KPaged.o',
    'ArmSmmu4KProgram.o',
)

# The OPD runtime accelerator is the sole owner of GpuStart in the static
# route.  The Y700 platform's native publish path now calls
# a840::A840TurnipAcceleratorPublish instead of creating a second owner.
GPU_START_SYMBOL = '__Z8GpuStartP9GpuDeviceP9IOService15GpuDeviceConfig'
GPU_START_CALLERS_ALLOWED = (('core', 'A840TurnipAccelerator.o'),)


def require(cond, msg):
    if not cond:
        raise SystemExit(f'FATAL: {msg}')


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cmd, **kw):
    res = subprocess.run([str(x) for x in cmd], text=True, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, **kw)
    if res.returncode != 0:
        raise SystemExit(f'Command failed ({res.returncode}): {cmd}\n'
                         f'--- stdout ---\n{res.stdout[-4000:]}\n'
                         f'--- stderr ---\n{res.stderr[-4000:]}')
    return res.stdout, res.stderr


def archive_members(path: Path):
    out, _ = run(['xcrun', 'ar', 't', path])
    return [line.strip() for line in out.splitlines()
            if line.strip() and not line.strip().startswith('__.SYMDEF')]


def nm_symbols(path: Path, flags):
    out, _ = run(['xcrun', 'nm', *flags, path])
    # macOS `nm -u` prints bare symbol names (one field), while `nm -gU`
    # prints address/type/name (three fields).  In both cases the last field
    # is the symbol; skip only blank lines and any file-name headers.
    return {line.split()[-1] for line in out.splitlines()
            if line.strip() and not line.strip().endswith(':')}


def read_report(path: Path):
    require(path.is_file(), f'missing compile-gate report {path}')
    try:
        return json.loads(path.read_text())
    except json.JSONDecodeError as exc:
        raise SystemExit(f'FATAL: cannot parse {path}: {exc}')


def check_archive(label, archive: Path, archive_rel: str, report: dict,
                  members, excluded_sources=None):
    require(archive.is_file(), f'missing {label} archive {archive}')
    require(report.get('archive') == archive_rel,
            f'{label} report archive is {report.get("archive")!r}, expected {archive_rel!r}')
    require(report.get('archive_sha256') == sha(archive),
            f'{label} archive SHA-256 does not match its report')
    report_objects = report.get('objects')
    require(isinstance(report_objects, list) and sorted(report_objects) == sorted(members),
            f'{label} archive members do not match its report objects')
    require(report.get('ptrauth_c_abi_annotations_applied') is True,
            f'{label} report says the C-ABI ptrauth annotation pass was not applied')
    require(int(report.get('ptrauth_callback_declarations_annotated', 0)) > 0,
            f'{label} report has no ptrauth callback declarations annotated')
    for flag in ('linked_into_xnu', 'xnu_image_modified', 'old_adreno740_linked', 'device_touched'):
        require(report.get(flag) is False, f'{label} report has unexpected {flag}={report.get(flag)!r}')
    if excluded_sources is not None:
        actual = set(report.get('excluded_sources') or ())
        require(set(excluded_sources) <= actual,
                f'{label} report does not record all excluded native-kext sources')
        require(report.get('turnipmetal_core_archive_included') is False,
                f'{label} report says the TurnipMetal core was included in this archive')
    return {
        'archive': archive_rel,
        'archive_sha256': sha(archive),
        'report': report.get('slice'),
        'object_count': len(members),
        'ptrauth_callback_declarations_annotated':
            report.get('ptrauth_callback_declarations_annotated'),
        'ptrauth_c_parameter_bridges': report.get('ptrauth_c_parameter_bridges'),
        'source_count': report.get('source_count'),
        'cpp_objects': report.get('cpp_objects'),
        'c_objects': report.get('c_objects'),
    }


def load_allowlist(path: Path):
    require(path.is_file(), f'missing unresolved-symbol allowlist {path}')
    allow = {}
    for lineno, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        parts = line.split()
        require(len(parts) == 2, f'{path}:{lineno}: expected "<symbol> <category>"')
        symbol, category = parts
        require(symbol not in allow, f'{path}:{lineno}: duplicate allowlist symbol {symbol}')
        allow[symbol] = category
    return allow


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=Path.cwd())
    parser.add_argument('--device', type=Path,
                        default=Path(DEVICE_DEFAULT))
    parser.add_argument('--link-only', action='store_true',
                        help='required: relocatable gate only; never links into XNU')
    parser.add_argument('--require-bootable', action='store_true',
                        help='refuse a Y700 archive built with the CLX protocol fixture')
    args = parser.parse_args()
    if not args.link_only:
        parser.error('this gate only supports --link-only; it never links the archives into XNU')

    tree = args.tree.resolve()
    device = args.device.resolve()
    core_archive = tree / CORE_ARCHIVE_REL
    y700_archive = tree / Y700_ARCHIVE_REL
    baseline_kernel = tree / BASELINE_KERNEL_REL
    allowlist_path = device / ALLOWLIST_REL
    out = tree / OUT_REL

    require(core_archive.is_file(), f'missing core archive {core_archive}')
    require(y700_archive.is_file(), f'missing Y700 archive {y700_archive}')
    require(baseline_kernel.is_file(), f'missing baseline kernel image {baseline_kernel}')
    require(allowlist_path.is_file(), f'missing allowlist {allowlist_path}')

    recipe_path = tree / RECORD_REL
    require(recipe_path.is_file(), f'missing XNU compile record {recipe_path}')
    rec = json.loads(recipe_path.read_text().strip().rstrip(','))
    argv = rec['arguments']
    require(not any('ICELAND_VM16K' in arg for arg in argv),
            'XNU compile record is VM16K; the A840 stack requires 4 KiB kernel pages')
    min_version = next((arg.split('=', 1)[1] for arg in argv
                        if arg.startswith('-mios-version-min=')), None)
    require(min_version is not None, 'XNU compile record has no iOS deployment target')

    core_members = archive_members(core_archive)
    y700_members = archive_members(y700_archive)
    require(not (set(EXCLUDED_OBJECTS) & set(y700_members)),
            'excluded Y700 native-kext objects are present in the archive')
    require(set(REQUIRED_Y700_OBJECTS) <= set(y700_members),
            'required Y700 firmware/platform bootstrap object is missing from the archive')

    core_input = check_archive('core', core_archive, CORE_ARCHIVE_REL,
                               read_report(tree / CORE_REPORT_REL), core_members)
    y700_report = read_report(tree / Y700_REPORT_REL)
    y700_input = check_archive('Y700', y700_archive, Y700_ARCHIVE_REL,
                               y700_report, y700_members,
                               excluded_sources=EXCLUDED_SOURCES)
    if args.require_bootable:
        require(y700_report.get('bootable') is True,
                'Y700 archive is the compile-only CLX fixture; a bootable final image needs --bootable')
        require(y700_report.get('clx_source') == 'a6xx-catalog',
                'Y700 archive CLX source is not an A6XX catalog')
        require('A840_OPD_COMPILE_ONLY' not in y700_report.get('defines', []),
                'Y700 archive still defines A840_OPD_COMPILE_ONLY')

    allowlist = load_allowlist(allowlist_path)

    out.mkdir(parents=True, exist_ok=True)
    combined = out / 'libTurnipMetalY700A840.o'
    filtered_core = out / 'libTurnipMetal-y700-core.a'
    report_path = out / 'build-report.json'
    for stale in (combined, out / 'undefined.txt', out / 'unresolved.txt',
                  out / 'unexpected.txt', out / 'allowlisted.txt', out / 'stale.txt',
                  filtered_core, report_path):
        stale.unlink(missing_ok=True)

    require(set(EXCLUDED_CORE_OBJECTS) <= set(core_members),
            'retired C2 core objects are missing from the core archive')
    require(set(REQUIRED_CORE_OBJECTS) <= set(core_members),
            'required OPD/new-kit core objects are missing from the core archive')
    selected_core_objects = [name for name in core_members
                             if name not in EXCLUDED_CORE_OBJECTS]
    require(set(REQUIRED_CORE_OBJECTS) <= set(selected_core_objects),
            'a required OPD/new-kit core object was filtered out')

    # Extract only into a temporary directory and build a link-specific core
    # archive.  The source core archive is not modified.
    with tempfile.TemporaryDirectory(prefix='link-objects-', dir=out) as tmp:
        tmpdir = Path(tmp)
        core_dir = tmpdir / 'core'
        y700_dir = tmpdir / 'y700'
        core_dir.mkdir()
        y700_dir.mkdir()
        run(['xcrun', 'ar', 'x', core_archive], cwd=core_dir)
        extracted = sorted(path.name for path in core_dir.glob('*.o'))
        require(sorted(core_members) == extracted,
                'core archive extraction does not match its member list')
        require(set(EXCLUDED_CORE_OBJECTS) <= set(extracted),
                'retired C2 core objects were not extracted')
        run(['xcrun', 'ar', 'x', y700_archive], cwd=y700_dir)
        y700_extracted = sorted(path.name for path in y700_dir.glob('*.o'))
        require(sorted(y700_members) == y700_extracted,
                'Y700 archive extraction does not match its member list')

        gpu_start_callers = []
        for label, directory, names in (('core', core_dir, selected_core_objects),
                                       ('y700', y700_dir, y700_members)):
            for name in names:
                if GPU_START_SYMBOL in nm_symbols(directory / name, ['-u']):
                    gpu_start_callers.append((label, name))
        require(tuple(gpu_start_callers) == GPU_START_CALLERS_ALLOWED,
                'GpuStart must have exactly one caller (' +
                ', '.join(f'{label}/{name}' for label, name in GPU_START_CALLERS_ALLOWED) +
                '); found ' +
                (', '.join(f'{label}/{name}' for label, name in gpu_start_callers) or 'none'))
        run(['xcrun', 'ar', 'rcs', filtered_core,
             *(core_dir / name for name in selected_core_objects)])
    filtered_members = archive_members(filtered_core)
    require(sorted(filtered_members) == sorted(selected_core_objects),
            'filtered core archive members do not match the selected objects')
    require(not (set(EXCLUDED_CORE_OBJECTS) & set(filtered_members)),
            'a retired C2 core object survived the filter')

    ld_cmd = ['xcrun', 'ld', '-r', '-arch', 'arm64e', '-platform_version', 'ios',
              min_version, min_version, '-o', combined, '-all_load', filtered_core, y700_archive]
    ld = subprocess.run([str(x) for x in ld_cmd], text=True, stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE)
    ld_lines = [line for line in (ld.stdout + ld.stderr).splitlines() if line.strip()]
    require(ld.returncode == 0, f'ld -r failed ({ld.returncode}):\n' + '\n'.join(ld_lines[-80:]))
    require(not ld_lines, 'ld -r emitted warnings/errors:\n' + '\n'.join(ld_lines[:40]))
    require(combined.is_file(), 'ld -r produced no combined object')

    undefined = sorted(nm_symbols(combined, ['-u']))
    kernel_defined = nm_symbols(baseline_kernel, ['-gU'])
    combined_defined = nm_symbols(combined, ['-gU'])
    require(undefined, 'nm returned no undefined symbols for the combined object')
    require(kernel_defined, 'nm returned no defined symbols for the baseline kernel')
    require(BOOTSTRAP_PROBE_SYMBOL in combined_defined,
            f'missing Y700 bootstrap entry {BOOTSTRAP_PROBE_SYMBOL} in the combined object')
    missing = sorted(set(undefined) - kernel_defined)
    allowlisted = sorted(sym for sym in missing if sym in allowlist)
    unexpected = sorted(sym for sym in missing if sym not in allowlist)
    stale_allowlist = sorted(sym for sym in allowlist if sym not in missing)
    by_category = {}
    for sym in allowlisted:
        by_category[allowlist[sym]] = by_category.get(allowlist[sym], 0) + 1

    (out / 'undefined.txt').write_text('\n'.join(undefined) + ('\n' if undefined else ''))
    (out / 'unresolved.txt').write_text('\n'.join(missing) + ('\n' if missing else ''))
    (out / 'unexpected.txt').write_text('\n'.join(unexpected) + ('\n' if unexpected else ''))
    (out / 'allowlisted.txt').write_text('\n'.join(allowlisted) + ('\n' if allowlisted else ''))
    (out / 'stale.txt').write_text('\n'.join(stale_allowlist) + ('\n' if stale_allowlist else ''))

    report = {
        'schema_version': 1,
        'slice': 'y700-a840-link-only',
        'tree': str(tree),
        'device': str(device),
        'xnu_compile_record': RECORD_REL,
        'xnu_compile_record_sha256': sha(recipe_path),
        'iceland_vm16k_in_compile_record': False,
        'core': core_input,
        'core_selection': {
            'source_archive': CORE_ARCHIVE_REL,
            'source_object_count': len(core_members),
            'selected_archive': str(filtered_core.relative_to(tree)),
            'selected_archive_sha256': sha(filtered_core),
            'selected_object_count': len(selected_core_objects),
            'selected_objects': selected_core_objects,
            'excluded_objects': list(EXCLUDED_CORE_OBJECTS),
            'required_objects': list(REQUIRED_CORE_OBJECTS),
        },
        'y700': y700_input,
        'y700_bootable': y700_report.get('bootable') is True,
        'bootable_required': bool(args.require_bootable),
        'y700_clx_source': y700_report.get('clx_source'),
        'y700_clx_header_sha256': y700_report.get('clx_header_sha256'),
        'link_inputs': [str(filtered_core.relative_to(tree)), Y700_ARCHIVE_REL],
        'excluded_objects_absent': list(EXCLUDED_OBJECTS),
        'required_y700_objects': list(REQUIRED_Y700_OBJECTS),
        'bootstrap_probe_symbol': BOOTSTRAP_PROBE_SYMBOL,
        'bootstrap_probe_defined': True,
        'gpu_start_symbol': GPU_START_SYMBOL,
        'gpu_start_callers': [f'{label}/{name}' for label, name in gpu_start_callers],
        'gpu_start_single_owner': True,
        'ld_command': [str(x) for x in ld_cmd],
        'ld_exit': ld.returncode,
        'ld_output_lines': ld_lines,
        'combined_object': str(combined.relative_to(tree)),
        'combined_object_bytes': combined.stat().st_size,
        'combined_object_sha256': sha(combined),
        'archive_object_count': len(selected_core_objects) + len(y700_members),
        'undefined_symbols': len(undefined),
        'resolved_by_baseline_kernel': len(undefined) - len(missing),
        'not_in_baseline_kernel': len(missing),
        'allowlisted_unresolved': len(allowlisted),
        'unexpected_unresolved': len(unexpected),
        'unexpected_unresolved_symbols': unexpected,
        'allowlist_path': ALLOWLIST_REL,
        'allowlist_sha256': sha(allowlist_path),
        'unresolved_by_category': dict(sorted(by_category.items())),
        'stale_allowlist_entries': stale_allowlist,
        'baseline_kernel': BASELINE_KERNEL_REL,
        'baseline_kernel_sha256': sha(baseline_kernel),
        'baseline_kernel_defined_symbols': len(kernel_defined),
        'baseline_kernel_role': 'symbol reference only; not an input to ld -r',
        'linked_into_xnu': False,
        'xnu_image_modified': False,
        'old_adreno740_linked': False,
        'device_touched': False,
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')

    failed = bool(unexpected or stale_allowlist)
    print(f'{"FAILED" if failed else "SUCCESS"} Y700 A840 link-only: '
          f'{len(selected_core_objects)} selected core ({len(core_members)} in archive, '
          f'{len(EXCLUDED_CORE_OBJECTS)} retired) + {len(y700_members)} Y700 objects -> '
          f'{combined} ({combined.stat().st_size} B); ld -r clean; '
          f'{len(undefined)} undefined, {len(missing)} not in baseline kernel '
          f'({len(allowlisted)} allowlisted, {len(unexpected)} unexpected, '
          f'{len(stale_allowlist)} stale); GpuStart owner: core/A840TurnipAccelerator.o; '
          f'bootstrap: {BOOTSTRAP_PROBE_SYMBOL}; '
          f'report: {report_path}; no XNU link')
    if failed:
        problems = []
        if unexpected:
            problems.append('unexpected unresolved symbols:\n' + '\n'.join(unexpected))
        if stale_allowlist:
            problems.append('stale allowlist entries:\n' + '\n'.join(stale_allowlist))
        raise SystemExit('FATAL: ' + '\n'.join(problems))


if __name__ == '__main__':
    main()
