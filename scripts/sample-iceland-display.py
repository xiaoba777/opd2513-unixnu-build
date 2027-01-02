#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only OPD2513 panel sampling over an already configured SSH connection.

Run on the host: python3 scripts/sample-iceland-display.py user@tablet --seconds 30
No workload, unlock, rate changes or reboots. Use alongside a known animation.
A zero rate on an idle desktop is normal. Never infer FPS from panel Hz or ticks.
"""
import argparse
import json
import re
import subprocess
import sys
import time

# Filter on the device: don't collect registry contents unrelated to the test.
PROBE = r'''
/usr/sbin/ioreg -n Root -d1 -w0 | /usr/bin/awk '
/"kCGSessionLoginDoneKey"=Yes/ { ready=1 }
/"CGSSessionScreenIsLocked"=Yes/ { locked=1 }
END { print "desktop=" (locked ? 0 : (ready ? 1 : -1)) }'
/usr/sbin/ioreg -r -c AppleSmartBattery -d1 -l -w0 | /usr/bin/awk -F' = ' '
/"(CpuMTempDeciC|CpuPTempDeciC|Temperature|GpuPanelFlipSample|GpuPanelHz|GpuRealMHz)" = / {
    split($1, key, "\""); print key[2] "=" $2
}'
/usr/sbin/sysctl -n kern.iceland_display
'''
MASK = (1 << 32) - 1
FIELDS = ('desktop', 'CpuMTempDeciC', 'CpuPTempDeciC', 'Temperature', 'GpuPanelFlipSample',
          'GpuPanelHz', 'GpuRealMHz', 'accepted', 'latches', 'retired', 'ticks', 'rejected', 'timeouts')


def parse(text):
    fields = dict(re.findall(r'\b(\w+)=(-?\d+)\b', text))
    missing = set(FIELDS) - fields.keys()
    if missing:
        raise ValueError('missing ' + ', '.join(sorted(missing)))
    row = {key: int(fields[key]) for key in FIELDS}
    if not (0 <= row['GpuPanelFlipSample'] < 1 << 64):
        raise ValueError('invalid panel sample')
    return row


def check(row):
    # Stop rather than retry on a confirmed lock or out-of-range sensor. A caller
    # that also runs a workload must have its own independent time/thermal limit.
    if row['desktop'] != 1:
        raise RuntimeError('desktop locked or login incomplete')
    if not (1000 <= row['Temperature'] < 3850 and
            all(100 <= row[k] < 870 for k in ('CpuMTempDeciC', 'CpuPTempDeciC'))):
        raise RuntimeError('temperature outside test limits')


def interval(before, after):
    # Same packed time/count and plausibility bounds as PadFpsHud/HudPolicy.h.
    # Battery and display snapshots are asynchronous, not a per-frame trace.
    a, b = before['GpuPanelFlipSample'], after['GpuPanelFlipSample']
    elapsed = ((b >> 32) - (a >> 32)) & MASK
    frames = (b - a) & MASK
    if (not 250 <= elapsed <= 3000 or frames * 1000 > elapsed * 160 or not after['GpuPanelHz'] or
            before['GpuPanelHz'] != after['GpuPanelHz']):
        return None
    return {'ms': elapsed, 'confirmed': frames, 'fps': round(1000 * frames / elapsed, 2)}


def sample(read, seconds, emit, clock=time.monotonic, pause=time.sleep):
    first = clock()
    end = first + seconds
    previous = None
    last_new = None
    valid = 0
    while clock() < end:
        try:
            row = parse(read(max(0.01, min(8, end - clock()))))
            if row['desktop'] == -1:
                raise ValueError('login incomplete')
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired, ValueError) as exc:
            # Never bridge a failed read. Only retry while the cold boot settles.
            if previous is not None or clock() - first >= 30:
                raise RuntimeError('panel read failed: ' + type(exc).__name__) from exc
            print('startup read unavailable; retrying', file=sys.stderr)
        else:
            check(row)
            now = clock()
            if previous is None or row['GpuPanelFlipSample'] != previous['GpuPanelFlipSample']:
                last_new = now
            elif now - last_new > 3:
                raise RuntimeError('stale driver sample')
            rate = interval(previous, row) if previous else None
            emit({**row, 'elapsed_s': round(now - first, 3), 'interval': rate})
            valid += rate is not None
            previous = row
        pause(max(0, min(1, end - clock())))
    if not valid:
        raise RuntimeError('no usable panel interval')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('host', help='SSH destination for this tablet')
    p.add_argument('--seconds', type=int, default=30)
    args = p.parse_args()
    if not 3 <= args.seconds <= 600 or args.host.startswith('-'):
        p.error('expected an SSH destination and 3 to 600 seconds')

    def read(timeout):
        return subprocess.check_output(['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5',
                                        args.host, '/bin/sh -s'], input=PROBE, text=True, timeout=timeout)
    try:
        sample(read, args.seconds, lambda data: print(json.dumps(data), flush=True))
    except RuntimeError as exc:
        sys.exit(str(exc))


if __name__ == '__main__':
    main()
