# SPDX-License-Identifier: BSD-2-Clause-Patent
"""macOS fixture only: never access a real user profile or launch an app."""
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile

if sys.platform != 'darwin' or os.geteuid() == 0:
    print('Relaunch fixture requires non-root macOS plutil')
    sys.exit(0)

script = Path('scripts/trim-iceland-relaunch.sh').resolve()
with tempfile.TemporaryDirectory() as home:
    folder = Path(home) / 'Library/Group Containers/group.com.apple.loginwindow.persistent-apps'
    folder.mkdir(parents=True)
    path = folder / 'persistantApps'
    keep = [{'BundleID': name, 'Hide': False} for name in
            ('com.apple.finder', 'com.netease.uuremote', 'com.apple.terminal', 'unknown')]
    keep.append({'Path': '/test'})
    omit = [{'BundleID': 'com.apple.maps'}, {'BundleID': 'com.microsoft.edgemac'}]
    data = {'PersistentApps': omit + keep + omit, 'Other': [123, 'unrelated']}
    original = plistlib.dumps(data)
    path.write_bytes(original)

    def run(*args, ok=True):
        result = subprocess.run(['/bin/sh', str(script), *args], env={'HOME': home, 'PATH': '/usr/bin:/bin'},
                                capture_output=True, text=True)
        assert (result.returncode == 0) == ok, (result.stdout, result.stderr)
        return result.stdout

    assert '9 -> 5' in run() and path.read_bytes() == original
    assert list(folder.iterdir()) == [path]
    saved = run('--apply').split('backup=')[1].strip()
    assert (folder / saved).read_bytes() == original
    assert (folder / saved).stat().st_mode & 0o077 == 0
    assert plistlib.loads(path.read_bytes()) == dict(data, PersistentApps=keep)
    assert 'backup=' not in run('--apply')
    run('--restore', '../' + saved, ok=False)
    run('--restore', saved)
    assert path.read_bytes() == original
    path.write_bytes(plistlib.dumps({'PersistentApps': 'not an array'}))
    run('--apply', ok=False)
    path.unlink()
    path.symlink_to(folder / saved)
    run('--apply', ok=False)
    assert path.is_symlink() and (folder / saved).read_bytes() == original
print('Login restore: preview, keep remote and unknown apps, backup, undo and fail-closed cases passed')
