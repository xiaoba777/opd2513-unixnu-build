#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate OPD2513's BaldurGpuBoard.h from the stock live.dts.

Windows, IRQs, stream IDs, the ZAP region and the GPU node fields come from
live.dts.  Values live.dts does not carry are fixed OPD2513 facts documented
below: the fuse-selected slice count/chip ID and the A840 GPU properties from
the Mesa A840 device entry and OPD's old A840 register table.  The SMMU
geometry follows the SM8750 IDR constants in the imported A830Regs.h; OPD's
boot log gives IDR2 = 0x5511 (UBS/IAS = 48/36), and the SMMU context IRQ list
in live.dts matches the same SM8850/SM8850P SMMU v500.  NUMCB/NUMSMRG still
need the missing HARDWARE_BASELINE.md for direct confirmation.
"""
import argparse
import hashlib
import re
from pathlib import Path

# OPD2513 hardware facts not present in a plain live.dts.
GPU_SLICES = 3                 # OPD boot log: fuse=0x000000fc/0x00000007; Mesa A840 num_slices
GMEM_BYTES = 18 << 20          # Mesa A840 gmem_size, OPD old A840 table
GMU_CHIP_ID = 0x08020100       # OPD package/adreno840/IcelandGmu.h
UBWC_VERSION = 0x60000000      # OPD IcelandA840HwInit.h: UBWC 6.0
UBWC_FLAGS = 0
HIGHEST_BANK_BIT = 16          # OPD IcelandA840HwInit.h: UBWC 6.0 HBB 16
SMMU_STREAM_GROUPS = 24        # A830Regs.h SM8750 IDR0 NUMSMRG; OPD live.dts IRQ map matches
SMMU_CONTEXT_BANKS = 21        # A830Regs.h SM8750 IDR1 NUMCB
SMMU_VA_BITS = 48              # OPD boot log IDR2=0x5511 UBS=5
SMMU_IPA_BITS = 36             # OPD boot log IDR2=0x5511 IAS=1
EXPECTED_GPU_IRQ = 332
EXPECTED_HFI_IRQ = 336
EXPECTED_GMU_IRQ = 337
EXPECTED_SMMU_GLOBAL_IRQ = 706
EXPECTED_APPS_RSC_IRQ = 37
EXPECTED_CHIP_BASE = 0x44050a01
EXPECTED_CHIP_RUNTIME = 0x44050a31


def block_after(text, open_index):
    if text[open_index] != '{':
        raise ValueError('block does not start at a brace')
    depth = 0
    in_string = in_line = in_block = False
    i = open_index
    while i < len(text):
        c = text[i]
        nxt = text[i + 1] if i + 1 < len(text) else ''
        if in_line:
            if c == '\n':
                in_line = False
        elif in_block:
            if c == '*' and nxt == '/':
                in_block = False
                i += 1
        elif in_string:
            if c == '\\':
                i += 1
            elif c == '"':
                in_string = False
        elif c == '"':
            in_string = True
        elif c == '/' and nxt == '/':
            in_line = True
            i += 1
        elif c == '/' and nxt == '*':
            in_block = True
            i += 1
        elif c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return text[open_index:i + 1]
        i += 1
    raise ValueError('unterminated device-tree block')


def node_block(text, label):
    m = re.search(r'(?:^|\n)\s*' + re.escape(label) + r'\s*:\s*[^\n{]*\{', text)
    if not m:
        raise ValueError(f'missing node label {label}')
    return block_after(text, m.end() - 1)


def anonymous_block(text, name):
    m = re.search(r'(?:^|\n)\s*' + re.escape(name) + r'\s*\{', text)
    if not m:
        raise ValueError(f'missing child node {name}')
    return block_after(text, m.end() - 1)


def prop_list(text, name):
    m = re.search(r'(?:^|\n)\s*' + re.escape(name) + r'\s*=\s*<([^>]*)>;', text, re.S)
    if not m:
        raise ValueError(f'missing property {name}')
    return [int(x, 0) for x in m.group(1).split()]


def prop_one(text, name):
    values = prop_list(text, name)
    if len(values) != 1:
        raise ValueError(f'{name}: expected one value, got {len(values)}')
    return values[0]


def prop_strings(text, name):
    m = re.search(r'(?:^|\n)\s*' + re.escape(name) + r'\s*=\s*([^;]+);', text, re.S)
    if not m:
        raise ValueError(f'missing property {name}')
    return re.findall(r'"([^"]*)"', m.group(1))


def reg_ranges(text):
    v = prop_list(text, 'reg')
    if len(v) % 4:
        raise ValueError(f'reg is not 2+2 cells: {len(v)} values')
    return [((v[i] << 32) | v[i + 1], (v[i + 2] << 32) | v[i + 3]) for i in range(0, len(v), 4)]


def irq_list(text):
    v = prop_list(text, 'interrupts')
    if len(v) % 3:
        raise ValueError(f'interrupts is not triplets: {len(v)} values')
    out = []
    for i in range(0, len(v), 3):
        if v[i] != 0:
            raise ValueError(f'non-SPI interrupt descriptor at index {i}: {v[i]}')
        out.append(v[i + 1] + 32)
    return out


def named_range(text, name):
    names = prop_strings(text, 'reg-names')
    ranges = reg_ranges(text)
    if len(names) != len(ranges):
        raise ValueError('reg-names and reg length mismatch')
    return ranges[names.index(name)]


def named_irq(text, name):
    names = prop_strings(text, 'interrupt-names')
    irqs = irq_list(text)
    if len(names) != len(irqs):
        raise ValueError('interrupt-names and interrupts length mismatch')
    return irqs[names.index(name)]


def ccu_sysmem():
    # Mesa A840: a8xx_gen2 and a8xx_vpc_cache_lg, 6 CCUs of 18 MiB GMEM.
    # Order from fd6_gmem_cache.h: VPC BV position, VPC attr, VPC position,
    # color, depth.  sysmem fractions: color FULL, depth THREE_QUARTER.
    gmem, count = GMEM_BYTES, 6
    sizes = [0x8000, 0x20000, 0x10000, 0x20000, 0x30000]
    fractions = [0, 3]
    offset, offsets = gmem, []
    for size in sizes:
        offset -= count * size
        offsets.append(offset)
    color, depth = offsets[3:]
    if not (0 <= depth < color < gmem):
        raise ValueError('CCU carve-out out of GMEM')
    return (color >> 12) | (fractions[0] << 14) | ((depth >> 12) << 16) | (fractions[1] << 30)


def generate(dts_path):
    raw = Path(dts_path).read_bytes()
    dts = raw.decode('utf-8')
    sha = hashlib.sha256(raw).hexdigest()

    gpu = node_block(dts, 'msm_gpu')
    gpu_range = named_range(gpu, 'kgsl_3d0_reg_memory')
    rscc = named_range(gpu, 'rscc')
    cx_misc = named_range(gpu, 'cx_misc')
    gpu_irq = named_irq(gpu, 'kgsl_3d0_irq')
    chip_base = prop_one(gpu, 'qcom,chipid')
    if prop_one(gpu, 'qcom,ubwc-mode') != 6:
        raise ValueError('unexpected qcom,ubwc-mode')
    chip = (chip_base & ~0xf0) | (GPU_SLICES << 4)
    if chip_base != EXPECTED_CHIP_BASE or chip != EXPECTED_CHIP_RUNTIME:
        raise ValueError(f'unexpected chip id {chip_base:#x}/{chip:#x}')
    zap_node = node_block(dts, 'gpu_microcode_mem')
    zap = reg_ranges(zap_node)[0]
    zap_child = anonymous_block(gpu, 'zap-shader')
    zap_phandle = prop_one(zap_child, 'memory-region')
    if prop_one(zap_node, 'phandle') != zap_phandle:
        raise ValueError('GPU zap-shader does not reference gpu_microcode_mem')

    gmu = node_block(dts, 'gmu')
    gmu_base = reg_ranges(gmu)[0][0]
    hfi_irq = named_irq(gmu, 'hfi')
    gmu_irq = named_irq(gmu, 'gmu')
    gmu_iommus = prop_list(gmu, 'iommus')
    if len(gmu_iommus) != 3:
        raise ValueError('unexpected GMU iommus shape')
    gmu_sid = gmu_iommus[1]

    smmu = node_block(dts, 'kgsl_smmu')
    smmu_base, smmu_bytes = reg_ranges(smmu)[0]
    global_count = prop_one(smmu, '#global-interrupts')
    smmu_irqs = irq_list(smmu)
    if global_count != 1 or len(smmu_irqs) < 2:
        raise ValueError('unexpected SMMU interrupt layout')
    smmu_global = smmu_irqs[0]
    smmu_contexts = smmu_irqs[1:]
    if len(smmu_contexts) < SMMU_CONTEXT_BANKS:
        raise ValueError('too few SMMU context IRQs')

    kgsl_iommu = node_block(dts, 'kgsl_msm_iommu')
    gfx_user = node_block(kgsl_iommu, 'gfx3d_user')
    gfx_lpac = node_block(kgsl_iommu, 'gfx3d_lpac')
    gpu_iommus = prop_list(gfx_user, 'iommus')
    lpac_iommus = prop_list(gfx_lpac, 'iommus')
    if len(gpu_iommus) != 3 or len(lpac_iommus) != 3:
        raise ValueError('unexpected gfx3d iommus shape')
    gpu_sid = gpu_iommus[1]
    lpac_sid = lpac_iommus[1]

    gcc = node_block(dts, 'gcc')
    gcc_base, gcc_bytes = reg_ranges(gcc)[0]
    gpucc = node_block(dts, 'gpucc')
    gpucc_base, gpucc_bytes = reg_ranges(gpucc)[0]

    apps = node_block(dts, 'apps_rsc')
    apps_ranges = reg_ranges(apps)
    if len(apps_ranges) != 3:
        raise ValueError('apps_rsc does not have three DRV windows')
    apps_base, apps_bytes = apps_ranges[2]
    apps_irqs = irq_list(apps)
    if len(apps_irqs) != 3:
        raise ValueError('apps_rsc does not have three interrupts')
    apps_irq = apps_irqs[2]
    apps_drv2 = node_block(dts, 'apps_rsc_drv2')
    apps_tcs_offset = prop_one(apps_drv2, 'qcom,tcs-offset')

    cmd_db = node_block(dts, 'aop_cmd_db_mem')
    cmd_db_base, cmd_db_bytes = reg_ranges(cmd_db)[0]
    qmp = node_block(dts, 'aoss_qmp')
    qmp_base, qmp_bytes = reg_ranges(qmp)[0]
    ipcc = node_block(dts, 'ipcc_mproc')
    ipcc_base, ipcc_bytes = reg_ranges(ipcc)[0]

    values = {
        'gpuBase': gpu_range[0], 'gmuBase': gmu_base, 'gpuccBase': gpucc_base,
        'rsccBase': rscc[0], 'rsccBytes': rscc[1], 'gccBase': gcc_base,
        'gccBytes': gcc_bytes, 'appsRscBase': apps_base, 'appsRscBytes': apps_bytes,
        'appsTcsOffset': apps_tcs_offset, 'appsRscIrq': apps_irq,
        'cmdDbBase': cmd_db_base, 'cmdDbBytes': cmd_db_bytes,
        'cxMiscBase': cx_misc[0], 'cxMiscBytes': cx_misc[1],
        'gpuChipId': chip, 'gmemBytes': GMEM_BYTES, 'gpuSlices': GPU_SLICES,
        'gpuccBytes': gpucc_bytes, 'qmpBase': qmp_base, 'qmpBytes': qmp_bytes,
        'ipccBase': ipcc_base, 'ipccBytes': ipcc_bytes, 'zapBase': zap[0],
        'zapBytes': zap[1], 'gmuChipId': GMU_CHIP_ID, 'smmuBase': smmu_base,
        'smmuBytes': smmu_bytes, 'gpuIrq': gpu_irq, 'gmuIrq': gmu_irq,
        'hfiIrq': hfi_irq, 'smmuGlobal': smmu_global,
        'streamGroups': SMMU_STREAM_GROUPS, 'contextBanks': SMMU_CONTEXT_BANKS,
        'vaBits': SMMU_VA_BITS, 'ipaBits': SMMU_IPA_BITS, 'gpuSid': gpu_sid,
        'lpacSid': lpac_sid, 'gmuSid': gmu_sid, 'ubwcVersion': UBWC_VERSION,
        'ubwcFlags': UBWC_FLAGS, 'highestBankBit': HIGHEST_BANK_BIT,
        'ccuSysmem': ccu_sysmem(),
    }
    if values['gpuIrq'] != EXPECTED_GPU_IRQ or values['hfiIrq'] != EXPECTED_HFI_IRQ or \
       values['gmuIrq'] != EXPECTED_GMU_IRQ or values['smmuGlobal'] != EXPECTED_SMMU_GLOBAL_IRQ or \
       values['appsRscIrq'] != EXPECTED_APPS_RSC_IRQ:
        raise ValueError('IRQ layout does not match OPD2513 evidence')
    if (values['gpuSid'], values['lpacSid'], values['gmuSid']) != (0, 1, 5):
        raise ValueError(f'unexpected stream IDs {values["gpuSid"]}/{values["lpacSid"]}/{values["gmuSid"]}')

    lines = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated by gen_board.py from the OPD2513 stock live.dts.',
        '// Source SHA-256: ' + sha,
        '// OPD boot log: fuse=0x000000fc/0x00000007 (3 GPU slices), IDR2=0x5511,',
        '// runtime chip=0x44050a31.  A840 GMEM/CCU/slice data is from the A840',
        '// Mesa device entry and OPD\'s IcelandA840HwInit.h; SMMU geometry follows',
        '// A830Regs.h SM8750 IDR0/1/2 (OAS/UBS/IAS match) pending HARDWARE_BASELINE.md.',
        '// rsccBytes is an OPD addition for the GMU/RSCC window check.',
        '#pragma once',
        '#include <stdint.h>',
        '',
        'namespace BaldurGpuBoard {',
    ]
    for name, value in values.items():
        lines.append(f'inline constexpr uint32_t {name} = 0x{value:08x}u;')
    lines.append('inline constexpr uint32_t smmuContexts[] = {' +
                 ', '.join(f'0x{x:08x}u' for x in smmu_contexts) + '};')
    lines += ['}', '']
    return '\n'.join(lines), sha, values, smmu_contexts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dts', type=Path, required=True, help='OPD2513 stock live.dts')
    parser.add_argument('--out', type=Path)
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    if args.check and not args.out:
        parser.error('--check needs --out')
    text, sha, values, contexts = generate(args.dts)
    if args.check:
        if args.out.read_text() != text:
            raise SystemExit(f'{args.out} does not match the generated content')
        print(f'OK {args.out}: {len(values)} fields, {len(contexts)} SMMU context IRQs, source {sha}')
    elif args.out:
        args.out.write_text(text)
        print(f'wrote {args.out}: {len(values)} fields, {len(contexts)} SMMU context IRQs, source {sha}')
    else:
        print(text, end='')


if __name__ == '__main__':
    main()
