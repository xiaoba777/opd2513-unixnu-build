#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare two saved outputs of scripts/opd2513-release-check.sh.

Adapted from bobsixsixsix-boop/legion-y700-macos (tools/baldur-release-diff.py).
Bracketed substrings [...] are treated as volatile per-run measurements and ignored.

Exit status:
  0  NEW does not regress relative to PRESENT (no 'worse' or 'other FAIL')
  1  NEW has at least one 'worse' or 'other FAIL'
  2  Input file is not a complete opd2513-release-check output
"""
import argparse
from pathlib import Path
import re
import sys

HEAD = re.compile(r'== opd2513-release-check \S+, build (\S+)')
LINE = re.compile(r'(ok|FAIL|note) +(\S+) +(.*)')
VARIES = re.compile(r' ?\[[^\]]*\]')


def read(path: str):
    lines = Path(path).read_text(encoding='utf-8', errors='replace').splitlines()
    heads = [m for m in map(HEAD.match, lines) if m]
    if len(heads) != 1 or not any(line.startswith('== done: ') for line in lines):
        print(f'{path}: not one whole output of opd2513-release-check.sh', file=sys.stderr)
        sys.exit(2)
    items: dict[str, list[tuple[str, str]]] = {}
    for line in lines:
        found = LINE.fullmatch(line)
        if found:
            cleaned = VARIES.sub('', found[3]).strip()
            items.setdefault(found[2], []).append((found[1], cleaned))
        elif not line.startswith('== '):
            print(f'{path}: ignoring non-check line: {line[:100]}', file=sys.stderr)
    return heads[0][1], items


def compare(old: dict, new: dict):
    for name in [*old, *(n for n in new if n not in old)]:
        a, b = old.get(name, []), new.get(name, [])
        if len(a) > 1 or len(b) > 1 or name.endswith('.new'):
            yield from (('only in PRESENT', f'{name}: {text}') for _, text in a if (_, text) not in b)
            yield from (('only in NEW', f'{name}: {text}') for _, text in b if (_, text) not in a)
        elif not b:
            yield ('better' if a[0][0] == 'FAIL' else 'worse', f'{name}: {a[0][0]} {a[0][1]} -> missing')
        elif not a:
            yield ('worse' if b[0][0] == 'FAIL' else 'only in NEW', f'{name}: {b[0][0]} {b[0][1]}')
        elif a[0] != b[0]:
            failed = (a[0][0] == 'FAIL', b[0][0] == 'FAIL')
            kind = {(False, True): 'worse', (True, False): 'better', (True, True): 'other FAIL'}.get(failed, 'changed')
            yield kind, f'{name}: {a[0][0]} {a[0][1]} -> {b[0][0]} {b[0][1]}'
        elif b[0][0] == 'FAIL':
            yield 'same FAIL', f'{name}: {b[0][1]}'


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('present')
    parser.add_argument('new')
    args = parser.parse_args()
    (old_build, old), (new_build, new) = read(args.present), read(args.new)
    found = list(compare(old, new))
    print(f'{old_build} -> {new_build}: {len(old)} and {len(new)} items')
    order = ('worse', 'other FAIL', 'same FAIL', 'better', 'changed', 'only in PRESENT', 'only in NEW')
    for kind, text in sorted(found, key=lambda f: order.index(f[0])):
        print(f'{kind:<16} {text}')
    counts = {kind: sum(k == kind for k, _ in found) for kind in order}
    fails = sum(judgement == 'FAIL' for lines in new.values() for judgement, _ in lines)
    print(f'{len(found) - counts["same FAIL"]} differences, {counts["worse"]} worse, {counts["other FAIL"]} other FAIL; '
          f'{fails} FAIL in NEW')
    return 1 if counts['worse'] or counts['other FAIL'] else 0


if __name__ == '__main__':
    sys.exit(main())
