#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the OPD Y700 GPU boot-argument profile and its argument dependencies.

The rules mirror the Y700 drivers under package/turnipmetal/y700/:
- BaldurGpuWatch.h parts(): irq/active need idle; recover needs irq and
  restart; rings=2 needs irq.
- BaldurGpuPlatform.cpp: platform levels 5..9 are refused; level 12 publishes
  and level 13 adds the probe; dark-off needs recover and dark-bw.
- BaldurGpuIdle.cpp: idle-host needs the idle worker; dark-bw, need and
  storage need idle-host; top needs idle.
- A840Catalog.cpp: OPD requires baldur-gpu-db=1 to load the live AOP command
  database.
- NativeLegacyDisplay.cpp: only gpu-metal=2 selects the OPD TurnipMetal
  surface-fence provider; the old C2/NativeMetal mode 1 and the default do not.
- The first Y700 image delivers TurnipMetal.bundle through the OPD GPU addon,
  so gpu-addon=1 and gpu-bundle-system=1 are required. fb-gpu is the retired
  C2 display GPU hand-off and is refused; the TurnipMetal fence provider
  replaces it.

This is a build-time/profile check. It does not modify an image, kernel command
line, boot_a or the tablet.
"""
import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parent
DEFAULT_PROFILE = ROOT / 'turnipmetal/opd/y700/gpu-bootargs-first.txt'

# Arguments whose values are integers consumed by the Y700 GPU code.
INT_ARGS = (
    'baldur-gpu-platform',
    'baldur-gpu-db',
    'baldur-gpu-idle',
    'baldur-gpu-idle-host',
    'baldur-gpu-irq',
    'baldur-gpu-active',
    'baldur-gpu-top',
    'baldur-gpu-recover',
    'baldur-gpu-restart',
    'baldur-gpu-rings',
    'baldur-gpu-dark-bw',
    'baldur-gpu-dark-off',
    'baldur-gpu-need',
    'baldur-gpu-storage',
    'baldur-gpu-usb-bw',
    'baldur-usb-rest',
    'gpu-metal',
    'gpu-addon',
    'gpu-bundle-system',
    'fb-gpu',
)
# Retired C2 GPU arguments. gpu-metal is not listed here: the OPD display needs
# mode 2 for its TurnipMetal provider, while the old C2 mode 1 is rejected by
# the mode check below. gpu-addon and gpu-bundle-system are not retired: the
# OPD GPU addon carries TurnipMetal.bundle, so both are required.
OLD_GPU_ARGS = (
    'iceland-gpu',
)


def parse_args(text):
    values = {}
    errors = []
    for token in text.split():
        name, sep, raw = token.partition('=')
        if not (name.startswith('baldur-gpu-') or name in INT_ARGS or
                name in OLD_GPU_ARGS):
            continue
        if name in values:
            errors.append(f'duplicate boot argument {name}')
            continue
        values[name] = raw if sep else ''
    return values, errors


def validate(values):
    errors = []
    warnings = []
    ints = {}
    for name in INT_ARGS:
        if name not in values:
            continue
        raw = values[name]
        if not raw:
            errors.append(f'{name} needs an integer value')
            ints[name] = None
            continue
        try:
            ints[name] = int(raw, 10)
        except ValueError:
            errors.append(f'{name}={raw!r} is not a decimal integer')
            ints[name] = None

    # Mandatory OPD arguments: without these the Y700 GPU platform does not
    # start or the AOP command database is not loaded.
    if 'gpu-metal' not in values:
        errors.append('missing gpu-metal=2; NativeLegacyDisplay selects the OPD TurnipMetal fence provider only with mode 2')
    elif ints.get('gpu-metal') != 2:
        errors.append(f'gpu-metal={ints.get("gpu-metal")!r} is not the OPD TurnipMetal display mode; the first static image needs gpu-metal=2')
    if 'baldur-gpu-platform' not in values:
        errors.append('missing baldur-gpu-platform=12 or 13; the Y700 GPU platform does not start without it')
    else:
        level = ints.get('baldur-gpu-platform')
        if level is not None:
            if level not in (0, 1, 2, 3, 4, 10, 11, 12, 13):
                errors.append(f'baldur-gpu-platform={level} is refused by BaldurGpuPlatform')
            elif level < 12:
                errors.append(f'baldur-gpu-platform={level} does not publish the GPU; the OPD profile needs 12 or 13')
    if 'baldur-gpu-db' not in values:
        errors.append('missing baldur-gpu-db=1; A840Catalog needs it to load the live AOP command DB')
    elif ints.get('baldur-gpu-db') != 1:
        errors.append('baldur-gpu-db must be 1; A840Catalog only accepts enabled == 1')
    for name, reason in (
        ('gpu-addon', 'the OPD GPU addon must mount to deliver GPUBundles/TurnipMetal.bundle'),
        ('gpu-bundle-system', 'the GPU addon bundles must be visible to the system and its sandboxes'),
    ):
        if name not in values:
            errors.append(f'missing {name}=1; {reason}')
        elif ints.get(name) != 1:
            errors.append(f'{name} must be 1; {reason}')
    if 'fb-gpu' in values:
        errors.append(
            'fb-gpu is the retired C2 display GPU hand-off; the Y700 TurnipMetal '
            'route uses gpu-metal=2 and must not pass fb-gpu (remove fb-gpu=1)'
        )

    idle = ints.get('baldur-gpu-idle')
    idle_on = isinstance(idle, int) and idle > 0
    if 'baldur-gpu-idle' not in values:
        warnings.append('the OPD first profile sets baldur-gpu-idle=300; without it the GPU holds its start row')
    elif idle == 0:
        warnings.append('baldur-gpu-idle=0 leaves the GPU on its start row; the OPD first profile sets 300')

    recommended = (
        ('baldur-gpu-idle-host', 'the host bandwidth vote stays at the launch vote'),
        ('baldur-gpu-irq', 'fences are polled'),
        ('baldur-gpu-active', 'the GPU works on one row'),
    )
    for name, consequence in recommended:
        if ints.get(name) != 1:
            warnings.append(f'the OPD first profile sets {name}=1: {consequence}')

    irq_on = ints.get('baldur-gpu-irq') == 1
    active_on = ints.get('baldur-gpu-active') == 1
    idle_host_on = ints.get('baldur-gpu-idle-host') == 1
    recover_on = ints.get('baldur-gpu-recover') == 1
    dark_bw_on = ints.get('baldur-gpu-dark-bw') == 1
    dark_off_on = ints.get('baldur-gpu-dark-off') == 1
    need_on = ints.get('baldur-gpu-need') == 1
    storage_on = ints.get('baldur-gpu-storage') == 1
    rings = ints.get('baldur-gpu-rings')
    restart = ints.get('baldur-gpu-restart')
    top = ints.get('baldur-gpu-top')
    usb_bw = ints.get('baldur-gpu-usb-bw')

    if irq_on and not idle_on:
        errors.append('baldur-gpu-irq=1 needs baldur-gpu-idle=<ms> (BaldurGpuWatch::parts)')
    if active_on and not idle_on:
        errors.append('baldur-gpu-active=1 needs baldur-gpu-idle=<ms> (BaldurGpuWatch::parts)')
    if idle_host_on and not idle_on:
        errors.append('baldur-gpu-idle-host=1 needs baldur-gpu-idle=<ms>')
    if top is not None and top > 0:
        if not idle_on:
            errors.append('baldur-gpu-top needs baldur-gpu-idle=<ms>')
        warnings.append('baldur-gpu-top raises the row above the boot row; the OPD first profile leaves it off until GPU heat input and real CLX limits are wired')
    if recover_on:
        if not irq_on:
            errors.append('baldur-gpu-recover=1 needs baldur-gpu-irq=1')
        if restart is None or not 5 <= restart <= 600:
            errors.append('baldur-gpu-recover=1 needs baldur-gpu-restart=5..600')
    if rings is not None and rings not in (1, 2):
        warnings.append(f'baldur-gpu-rings={rings} is ignored; the driver treats only 1 and 2')
    if rings == 2 and not irq_on:
        errors.append('baldur-gpu-rings=2 needs baldur-gpu-irq=1')
    if restart is not None and restart not in (0,) and not 5 <= restart <= 600:
        warnings.append('baldur-gpu-restart outside 5..600 is refused by BaldurGpuWatch::restartSeconds')
    if dark_bw_on:
        if not idle_on:
            errors.append('baldur-gpu-dark-bw=1 needs baldur-gpu-idle=<ms>')
        if not idle_host_on:
            errors.append('baldur-gpu-dark-bw=1 needs baldur-gpu-idle-host=1')
    if dark_off_on:
        if not recover_on:
            errors.append('baldur-gpu-dark-off=1 needs baldur-gpu-recover=1')
        if not idle_host_on:
            errors.append('baldur-gpu-dark-off=1 needs baldur-gpu-idle-host=1')
        if not dark_bw_on:
            errors.append('baldur-gpu-dark-off=1 needs baldur-gpu-dark-bw=1')
    if (need_on or storage_on) and (not idle_on or not idle_host_on):
        errors.append('baldur-gpu-need/storage need baldur-gpu-idle=<ms> and baldur-gpu-idle-host=1')
    if usb_bw is not None:
        if usb_bw not in (0, 1, 2):
            warnings.append(f'baldur-gpu-usb-bw={usb_bw} is outside the driver values 0..2')
        elif usb_bw > 0:
            if not dark_bw_on:
                errors.append('baldur-gpu-usb-bw needs baldur-gpu-dark-bw=1')
            if ints.get('baldur-usb-rest') != 1:
                errors.append('baldur-gpu-usb-bw needs baldur-usb-rest=1')

    old = [name for name in OLD_GPU_ARGS if name in values]
    if old:
        warnings.append('old C2/NativeMetal GPU arguments are present (' + ', '.join(old) +
                        '); the Y700 static 4K profile replaces them')
    return errors, warnings


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('bootargs', nargs='*',
                        help='boot argument string; default: the OPD first profile')
    parser.add_argument('--file', type=Path,
                        help='file containing boot arguments (comments allowed)')
    args = parser.parse_args()
    if args.file and args.bootargs:
        parser.error('give either positional boot arguments or --file, not both')
    if args.file:
        path = args.file
        if not path.is_file():
            parser.error(f'no such boot-argument file: {path}')
        text = ' '.join(line.split('#', 1)[0] for line in path.read_text().splitlines())
        label = str(path)
    elif args.bootargs:
        text = ' '.join(args.bootargs)
        label = 'command line'
    else:
        path = DEFAULT_PROFILE
        if not path.is_file():
            parser.error(f'missing profile {path}')
        text = ' '.join(line.split('#', 1)[0] for line in path.read_text().splitlines())
        label = str(path)
    values, parse_errors = parse_args(text)
    errors, warnings = validate(values)
    errors = parse_errors + errors
    print(f'{"FAILED" if errors else "OK"}: {label}')
    for warning in warnings:
        print(f'  warning: {warning}')
    for error in errors:
        print(f'  error: {error}')
    return 1 if errors else 0


if __name__ == '__main__':
    raise SystemExit(main())
