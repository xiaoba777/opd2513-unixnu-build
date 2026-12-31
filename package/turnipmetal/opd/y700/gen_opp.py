#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate OPD2513's A840 GPU/GMU OPP rows from a stock live.dts capture.

The GPU speed bin is selected explicitly.  load_opps() and load_profile() in
package/adreno840/IcelandHfi.c are the existing OPD driver's OPP tables; this
script instead takes the values from live.dts, which is the board's hardware
truth.  The OPD boot log records the active fuse as 0x000000fc/0x00000007, so
the generated default selects the 0xfc bin.

Only OPP rows are generated here.  The AOP command DB rails/BCMs are OPD
runtime data and the CLX operating limits must come from a local catalog at
build time; neither is copied into this repository.
"""
import argparse
import hashlib
import re
from pathlib import Path

DEFAULT_SPEED_BIN = 0xfc
DEFAULT_BOOT_KHZ = 826000  # Y700 A840 start value; provisional policy for OPD


def block_after(text, open_index):
    """Return the text from the '{' at open_index through its matching '}'."""
    if text[open_index] != '{':
        raise ValueError('block does not start at a brace')
    depth = 0
    in_string = False
    in_line_comment = False
    in_block_comment = False
    i = open_index
    while i < len(text):
        c = text[i]
        nxt = text[i + 1] if i + 1 < len(text) else ''
        if in_line_comment:
            if c == '\n':
                in_line_comment = False
        elif in_block_comment:
            if c == '*' and nxt == '/':
                in_block_comment = False
                i += 1
        elif in_string:
            if c == '\\':
                i += 1
            elif c == '"':
                in_string = False
        elif c == '"':
            in_string = True
        elif c == '/' and nxt == '/':
            in_line_comment = True
            i += 1
        elif c == '/' and nxt == '*':
            in_block_comment = True
            i += 1
        elif c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return text[open_index:i + 1]
        i += 1
    raise ValueError('unterminated device-tree block')


def prop_int(text, name):
    value = prop_hex_list(text, name)
    if len(value) != 1:
        raise ValueError(f'{name}: expected one value, got {len(value)}')
    return value[0]


def prop_hex_list(text, name):
    m = re.search(r'(?:^|\n)\s*' + re.escape(name) + r'\s*=\s*<([^>]*)>;', text)
    if not m:
        raise ValueError(f'missing {name}')
    return [int(x, 0) for x in m.group(1).split()]


def parse_opps(dts_text, wanted_speed_bin):
    bins = []
    for m in re.finditer(r'qcom,gpu-pwrlevels-(\d+)\s*\{', dts_text):
        body = block_after(dts_text, m.end() - 1)
        sb = re.search(r'qcom,speed-bin\s*=\s*<(0x[0-9a-fA-F]+|\d+)>;', body)
        speed_bin = int(sb.group(1), 0) if sb else None
        # Other bins in the live tree may spell some OPP fields symbolically.
        # Only the active bin must be numerically complete.
        if speed_bin != wanted_speed_bin:
            bins.append((int(m.group(1)), speed_bin, []))
            continue
        opps = []
        for pm in re.finditer(r'qcom,gpu-pwrlevel@\d+\s*\{', body):
            p = block_after(body, pm.end() - 1)
            hz = prop_int(p, 'qcom,gpu-freq')
            if hz % 1000:
                raise ValueError(f'GPU frequency is not a whole kHz: {hz}')
            khz = hz // 1000
            level = prop_int(p, 'qcom,level')
            bus = prop_int(p, 'qcom,bus-freq')
            acd_match = re.search(r'(?:^|\n)\s*qcom,acd-level\s*=\s*<(0x[0-9a-fA-F]+|\d+)>;', p)
            acd = int(acd_match.group(1), 0) if acd_match else None
            opps.append((khz, level, bus, acd))
        opps.sort()
        bins.append((int(m.group(1)), speed_bin, opps))
    return bins


def parse_gmu(dts_text):
    gmu = re.search(r'gmu:\s*qcom,gmu@3d37000\s*\{', dts_text)
    if not gmu:
        raise ValueError('missing GMU node qcom,gmu@3d37000')
    body = block_after(dts_text, gmu.end() - 1)
    vals = prop_hex_list(body, 'qcom,gmu-freq-table')
    if len(vals) % 2:
        raise ValueError('GMU frequency table is not pairs')
    rows = []
    for i in range(0, len(vals), 2):
        if vals[i] % 1000:
            raise ValueError(f'GMU frequency is not a whole kHz: {vals[i]}')
        rows.append((vals[i] // 1000, vals[i + 1]))
    rows = [(khz, level) for khz, level in rows if khz]
    if not rows:
        raise ValueError('empty GMU frequency table')
    return sorted(rows)


def parse_gpu_node(dts_text):
    gpu = re.search(r'msm_gpu:\s*qcom,kgsl-3d0@3d00000\s*\{', dts_text)
    if not gpu:
        raise ValueError('missing GPU node qcom,kgsl-3d0@3d00000')
    return block_after(dts_text, gpu.end() - 1)


def generate(dts_path, speed_bin, boot_khz):
    raw = Path(dts_path).read_bytes()
    text = raw.decode('utf-8')
    gpu_node = parse_gpu_node(text)
    bus = prop_hex_list(gpu_node, 'qcom,bus-table-ddr')
    gmu = parse_gmu(text)
    bins = parse_opps(gpu_node, speed_bin)
    matches = [b for b in bins if b[1] == speed_bin]
    if len(matches) != 1:
        raise ValueError(f'speed bin {speed_bin:#x}: expected one block, got {len(matches)}')
    _, _, opps = matches[0]
    if not opps:
        raise ValueError('selected speed bin has no OPPs')
    rows = []
    for khz, level, bus_index, acd in opps:
        if bus_index >= len(bus):
            raise ValueError(f'bus index {bus_index} outside DDR table at {khz} kHz')
        if khz == 0 or not (0 <= level <= 0xffff) or not bus[bus_index]:
            raise ValueError(f'invalid OPP ({khz}, {level:#x}, bus {bus_index})')
        rows.append((khz, level, bus[bus_index], acd or 0, acd is not None))
    if any(a[0] >= b[0] for a, b in zip(rows, rows[1:])):
        raise ValueError('OPP rows are not strictly increasing')
    if boot_khz not in {r[0] for r in rows}:
        raise ValueError(f'boot {boot_khz} kHz is not one of the enabled OPPs')
    sha = hashlib.sha256(raw).hexdigest()
    out = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated by gen_opp.py from the OPD2513 stock live.dts.',
        '// Source SHA-256: ' + sha,
        f'// Selected GPU speed bin: {speed_bin:#x} (OPD boot fuse 0x000000fc/0x00000007).',
        f'// Boot OPP: {boot_khz // 1000} MHz (Y700 A840 start; provisional for OPD).',
        '// GPU OPPs are ascending.  AOP rails/BCMs and CLX are supplied at runtime/build time.',
        '#pragma once',
        '#include "A840Power.h"',
        '',
        'static constexpr A840Profile kOpdGpuProfile = {',
        '    {',
    ]
    for khz, level, peak, acd, has_acd in rows:
        out.append(f'        {{{khz}u, {level:#x}u, {peak:#x}u, {acd:#x}u, {"true" if has_acd else "false"}}},')
    out += ['    },', '    {']
    for khz, level in gmu:
        out.append(f'        {{{khz}u, {level:#x}u}},')
    out += [
        '    },',
        f'    {len(rows)}u, {len(gmu)}u, {boot_khz}u',
        '};',
        '',
    ]
    return ('\n'.join(out), sha, len(rows), len(gmu))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dts', type=Path, required=True, help='OPD2513 stock live.dts')
    parser.add_argument('--speed-bin', type=lambda x: int(x, 0), default=DEFAULT_SPEED_BIN)
    parser.add_argument('--boot-khz', type=int, default=DEFAULT_BOOT_KHZ)
    parser.add_argument('--out', type=Path)
    parser.add_argument('--check', action='store_true', help='compare with --out instead of writing')
    args = parser.parse_args()
    if args.check and not args.out:
        parser.error('--check needs --out')
    text, sha, gpu_count, gmu_count = generate(args.dts, args.speed_bin, args.boot_khz)
    if args.check:
        current = args.out.read_text()
        if current != text:
            raise SystemExit(f'{args.out} does not match the generated content')
        print(f'OK {args.out}: {gpu_count} GPU OPPs, {gmu_count} GMU OPPs, source {sha}')
    else:
        if args.out:
            args.out.write_text(text)
            print(f'wrote {args.out}: {gpu_count} GPU OPPs, {gmu_count} GMU OPPs, source {sha}')
        else:
            print(text, end='')


if __name__ == '__main__':
    main()
