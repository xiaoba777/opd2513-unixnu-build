# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the generated stage script and critical runtime/kernel invariants without executing system commands."""
import ast
from pathlib import Path
import subprocess

source = Path('scripts/build-opd2513-runtime.py')
runtime_text = source.read_text(encoding='utf-8')
module = ast.parse(runtime_text, filename=str(source))
stage = next(ast.literal_eval(n.value) for n in module.body if isinstance(n, ast.Assign)
             and getattr(n.targets[0], 'id', None) == 'STAGE_SCRIPT')
subprocess.run(['/bin/sh', '-n'], input=stage, text=True, check=True)

for needle in ('com.apple.private.tcc.allow', 'kTCCServicePostEvent'):
    assert needle in runtime_text, f'Missing {needle} in {source}'
for needle in ('opd2513-osk-v2-clean', 'preventHighPerformanceConnections', 'com.apple.modelcatalogd'):
    assert needle in stage, f'Missing {needle} in STAGE_SCRIPT'

stack_patch = Path('patches/xnu-12377/iceland-board-ufs-pac.patch')
if stack_patch.is_file():
    patch_text = stack_patch.read_text(encoding='utf-8')
    assert 'unixnu_kernel_stack_shift = 31' in patch_text, (
        f'Expected unixnu_kernel_stack_shift = 31 in {stack_patch}'
    )

print('Runtime stage script syntax and critical invariants passed')
