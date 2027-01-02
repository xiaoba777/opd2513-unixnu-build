# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests: never call SSH or touch a display."""
import contextlib
import io
import runpy
import subprocess

probe = runpy.run_path('scripts/sample-iceland-display.py')
subprocess.run(['/bin/sh', '-n'], input=probe['PROBE'], text=True, check=True)
parse, interval = probe['parse'], probe['interval']


def line(ms, count, hz=120, desktop=1, cpu=450, battery=3100):
    packed = ((ms & 0xffffffff) << 32) | (count & 0xffffffff)
    return (f'desktop={desktop}\nGpuPanelFlipSample={packed}\nGpuPanelHz={hz}\n'
            f'CpuMTempDeciC={cpu}\nCpuPTempDeciC=430\nTemperature={battery}\nGpuRealMHz=826\n'
            f'accepted={count} latches={count} retired={count} ticks={ms} rejected=0 timeouts=0\n')


start = parse(line(1000, 100))
assert interval(start, parse(line(2000, 160)))['fps'] == 60  # not the 120 Hz scan rate
assert interval(start, parse(line(2000, 100)))['fps'] == 0  # stationary desktop
assert interval(parse(line(2**32 - 500, 2**32 - 10)), parse(line(500, 110)))['fps'] == 120
for bad in (line(2000, 160, hz=60), line(2000, 99), line(2000, 300), line(4500, 160), line(1000, 100)):
    assert interval(start, parse(bad)) is None


def run(rows, error=None):
    outputs = []
    clock = [0]
    it = iter(rows)

    def next_row(timeout):
        assert 0 < timeout <= 8
        row = next(it)
        if row is None:
            raise subprocess.TimeoutExpired('fake read', timeout)
        return row

    with contextlib.redirect_stderr(io.StringIO()):
        try:
            probe['sample'](next_row, len(rows), outputs.append, lambda: clock[0],
                            lambda delay: clock.__setitem__(0, clock[0] + delay))
        except RuntimeError as exc:
            assert error and error in str(exc), exc
        else:
            assert error is None, error
    return outputs


normal = line(1000, 100)
recovered = run([None, 'truncated', line(500, 1, desktop=-1), normal, line(2000, 218)])
assert len(recovered) == 2 and recovered[-1]['interval']['fps'] == 118
run([None] * 36, 'read failed')
run([normal, None], 'read failed')
run([normal] * 5, 'stale')
run([line(0, 0, desktop=0)], 'locked')
for bad in (line(0, 0, cpu=870), line(0, 0, cpu=-1000), line(0, 0, battery=3850)):
    run([bad], 'temperature')
print('Display samples: confirmed rates, wrap, stale counters, cold retries and stop conditions passed')
