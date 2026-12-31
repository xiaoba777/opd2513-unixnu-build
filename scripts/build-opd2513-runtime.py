#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2513 runtime wrapper: calls UniXNU build-boot-runtime.py, then stages companion apps and login/VPU jobs."""
import argparse
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from xml.parsers.expat import ExpatError

BOARD = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()

STAGE_SCRIPT = r"""#!/bin/sh
set -u
LOG=/private/var/log/opd2513-stage.log
/bin/mkdir -p /private/var/log
exec >>"$LOG" 2>&1
echo "=== opd2513-stage boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid 2>/dev/null || echo unknown) ==="

VPU_SRC=/private/var/ngpu/firmware/video/vpu40_2v.mbn
VPU_DST=/private/var/firmware/vpu40_2v.mbn
if [ -f "$VPU_SRC" ]; then
    /bin/mkdir -p /private/var/firmware
    if ! /usr/bin/cmp -s "$VPU_SRC" "$VPU_DST" 2>/dev/null; then
        TMP="$VPU_DST.tmp.$$"
        if /bin/cp "$VPU_SRC" "$TMP" && /bin/chmod 644 "$TMP" && /bin/mv -f "$TMP" "$VPU_DST"; then
            echo "staged $VPU_DST"
        else
            /bin/rm -f "$TMP"
            echo "failed staging $VPU_DST"
        fi
    fi
fi

/bin/mkdir -p /Applications
stage_app() {
    src_name="$1"
    dst_name="$2"
    exe_name="$3"
    src="/private/var/ngpu/apps/$src_name"
    dst="/Applications/$dst_name"
    [ -x "$src/Contents/MacOS/$exe_name" ] || return 0
    need=1
    if [ -x "$dst/Contents/MacOS/$exe_name" ]; then
        s_sha=$(/usr/bin/shasum -a 256 < "$src/Contents/MacOS/$exe_name" 2>/dev/null | /usr/bin/awk '{print $1}')
        d_sha=$(/usr/bin/shasum -a 256 < "$dst/Contents/MacOS/$exe_name" 2>/dev/null | /usr/bin/awk '{print $1}')
        if [ -n "$s_sha" ] && [ "$s_sha" = "$d_sha" ]; then
            need=0
        fi
    fi
    if [ "$need" = 1 ]; then
        /bin/rm -rf "$dst"
        if /usr/bin/ditto "$src" "$dst" && /bin/chmod 755 "$dst/Contents/MacOS/$exe_name"; then
            echo "staged $dst"
        else
            echo "failed staging $dst"
        fi
    fi
}
stage_app "PadMonitor.app" "一加平板3Pro控制台.app" "PadMonitor"
stage_app "PadAudio.app" "PadAudio.app" "PadAudio"
stage_app "PadFpsHud.app" "帧率浮窗.app" "PadFpsHud"

# Migrate installations with the retired helper OR a one-time Stage B->C upgrade when opd2513-osk + OpdTouchKeyboard are present.
# Leave user accessibility choices alone on subsequent boots.
old_agent=/Library/LaunchAgents/org.unixnu.opd2513-login-vkbd.plist
old_helper=/private/var/ngpu/bin/opd2513-login-vkbd
if [ -x /private/var/ngpu/bin/opd2513-osk ] &&
    [ -x "/Library/Input Methods/OpdTouchKeyboard.app/Contents/MacOS/OpdTouchKeyboard" ]; then
    if [ -f "$old_agent" ] || [ -f "$old_helper" ] || [ ! -f /private/var/db/opd2513-osk-v2-clean ]; then
        /usr/libexec/PlistBuddy -c "Delete :accessibilitySettings:virtualKeyboardOnOff" /Library/Preferences/com.apple.loginwindow.plist 2>/dev/null || true
        /usr/bin/defaults delete /Library/Preferences/com.apple.universalaccess.loginwindow virtualKeyboardOnOff 2>/dev/null || true
        /usr/bin/defaults delete /var/root/Library/Preferences/com.apple.universalaccess virtualKeyboardOnOff 2>/dev/null || true
        if /usr/bin/id unixnu >/dev/null 2>&1; then
            /usr/bin/sudo -H -u unixnu /usr/bin/defaults delete com.apple.universalaccess virtualKeyboardOnOff 2>/dev/null || true
        fi
        /bin/rm -f "$old_agent" "$old_helper"
        /usr/bin/touch /private/var/db/opd2513-osk-v2-clean 2>/dev/null || true
    fi
fi

# Ensure /Library/Application Support/Apple/Screen Sharing/Shared Settings is writable
# so Screen Sharing RSA-AES (type 33) auth does not fail with EROFS on template-symlinked installs.
apple_support="/Library/Application Support/Apple"
if [ -L "$apple_support" ]; then
    tpl_target=$(/usr/bin/readlink "$apple_support" 2>/dev/null || true)
    case "$tpl_target" in
        /*) ;;
        "") tpl_target="/System/Library/Templates/Data/Library/Application Support/Apple" ;;
        *) tpl_target="/Library/Application Support/$tpl_target" ;;
    esac
    if [ -d "$tpl_target" ]; then
        stage_apple="/Library/Application Support/.Apple.new.$$"
        /bin/rm -rf "$stage_apple"
        if /bin/mkdir -p "$stage_apple/Screen Sharing/Shared Settings" && /bin/chmod 0755 "$stage_apple" "$stage_apple/Screen Sharing" "$stage_apple/Screen Sharing/Shared Settings" && /usr/sbin/chown root:wheel "$stage_apple" "$stage_apple/Screen Sharing" "$stage_apple/Screen Sharing/Shared Settings"; then
            for entry in "$tpl_target"/*; do
                [ -e "$entry" ] || [ -L "$entry" ] || continue
                base=$(/usr/bin/basename "$entry")
                case "$base" in
                    "Screen Sharing") ;;
                    "Remote Desktop") /usr/bin/ditto "$entry" "$stage_apple/$base" || true ;;
                    *) /bin/ln -s "$entry" "$stage_apple/$base" || true ;;
                esac
            done
            if /bin/rm -f "$apple_support" && /bin/mv "$stage_apple" "$apple_support"; then
                echo "materialized writable $apple_support"
            else
                /bin/rm -rf "$stage_apple"
            fi
        else
            /bin/rm -rf "$stage_apple"
        fi
    fi
elif [ -d "$apple_support" ]; then
    /bin/mkdir -p "$apple_support/Screen Sharing/Shared Settings" 2>/dev/null || true
fi

# Default to standard Screen Sharing on this board to avoid software HEVC 4:4:4.
# Preserve explicit settings, including a user opt-in to high-performance connections.
sharing=/Library/Preferences/com.apple.ScreenSharingServer
if ! /usr/bin/plutil -extract hostSettings.preventHighPerformanceConnections raw -o - "$sharing.plist" >/dev/null 2>&1; then
    /usr/bin/defaults write "$sharing" hostSettings -dict-add preventHighPerformanceConnections -bool true || true
fi

# Disable noisy SEP/ANE-less and diagnostic launchd jobs idempotently.
for job in com.apple.prngseedd com.apple.mobileactivationd com.apple.modelcatalogd com.apple.SubmitDiagInfo; do
    /bin/launchctl disable "system/$job" 2>/dev/null || true
    /bin/launchctl bootout "system/$job" 2>/dev/null || true
done
for job in com.apple.DiagnosticsReporter com.apple.diagnostics_agent com.apple.diagnosticspushd com.apple.feedbackd com.apple.ModelCatalogAgent com.apple.SoftwareUpdateNotificationManager com.apple.screensharing.liveactivityextra; do
    /bin/launchctl disable "gui/501/$job" 2>/dev/null || true
    /bin/launchctl bootout "gui/501/$job" 2>/dev/null || true
done
/usr/bin/defaults write /Library/Preferences/com.apple.CrashReporter DialogType -string "none" || true

/usr/bin/defaults write /Library/Preferences/com.apple.loginwindow showInputMenu -bool true || true
if [ -s /private/etc/kcpassword ]; then
    /usr/bin/defaults write /Library/Preferences/com.apple.loginwindow autoLoginUser -string unixnu || true
    /usr/bin/defaults write /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked -bool false || true
fi
if /usr/bin/id unixnu >/dev/null 2>&1; then
    /usr/bin/sudo -H -u unixnu /usr/bin/defaults write com.apple.screensaver askForPassword -int 0 || true
    /usr/bin/sudo -H -u unixnu /usr/bin/defaults -currentHost write com.apple.screensaver idleTime -int 0 || true
    /usr/bin/sudo -H -u unixnu /usr/bin/defaults write com.apple.CrashReporter DialogType -string "none" || true
    /usr/bin/sudo -H -u unixnu /bin/sh -s <<'MENUBAR_EOF' || true
        plist="$HOME/Library/Group Containers/com.apple.MenuBar/Library/Preferences/com.apple.MenuBar.plist"
        /bin/mkdir -p "$(/usr/bin/dirname "$plist")" 2>/dev/null || exit 0
        pb=/usr/libexec/PlistBuddy
        existing=$("$pb" -c "Print :MenuBarDeniedLiveActivityBundleIDs" "$plist" 2>/dev/null | /usr/bin/sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' | /usr/bin/awk 'NF && $0 != "Array {" && $0 != "}"')
        req=$(printf '%s\n' com.apple.MediaRemoteUIService com.apple.mediaremoteagent com.apple.screensharing.ScreenSharingLiveActivityAgent com.apple.screensharing.ScreenSharingLiveActivityAgent.ScreenSharingLiveActivityExtension)
        dedup=$(printf '%s\n%s\n' "$existing" "$req" | /usr/bin/awk 'NF && !seen[$0]++')
        if [ "$existing" != "$dedup" ]; then
            "$pb" -c "Delete :MenuBarDeniedLiveActivityBundleIDs" "$plist" >/dev/null 2>&1 || true
            "$pb" -c "Add :MenuBarDeniedLiveActivityBundleIDs array" "$plist" >/dev/null 2>&1 || exit 0
            printf '%s\n' "$dedup" | while IFS= read -r bid; do
                [ -n "$bid" ] && "$pb" -c "Add :MenuBarDeniedLiveActivityBundleIDs: string $bid" "$plist" >/dev/null 2>&1 || true
            done
        fi
MENUBAR_EOF
fi

/bin/ls -la /Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Contents/MacOS/ShengAudio 2>&1 || true
/bin/ls -la "/Library/Input Methods/OpdTouchKeyboard.app/Contents/MacOS/OpdTouchKeyboard" /private/var/ngpu/bin/opd2513-osk 2>&1 || true
# Only collect the OPD2513 result, never a registry dump. This runs after
# staging and does not start or restart WindowServer. Older kernels lack it.
for attempt in 1 2 3 4 5; do
    metal=$(/usr/sbin/ioreg -r -k IcelandMetalBoot -d 1 -w0 -l 2>/dev/null |
        /usr/bin/awk -F'"' '$2 == "IcelandMetalBoot" {print $4; exit}')
    [ -z "$metal" ] || break
    [ "$attempt" = 5 ] || /bin/sleep 1
done
echo "[iceland-gpu] metal-boot ${metal:-unavailable}"
echo "=== opd2513-stage done ==="
exit 0
"""


def verified_cdhash(path: Path) -> str:
    subprocess.run(['codesign', '--verify', '--strict', str(path)], check=True)
    detail = subprocess.run(
        ['codesign', '--display', '--verbose=4', str(path)],
        check=True, capture_output=True, text=True,
    ).stderr
    if not re.search(r'^Page size=4096$', detail, re.M):
        raise SystemExit(f'Expected a 4096-byte signing page for {path}')
    m = re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)
    if not m:
        raise SystemExit(f'Missing CDHash for {path}')
    return m.group(1)


KEYBOARD_ENTITLEMENTS = {
    'com.apple.developer.hid.virtual.device': True,
    'com.apple.private.SkyLight.accessibility.ui': True,
    'com.apple.private.tcc.allow': [
        'kTCCServicePostEvent',
        'kTCCServiceListenEvent',
        'kTCCServiceAccessibility',
    ],
}


def verify_keyboard_entitlements(path: Path) -> None:
    # Check the signed executable, not just the plist passed to codesign.
    raw = subprocess.check_output(['codesign', '--display', '--entitlements', '-', '--xml', str(path)])
    try:
        signed = plistlib.loads(raw)
    except (ValueError, ExpatError, plistlib.InvalidFileException) as exc:
        raise SystemExit(f'Unreadable keyboard entitlements for {path}') from exc
    if not isinstance(signed, dict):
        raise SystemExit(f'Invalid keyboard entitlements for {path}')
    for key, expected in KEYBOARD_ENTITLEMENTS.items():
        value = signed.get(key)
        if isinstance(expected, list):
            valid = (isinstance(value, list) and len(value) == len(expected)
                     and all(service in value for service in expected))
        else:
            valid = value is expected
        if not valid:
            raise SystemExit(f'Unexpected or missing keyboard entitlement {key} for {path}')


def valid_like_the_loader(data: bytes) -> bool:
    if len(data) < 4:
        return False
    count = struct.unpack_from('<I', data, 0)[0]
    if not 0 < count <= 128 or len(data) < 4 + 4 * count:
        return False
    for index in range(count):
        start = struct.unpack_from('<I', data, 4 + 4 * index)[0]
        end = struct.unpack_from('<I', data, 8 + 4 * index)[0] if index + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) or end > len(data) or end - start < 24:
            return False
        if struct.unpack_from('<I', data, start)[0] != 2:
            return False
        entries = struct.unpack_from('<I', data, start + 20)[0]
        if end - start != 24 + entries * 24:
            return False
        for entry in range(entries):
            at = start + 24 + entry * 24
            if not 1 <= data[at + 20] <= 4:
                return False
            if entry and data[at - 24:at - 4] >= data[at:at + 20]:
                return False
    return True


def existing_trust_hashes(data: bytes) -> set[str]:
    count = struct.unpack_from('<I', data, 0)[0]
    starts = list(struct.unpack_from(f'<{count}I', data, 4)) + [len(data)]
    known = set()
    for i in range(count):
        mod = data[starts[i]:starts[i + 1]]
        ver, _, entries = struct.unpack_from('<I16sI', mod, 0)
        stride = {0: 20, 1: 22, 2: 24}.get(ver)
        if stride is None or len(mod) != 24 + entries * stride:
            raise SystemExit('Invalid trust module')
        known.update(mod[24 + j * stride:44 + j * stride].hex() for j in range(entries))
    return known


def build_apps(board: Path, work: Path, sdk: str, pagesize: str) -> list[str]:
    apps = work / 'apps'
    cdhashes = []
    specs = [
        (
            'PadMonitor.app', 'PadMonitor', 'com.unixnu.padmonitor',
            board / 'tools/PadMonitor',
            ['-I', str(board / 'tools/PadAudio'), '-framework', 'Cocoa', '-framework', 'IOKit',
             '-framework', 'CoreGraphics', '-framework', 'CoreAudio', '-framework', 'QuartzCore'],
            None,
        ),
        (
            'PadFpsHud.app', 'PadFpsHud', 'com.unixnu.padfpshud',
            board / 'tools/PadFpsHud',
            ['-framework', 'Cocoa', '-framework', 'IOKit', '-framework', 'QuartzCore'],
            None,
        ),
        (
            'PadAudio.app', 'PadAudio', 'com.unixnu.padaudio',
            board / 'tools/PadAudio',
            ['-I', str(board / 'tools/PadAudio'), '-framework', 'AppKit', '-framework', 'Foundation',
             '-framework', 'CoreAudio', '-framework', 'CoreFoundation'],
            {
                'CFBundleName': 'PadAudio',
                'CFBundleDisplayName': '平板音频均衡器',
                'CFBundleIdentifier': 'com.unixnu.padaudio',
                'CFBundleExecutable': 'PadAudio',
                'CFBundlePackageType': 'APPL',
                'CFBundleVersion': '1',
                'CFBundleShortVersionString': '1.0',
                'CFBundleInfoDictionaryVersion': '6.0',
                'LSMinimumSystemVersion': '15.0',
                'NSHighResolutionCapable': True,
            },
        ),
    ]
    for bundle_name, exe_name, bundle_id, src_dir, flags, plist_dict in specs:
        bundle = apps / bundle_name
        (bundle / 'Contents/MacOS').mkdir(parents=True)
        exe = bundle / 'Contents/MacOS' / exe_name
        subprocess.run([
            'xcrun', 'clang', '-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', sdk,
            '-Os', '-fobjc-arc', *flags, str(src_dir / 'main.m'), '-o', str(exe),
        ], check=True)
        exe.chmod(0o755)
        if plist_dict is not None:
            (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(plist_dict))
        else:
            shutil.copyfile(src_dir / 'Info.plist', bundle / 'Contents/Info.plist')
        icon = src_dir / 'AppIcon.icns'
        if icon.is_file():
            (bundle / 'Contents/Resources').mkdir(parents=True, exist_ok=True)
            shutil.copyfile(icon, bundle / 'Contents/Resources/AppIcon.icns')
        subprocess.run([
            'codesign', '--force', '--sign', '-', '--pagesize', pagesize,
            '--identifier', bundle_id, str(bundle),
        ], check=True)
        verified_cdhash(bundle)
        cdhashes.append(verified_cdhash(exe))
    return cdhashes


def build_osk(board: Path, work: Path, sdk: str, pagesize: str) -> list[str]:
    """Compile and 4K-sign OpdTouchKeyboard.app and opd2513-osk (adapted from yzddmr6/onepluspad-2pro-macos)."""
    src = board / 'tools/OpdTouchKeyboard'
    tk_id = 'org.unixnu.inputmethod.touchkeyboard'
    tk_product = 'OpdTouchKeyboard'
    tk_app_path = '/Library/Input Methods/OpdTouchKeyboard.app'
    osk_id = 'org.unixnu.osk'

    common = [
        'xcrun', 'clang', '-target', 'arm64e-apple-macos15.0', '-isysroot', sdk,
        '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc', '-fblocks',
        '-I', str(src),
        f'-DTOUCH_KEYBOARD_ID="{tk_id}"',
        f'-DTOUCH_KEYBOARD_PRODUCT="{tk_product}"',
        f'-DTOUCH_KEYBOARD_APP="{tk_app_path}"',
    ]

    bin_dir = work / 'bin'
    bin_dir.mkdir(parents=True, exist_ok=True)
    osk_bin = bin_dir / 'opd2513-osk'
    subprocess.run([
        *common, str(src / 'opd2513-osk.m'),
        '-framework', 'Carbon', '-framework', 'CoreFoundation', '-framework', 'CoreGraphics',
        '-framework', 'Foundation', '-framework', 'IOKit', '-lobjc', '-o', str(osk_bin),
    ], check=True)
    osk_bin.chmod(0o755)
    osk_ent = work / 'osk.entitlements.plist'
    osk_ent.write_bytes(plistlib.dumps({'com.apple.private.accessibility.visuals': True}))
    subprocess.run([
        'codesign', '--force', '--sign', '-', '--pagesize', pagesize,
        '--identifier', osk_id, '--entitlements', str(osk_ent), str(osk_bin),
    ], check=True)
    osk_cdhash = verified_cdhash(osk_bin)

    im_dir = work / 'input-methods'
    app = im_dir / f'{tk_product}.app'
    (app / 'Contents/MacOS').mkdir(parents=True, exist_ok=True)
    tk_bin = app / 'Contents/MacOS' / tk_product
    subprocess.run([
        *common, str(src / 'TapAuto.m'), str(src / 'TouchKeyboard.m'),
        f'-F{sdk}/System/Library/PrivateFrameworks',
        '-framework', 'AppKit', '-framework', 'Carbon', '-framework', 'CoreFoundation',
        '-framework', 'CoreGraphics', '-framework', 'Foundation', '-framework', 'InputMethodKit',
        '-framework', 'IOKit', '-framework', 'QuartzCore', '-framework', 'SkyLight',
        '-lobjc', '-o', str(tk_bin),
    ], check=True)
    tk_bin.chmod(0o755)
    info = {
        'CFBundleDevelopmentRegion': 'en',
        'CFBundleDisplayName': 'On-Screen Keyboard',
        'CFBundleExecutable': tk_product,
        'CFBundleIdentifier': tk_id,
        'CFBundleName': 'On-Screen Keyboard',
        'CFBundlePackageType': 'APPL',
        'CFBundleVersion': '1',
        'CFBundleShortVersionString': '1.0',
        'CFBundleInfoDictionaryVersion': '6.0',
        'LSMinimumSystemVersion': '14.0',
        'LSUIElement': True,
        'InputMethodType': 'palette',
        'ComponentInvisibleInSystemUI': True,
        'InputMethodConnectionName': f'{tk_id}_Connection',
        'InputMethodServerControllerClass': 'TouchKeyboardController',
        'tsInputMethodCharacterRepertoireKey': ['Latn'],
    }
    (app / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
    for lang, title in (('en', 'On-Screen Keyboard'), ('zh-Hans', '屏幕键盘')):
        sp = app / f'Contents/Resources/{lang}.lproj/InfoPlist.strings'
        sp.parent.mkdir(parents=True, exist_ok=True)
        sp.write_bytes(plistlib.dumps({'CFBundleDisplayName': title, 'CFBundleName': title}))
    tk_ent = work / 'touchkeyboard.entitlements.plist'
    tk_ent.write_bytes(plistlib.dumps(KEYBOARD_ENTITLEMENTS))
    subprocess.run([
        'codesign', '--force', '--sign', '-', '--pagesize', pagesize,
        '--identifier', tk_id, '--entitlements', str(tk_ent), str(app),
    ], check=True)
    verified_cdhash(app)
    tk_cdhash = verified_cdhash(tk_bin)
    verify_keyboard_entitlements(tk_bin)

    agents_dir = work / 'agents'
    agents_dir.mkdir(parents=True, exist_ok=True)
    for plist_name in ('org.unixnu.touchkeyboard.plist', 'org.unixnu.osk.plist'):
        shutil.copyfile(src / plist_name, agents_dir / plist_name)
        (agents_dir / plist_name).chmod(0o644)

    return [osk_cdhash, tk_cdhash]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--request', type=Path, required=True)
    request_path = parser.parse_args().request.resolve()
    request = json.loads(request_path.read_text(encoding='utf-8'))
    board = Path(request.get('device') or os.environ.get('UNIXNU_DEVICE') or BOARD).resolve()
    tree = Path(request['tree']).resolve()
    out = Path(request['output']).resolve()
    pagesize = str(request.get('page_size') or os.environ.get('UNIXNU_PAGE_SIZE', '4096'))

    subprocess.run([
        sys.executable, str(tree / 'scripts/build-boot-runtime.py'), '--request', str(request_path),
    ], check=True)

    gen_path = out / 'generated.json'
    generated = json.loads(gen_path.read_text(encoding='utf-8'))
    addon_str = generated.get('gpu_addon')
    trust_str = generated.get('trust_cache')
    if not addon_str or not trust_str:
        print('OPD2513 runtime: no gpu_addon/trust_cache generated; skipping companion app staging')
        return
    addon = Path(addon_str)
    trust = Path(trust_str)
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()

    with tempfile.TemporaryDirectory(prefix='opd2513-apps-', dir=out) as td:
        work = Path(td)
        app_cdhashes = build_apps(board, work, sdk, pagesize)
        osk_cdhashes = build_osk(board, work, sdk, pagesize)
        all_cdhashes = app_cdhashes + osk_cdhashes

        bin_dir = work / 'bin'
        bin_dir.mkdir(parents=True, exist_ok=True)
        stage_sh = bin_dir / 'opd2513-stage.sh'
        stage_sh.write_text(STAGE_SCRIPT, encoding='utf-8')
        stage_sh.chmod(0o755)

        daemons_dir = work / 'daemons'
        daemons_dir.mkdir()
        (daemons_dir / 'org.unixnu.opd2513-stage.plist').write_bytes(plistlib.dumps({
            'Label': 'org.unixnu.opd2513-stage',
            'RunAtLoad': True,
            'ProgramArguments': ['/bin/sh', '/private/var/ngpu/bin/opd2513-stage.sh'],
            'StandardOutPath': '/private/var/log/opd2513-stage.log',
            'StandardErrorPath': '/private/var/log/opd2513-stage.log',
        }))

        agents_dir = work / 'agents'
        agents_dir.mkdir(parents=True, exist_ok=True)
        (agents_dir / 'org.unixnu.padmonitor.plist').write_bytes(plistlib.dumps({
            'Label': 'org.unixnu.padmonitor',
            'LimitLoadToSessionType': 'Aqua',
            'RunAtLoad': True,
            'KeepAlive': False,
            'ProgramArguments': [
                '/bin/sh', '-c',
                'for i in 1 2 3 4 5 6 7 8 9 10; do '
                '[ -x "/Applications/一加平板3Pro控制台.app/Contents/MacOS/PadMonitor" ] && break; '
                '/bin/sleep 1; done; '
                '[ -x "/Applications/一加平板3Pro控制台.app/Contents/MacOS/PadMonitor" ] && '
                'exec "/Applications/一加平板3Pro控制台.app/Contents/MacOS/PadMonitor" --background; '
                'exec "/private/var/ngpu/apps/PadMonitor.app/Contents/MacOS/PadMonitor" --background',
            ],
        }))
        (agents_dir / 'org.unixnu.opd2513-user-cleanup.plist').write_bytes(plistlib.dumps({
            'Label': 'org.unixnu.opd2513-user-cleanup',
            'LimitLoadToSessionType': 'Aqua',
            'RunAtLoad': True,
            'KeepAlive': False,
            'ProgramArguments': [
                '/bin/sh', '-c',
                r'''uid=$(/usr/bin/id -u)
for job in com.apple.DiagnosticsReporter com.apple.diagnostics_agent com.apple.diagnosticspushd com.apple.feedbackd com.apple.ModelCatalogAgent com.apple.SoftwareUpdateNotificationManager com.apple.screensharing.liveactivityextra; do
    /bin/launchctl disable "gui/$uid/$job" 2>/dev/null || true
    /bin/launchctl bootout "gui/$uid/$job" 2>/dev/null || true
done
/usr/bin/defaults write com.apple.CrashReporter DialogType -string "none" 2>/dev/null || true
plist="$HOME/Library/Group Containers/com.apple.MenuBar/Library/Preferences/com.apple.MenuBar.plist"
/bin/mkdir -p "$(/usr/bin/dirname "$plist")" 2>/dev/null || true
pb=/usr/libexec/PlistBuddy
existing=$("$pb" -c "Print :MenuBarDeniedLiveActivityBundleIDs" "$plist" 2>/dev/null | /usr/bin/sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' | /usr/bin/awk 'NF && $0 != "Array {" && $0 != "}"')
req=$(printf '%s\n' com.apple.MediaRemoteUIService com.apple.mediaremoteagent com.apple.screensharing.ScreenSharingLiveActivityAgent com.apple.screensharing.ScreenSharingLiveActivityAgent.ScreenSharingLiveActivityExtension)
dedup=$(printf '%s\n%s\n' "$existing" "$req" | /usr/bin/awk 'NF && !seen[$0]++')
if [ "$existing" != "$dedup" ]; then
    "$pb" -c "Delete :MenuBarDeniedLiveActivityBundleIDs" "$plist" >/dev/null 2>&1 || true
    "$pb" -c "Add :MenuBarDeniedLiveActivityBundleIDs array" "$plist" >/dev/null 2>&1 || true
    printf '%s\n' "$dedup" | while IFS= read -r bid; do
        [ -n "$bid" ] && "$pb" -c "Add :MenuBarDeniedLiveActivityBundleIDs: string $bid" "$plist" >/dev/null 2>&1 || true
    done
fi''',
            ],
        }))

        candidate = work / 'opd2513-addon.bin'
        subprocess.run([
            sys.executable, str(tree / 'scripts/addon-add-dir.py'),
            str(addon), str(candidate),
            'apps', str(work / 'apps'),
            'bin', str(bin_dir),
            'Library/Input Methods', str(work / 'input-methods'),
            'Library/LaunchDaemons', str(daemons_dir),
            'Library/LaunchAgents', str(agents_dir),
        ], check=True)
        trust_data = trust.read_bytes()
        if not valid_like_the_loader(trust_data):
            raise SystemExit('Existing trust bundle failed valid_like_the_loader check')
        missing = sorted(set(all_cdhashes) - existing_trust_hashes(trust_data))
        final_trust = trust
        if missing:
            cand_trust = work / 'opd2513-owner-trust.bundle'
            subprocess.run([
                sys.executable, str(tree / 'scripts/trust-append-module.py'),
                str(trust), str(cand_trust), *missing,
            ], check=True)
            updated = cand_trust.read_bytes()
            if not valid_like_the_loader(updated):
                raise SystemExit('OPD2513 trust bundle failed valid_like_the_loader check')
            if not set(all_cdhashes).issubset(existing_trust_hashes(updated)):
                raise SystemExit('OPD2513 trust bundle is missing companion app CDHashes')
            final_trust = out / 'opd2513-owner-trust.bundle'
            cand_trust.replace(final_trust)

        # Do not replace a working addon if validation of its trust cache failed.
        final_addon = out / 'opd2513-full-addon.bin'
        candidate.replace(final_addon)
        generated['gpu_addon'] = str(final_addon)
        generated['trust_cache'] = str(final_trust)
        gen_path.write_text(json.dumps(generated, indent=2) + '\n', encoding='utf-8')
        print(f'OPD2513 runtime ready: addon={final_addon} trust={final_trust} (+{len(missing)} app CDHashes)')


if __name__ == '__main__':
    main()
