# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the generated stage script, runtime staging helpers and critical runtime/kernel invariants."""
import ast
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
from unittest.mock import patch

source = Path('scripts/build-opd2513-runtime.py')
runtime_text = source.read_text(encoding='utf-8')
module = ast.parse(runtime_text, filename=str(source))
runtime = runpy.run_path(str(source))
stage = runtime['STAGE_SCRIPT']
subprocess.run(['/bin/sh', '-n'], input=stage, text=True, check=True)

# Exercise only stage_app in a sandbox, never the boot script's absolute paths.
with tempfile.TemporaryDirectory() as td:
    app = stage[stage.index('stage_app() {'):stage.index('\nstage_app "PadMonitor.app"')]
    assert 'shasum' not in app and '/usr/bin/cmp -s' in app
    app = app.replace('/private/var/ngpu/apps/', './new/').replace('/Applications/', './live/')
    app = app.replace('/usr/bin/ditto', '/bin/cp -R')
    assert 'dst="./live/$dst_name"' in app and 'src="./new/$src_name"' in app
    def stage_once(script=app):
        return subprocess.check_output(['/bin/sh', '-c', 'set -u\n' + script +
            '\nstage_app Test.app "Demo App.app" Test'], cwd=td, text=True)
    src = Path(td) / 'new/Test.app/Contents/MacOS/Test'
    dst = Path(td) / 'live/Demo App.app/Contents/MacOS/Test'
    src.parent.mkdir(parents=True)
    (Path(td) / 'live').mkdir()
    src.write_bytes(b'one')
    src.chmod(0o755)
    assert 'staged ' in stage_once() and dst.read_bytes() == b'one'
    assert stage_once() == ''
    src.write_bytes(b'two')  # Same size is not enough.
    assert 'failed comparing' in stage_once(app.replace('/usr/bin/cmp', 'cmp_error').replace(
        'stage_app() {', 'cmp_error() { return 2; }\nstage_app() {'))
    assert dst.read_bytes() == b'one'
    assert 'staged ' in stage_once() and dst.read_bytes() == b'two'
    src.unlink()
    assert stage_once() == '' and dst.read_bytes() == b'two'


def must_reject(func, *args):
    try:
        func(*args)
    except SystemExit as error:
        assert error.code
        return
    raise AssertionError(f'{func.__name__} accepted invalid data')


# The old keyboard that failed to create a HID device had the first two
# permissions, but lacked all three TCC services. Exercise signed plist checks.
keyboard = Path('OpdTouchKeyboard')
tcc = 'com.apple.private.tcc.allow'
permissions = {
    'com.apple.developer.hid.virtual.device': True,
    'com.apple.private.SkyLight.accessibility.ui': True,
    tcc: ['kTCCServicePostEvent', 'kTCCServiceListenEvent', 'kTCCServiceAccessibility'],
}
assert runtime['KEYBOARD_ENTITLEMENTS'] == permissions
verify = runtime['verify_keyboard_entitlements']
with patch('subprocess.check_output') as read:
    read.return_value = plistlib.dumps({**permissions, tcc: permissions[tcc][::-1]})
    verify(keyboard)
    read.assert_called_once_with(['codesign', '--display', '--entitlements', '-', '--xml', str(keyboard)])
    for key in permissions:
        read.return_value = plistlib.dumps({k: v for k, v in permissions.items() if k != key})
        must_reject(verify, keyboard)
    for excluded in permissions[tcc]:
        read.return_value = plistlib.dumps({**permissions, tcc: [s for s in permissions[tcc] if s != excluded]})
        must_reject(verify, keyboard)
    for bad in (b'', b'<?xml version="1.0"?><plist>', plistlib.dumps([])):
        read.return_value = bad
        must_reject(verify, keyboard)

with patch('subprocess.run') as run:
    for page in (4096, 16384):
        run.return_value.stderr = f"Page size={page}\nCDHash={'a' * 40}\n"
        if page == 4096:
            assert runtime['verified_cdhash'](keyboard) == 'a' * 40
        else:
            must_reject(runtime['verified_cdhash'], keyboard)

bundle = struct.pack('<III16sI20sB3x', 1, 8, 2, bytes(16), 1, bytes(20), 2)
validate = runtime['valid_like_the_loader']
assert validate(bundle)
assert runtime['existing_trust_hashes'](bundle) == {'00' * 20}
for n in range(len(bundle)):
    assert not validate(bundle[:n]), f'Truncated trust cache accepted at {n} bytes'
assert not validate(struct.pack('<II', 2, 12))
print('Keyboard TCC, virtual HID, signature page and trust cache checks passed')

# The Y700 GPU addon path: the build contract must agree with the bundle
# metadata, NativeMetal entries must be stripped, and the NGPUADD2 codec must
# round-trip without changing entry order, modes or bodies.
abi, chip = runtime['turnipmetal_contract'](Path('.'))
assert (abi, chip) == (3, 0x44050a31), (abi, chip)
for name in (
    'GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist',
    'Library/LaunchAgents/org.unixnu.ShaderCache.register.plist',
    'bin/adrenoprobed',
):
    assert runtime['is_native_metal_entry'](name), name
for name in (
    'GPUBundles/TurnipMetal.bundle/Contents/Info.plist',
    'GPUBundles/TurnipMetal.bundle/Contents/MacOS/TurnipMetal',
):
    assert not runtime['is_native_metal_entry'](name), name
    assert runtime['is_turnipmetal_entry'](name), name
assert not runtime['is_turnipmetal_entry']('GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist')

with tempfile.TemporaryDirectory() as td:
    addon = Path(td) / 'gpu-addon.bin'
    entries = [
        ('GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist', 0o644, b'plist'),
        ('apps/中文.app/Contents/MacOS/tool', 0o755, b'\x00' * 37),
        ('bin/odd.bin', 0o600, b'x' * 8),
    ]
    runtime['write_gpu_addon'](addon, entries)
    assert runtime['read_gpu_addon'](addon) == entries
    must_reject(runtime['write_gpu_addon'], Path(td) / 'dupe.bin', entries + [entries[0]])
    runtime['write_gpu_addon'](Path(td) / 'empty.bin', [])
    assert runtime['read_gpu_addon'](Path(td) / 'empty.bin') == []
print('TurnipMetal build contract, NativeMetal filter and GPU addon codec checks passed')

# The Y700 GPU firmware helper and its four OPD firmware images.
firmware = runtime['gpu_firmware_contract'](Path('.'))
assert firmware['directory'] == 'Adreno840'
assert firmware['service'] == 'BaldurGpu'
assert firmware['model'] == 840
expected_firmware = {
    'gen80200_gmu.bin': (112570, '7e2f9381dbae6ba3eda632e51e07377a90a9549e2e164a033255ab4ecd431ba8'),
    'gen80200_sqe.fw': (121172, '1f1c7bae8050a9910902ec42b3d741ff3a68bc21114dea966a502ade2a9b606d'),
    'gen80200_aqe.fw': (25880, 'ed7916ca84e663d63fa94b0d40cc8c222e362e6cff860c539a8cca30d3721b68'),
    'gen80200_zap.mbn': (12088, '36ed0f27e04909bc961286041ae918fbf9f81e7d88381b6b87a1a3ccf12cb862'),
}
assert {
    entry['name']: (entry['length'], entry['sha256']) for entry in firmware['files']
} == expected_firmware
loader_plist = plistlib.loads(
    Path('package/turnipmetal/opd/y700/firmware/org.unixnu.adreno-firmware.plist').read_bytes()
)
assert loader_plist['Label'] == 'org.unixnu.adreno-firmware'
assert loader_plist['ProgramArguments'] == ['/Library/PrivilegedHelperTools/adreno-firmware']
assert loader_plist['RunAtLoad'] is True
assert 'kFirmwareService[] = "BaldurGpu"' in Path(
    'package/turnipmetal/opd/y700/firmware/adreno-firmware.cpp'
).read_text(encoding='utf-8')
with tempfile.TemporaryDirectory() as td:
    fake_firmware = Path(td) / 'firmware'
    fake_firmware.mkdir()
    for entry in firmware['files']:
        (fake_firmware / entry['name']).write_bytes(b'\x00' * entry['length'])
    must_reject(runtime['validate_gpu_firmware_files'], fake_firmware, firmware)
if sys.platform == 'darwin' and shutil.which('xcrun'):
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    with tempfile.TemporaryDirectory() as td:
        built = runtime['build_gpu_firmware_loader'](Path('.').resolve(), Path(td), sdk, '4096')
        loader = Path(built['loader'])
        assert loader.is_file()
        assert runtime['verified_cdhash'](loader) == built['cdhash']
        assert subprocess.check_output(['lipo', '-archs', str(loader)], text=True).strip() == 'arm64e'
    print('GPU firmware metadata, plist, rejection and loader compile/sign checks passed')
else:
    print('GPU firmware metadata, plist and rejection checks passed (loader compile skipped)')

for needle in ('com.apple.private.tcc.allow', 'kTCCServicePostEvent'):
    assert needle in runtime_text, f'Missing {needle} in {source}'
for needle in ('opd2513-osk-v2-clean', 'preventHighPerformanceConnections', 'com.apple.modelcatalogd',
               'Screen Sharing/Shared Settings', 'com.apple.screensharing.liveactivityextra'):
    assert needle in stage, f'Missing {needle} in STAGE_SCRIPT'
for needle in ('ScreenSharingLiveActivityAgent', 'com.apple.MediaRemoteUIService', '--background'):
    assert needle in runtime_text, f'Missing {needle} in {source}'
assert 'nw_wifi_tx_packet_ex' in Path('package/wifi/IcelandWifiNet.cpp').read_text(encoding='utf-8')
assert '_nw_wifi_tx_queue_configure' in Path('scripts/build-opd2513-ath12k-wifi.py').read_text(encoding='utf-8')

# Syntax-check the org.unixnu.opd2513-user-cleanup.plist shell snippet as well.
cleanup_snippet = None
for node in ast.walk(module):
    if isinstance(node, ast.Dict):
        keys = [ast.literal_eval(k) for k in node.keys if isinstance(k, ast.Constant)]
        if 'Label' in keys and any(
            isinstance(v, ast.Constant) and v.value == 'org.unixnu.opd2513-user-cleanup'
            for v in node.values
        ):
            for k, v in zip(node.keys, node.values):
                if isinstance(k, ast.Constant) and k.value == 'ProgramArguments' and isinstance(v, ast.List):
                    cleanup_snippet = ast.literal_eval(v.elts[2])
assert cleanup_snippet, 'Missing org.unixnu.opd2513-user-cleanup shell snippet'
subprocess.run(['/bin/sh', '-n'], input=cleanup_snippet, text=True, check=True)

if Path('/usr/libexec/PlistBuddy').is_file():
    import tempfile
    mb_part = cleanup_snippet[cleanup_snippet.index('plist="$HOME/Library/Group Containers/com.apple.MenuBar'):]
    with tempfile.TemporaryDirectory() as td:
        mb_plist = Path(td) / 'Library/Group Containers/com.apple.MenuBar/Library/Preferences/com.apple.MenuBar.plist'
        mb_plist.parent.mkdir(parents=True, exist_ok=True)
        mb_plist.write_bytes(plistlib.dumps({
            'MenuBarDeniedLiveActivityBundleIDs': [
                'com.apple.MediaRemoteUIService',
                'com.apple.MediaRemoteUIService',
                'mediaremoteagen',
            ]
        }))
        env = {'HOME': td, 'PATH': '/usr/bin:/bin:/usr/sbin:/sbin'}
        for _ in range(2):
            subprocess.run(['/bin/sh', '-c', mb_part], env=env, check=True)
        got = plistlib.loads(mb_plist.read_bytes())['MenuBarDeniedLiveActivityBundleIDs']
        assert len(got) == 5 and len(set(got)) == 5, f'Expected 5 unique entries, got {got}'
        for bid in ('com.apple.MediaRemoteUIService', 'mediaremoteagen', 'com.apple.mediaremoteagent',
                    'com.apple.screensharing.ScreenSharingLiveActivityAgent',
                    'com.apple.screensharing.ScreenSharingLiveActivityAgent.ScreenSharingLiveActivityExtension'):
            assert bid in got, f'Missing {bid} in {got}'
        print('MenuBarDeniedLiveActivityBundleIDs dedupe/idempotency check passed')

stack_patch = Path('patches/xnu-12377/iceland-board-ufs-pac.patch')
if stack_patch.is_file():
    patch_text = stack_patch.read_text(encoding='utf-8')
    assert 'unixnu_kernel_stack_shift = 31' in patch_text, (
        f'Expected unixnu_kernel_stack_shift = 31 in {stack_patch}'
    )

# Exercise only the log extraction fragment, with ioreg and sleep mocked out.
fragment = stage[stage.index('for attempt in 1 2 3 4 5;'):stage.index('echo "=== opd2513-stage done')]
fragment = fragment.replace('/usr/sbin/ioreg', 'mock_ioreg').replace('/bin/sleep 1', 'echo wait')
for ready in (1, 3, 6):
    mock = f'''mock_ioreg() {{
    echo '  | "OtherKey" = "ignore"'
    if [ "$attempt" -ge {ready} ]; then
        echo '  | "IcelandMetalBoot" = "page=16384 stage=5 status=0x0 registered=1"'
    fi
}}
'''
    result = subprocess.check_output(['/bin/sh', '-eu'], input=mock + fragment, text=True)
    assert result.count('wait\n') == min(ready - 1, 4)
    assert 'ignore' not in result
    expected = 'page=16384 stage=5 status=0x0 registered=1' if ready <= 5 else 'unavailable'
    assert result.splitlines()[-1] == '[iceland-gpu] metal-boot ' + expected

series = Path('patches/xnu-12377/series').read_text().splitlines()
assert 'iceland-vm16k.patch' in series
assert 'iceland-turnipmetal-gpu-addon-probe.patch' in series
probe_patch = Path('patches/xnu-12377/iceland-turnipmetal-gpu-addon-probe.patch').read_text()
assert '/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist' in probe_patch
assert '/Library/GPUBundles/TurnipMetal.bundle/Contents/Info.plist' in probe_patch
assert '-DICELAND_VM16K=1' in Path('configs/iceland_macos_defconfig').read_text()
assert "a840_dir / 'IcelandAdrenoCpu.cpp'" in Path('package/build-iceland-adreno840.py').read_text()
print('Runtime stage script syntax, metal-boot snapshot, VM16K wiring, and critical invariants passed')

# Validate scripts/opd2513-release-check.sh syntax and scripts/opd2513-release-diff.py behavior.
import tempfile
subprocess.check_call(['bash', '-n', 'scripts/opd2513-release-check.sh'])
with tempfile.TemporaryDirectory() as td:
    td_path = Path(td)
    base = td_path / 'base.txt'
    good = td_path / 'good.txt'
    bad = td_path / 'bad.txt'
    malformed = td_path / 'malformed.txt'
    base.write_text(
        '== opd2513-release-check before, build 26C5035r\n'
        'ok    bootargs         vsync=120 cpufreq=2\n'
        'ok    battery          [soc=80 temp=3200cC]\n'
        'FAIL  video            ready=1 [frames=0 errs=1]\n'
        'ok    windowserver     [0xE00002C7=0]\n'
        '== done: 3 ok, 1 FAIL, 0 note\n'
    )
    good.write_text(
        '== opd2513-release-check after, build 26C5035r\n'
        'ok    bootargs         vsync=120 cpufreq=2\n'
        'ok    battery          [soc=79 temp=3100cC]\n'
        'note  video            ready=1 [frames=120 errs=0]\n'
        'ok    windowserver     [0xE00002C7=0]\n'
        '== done: 3 ok, 0 FAIL, 1 note\n'
    )
    bad.write_text(
        '== opd2513-release-check after, build 26C5035r\n'
        'ok    bootargs         vsync=120 cpufreq=2\n'
        'ok    battery          [soc=79 temp=3100cC]\n'
        'note  video            ready=1 [frames=120 errs=0]\n'
        'FAIL  windowserver     [0xE00002C7=3]\n'
        '== done: 2 ok, 1 FAIL, 1 note\n'
    )
    malformed.write_text('not a release check output\n')
    res_good = subprocess.run(['python3', 'scripts/opd2513-release-diff.py', str(base), str(good)],
                              capture_output=True, text=True)
    assert res_good.returncode == 0, res_good.stdout + res_good.stderr
    assert 'better' in res_good.stdout
    res_bad = subprocess.run(['python3', 'scripts/opd2513-release-diff.py', str(base), str(bad)],
                             capture_output=True, text=True)
    assert res_bad.returncode == 1, res_bad.stdout + res_bad.stderr
    assert 'worse' in res_bad.stdout
    res_mal = subprocess.run(['python3', 'scripts/opd2513-release-diff.py', str(malformed), str(good)],
                             capture_output=True, text=True)
    assert res_mal.returncode == 2, res_mal.stdout + res_mal.stderr
print('Release check syntax and release diff tests passed')
