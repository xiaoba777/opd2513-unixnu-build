#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the A840 CLX extractor and generated kA840ClxOpd header."""
import hashlib
import runpy
import subprocess
import sys
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / "package/turnipmetal/opd/y700/gen_clx.py"

CATALOG = r"""
static const struct a6xx_hfi_clx_table_v2_cmd a840_clx_tbl = {
    .version = (2 << 16) | 1,
    .domain = {
        {
            .data = CLX_DATA(3, 4, 1, 2),
            .clxt = 11,
            .clxh = 12,
            .urg_mode = 0,
            .lkg_en = 1,
            .curr_budget = 13,
        },
        {
            .data = CLX_DATA(5, 6, 0, 3),
            .clxt = 14,
            .clxh = 15,
            .urg_mode = 1,
            .lkg_en = 0,
            .curr_budget = 16,
        },
    },
};

struct a6xx_hfi_limits_tbl a840_limits_tbl[] = {
    {
        .feature_id = GMU_MIT_IFF,
        .domain = GMU_GX_DOMAIN,
        .feature_rev = 7,
        .cfg = {
            .enable = 1,
            .msg_path = 1,
            .lkg_en = 0,
            .mode = 2,
            .sid = 5,
            .mit_time = 17,
            .curr_limit = 19,
        },
    },
    {
        .feature_id = GMU_MIT_IFF,
        .domain = GMU_MX_DOMAIN,
        .feature_rev = 8,
        .cfg = {
            .enable = 1,
            .msg_path = 1,
            .lkg_en = 0,
            .mode = 2,
            .sid = 5,
            .mit_time = 17,
            .curr_limit = 19,
        },
    },
    {
        .feature_id = GMU_MIT_PCLX,
        .domain = GMU_GX_DOMAIN,
        .feature_rev = 9,
        .cfg = {
            .enable = 1,
            .msg_path = 1,
            .lkg_en = 0,
            .mode = 2,
            .sid = 5,
            .mit_time = 17,
            .curr_limit = 19,
        },
    },
    {
        .feature_id = GMU_MIT_PCLX,
        .domain = GMU_MX_DOMAIN,
        .feature_rev = 10,
        .cfg = {
            .enable = 1,
            .msg_path = 1,
            .lkg_en = 0,
            .mode = 2,
            .sid = 5,
            .mit_time = 17,
            .curr_limit = 19,
        },
    },
};
DECLARE_ADRENO_LIMITS_TABLE(a840_limits);

static const struct adreno_info a8xx_gpus[] = {
    {
        .chip_ids = ADRENO_CHIP_IDS(0x44050a01),
        .a6xx = &(const struct a6xx_info) {
            .clx_tbl = &a840_clx_tbl,
            .limits_tbl = &a840_limits,
        },
    },
};
"""


def run_generator(catalog: Path, output: Path) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(GENERATOR), "--catalog", str(catalog), "--output", str(output)],
        text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)


def main() -> int:
    gen = runpy.run_path(str(GENERATOR))
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        catalog = tmp / "a6xx_catalog.c"
        catalog.write_text(CATALOG, encoding="utf-8")
        data = gen["extract"](catalog)
        gen["validate"](data)
        assert data["domains"] == [[3, 4, 1, 2, 11, 12, 0, 1, 13],
                                   [5, 6, 0, 3, 14, 15, 1, 0, 16]]
        assert data["limits"] == [[0, 0, 7, 1, 1, 0, 2, 5, 17, 19],
                                  [0, 1, 8, 1, 1, 0, 2, 5, 17, 19],
                                  [1, 0, 9, 1, 1, 0, 2, 5, 17, 19],
                                  [1, 1, 10, 1, 1, 0, 2, 5, 17, 19]]

        output = tmp / "A840ClxOpd.h"
        result = run_generator(catalog, output)
        assert result.returncode == 0, result.stdout
        header = output.read_text(encoding="ascii")
        digest = hashlib.sha256(catalog.read_bytes()).hexdigest()
        assert digest in header
        assert "kA840ClxOpd = {" in header
        assert "{3, 4, 1, 2, 11, 12, 0, 1, 13}" in header
        assert "{1, 1, 10, 1, 1, 0, 2, 5, 17, 19}" in header
        again = tmp / "A840ClxOpd-again.h"
        assert run_generator(catalog, again).returncode == 0
        assert header == again.read_text(encoding="ascii")

        bad = tmp / "bad.c"
        bad.write_text(CATALOG.replace("ADRENO_CHIP_IDS(0x44050a01)",
                                       "ADRENO_CHIP_IDS(0x44050a01), .chip_ids = ADRENO_CHIP_IDS(0x44050a02)"),
                       encoding="utf-8")
        assert run_generator(bad, tmp / "bad.h").returncode != 0

        bad.write_text(CATALOG.replace(".clx_tbl = &a840_clx_tbl", ".clx_tbl = &other"), encoding="utf-8")
        assert run_generator(bad, tmp / "bad.h").returncode != 0

        invalid = dict(data)
        invalid["domains"] = [list(row) for row in data["domains"]]
        invalid["domains"][0][0] = 64
        try:
            gen["validate"](invalid)
        except ValueError:
            pass
        else:
            raise AssertionError("A840 CLX rating 64 was accepted")

        invalid = dict(data)
        invalid["limits"] = [list(row) for row in data["limits"]]
        invalid["limits"][0][0] = 2
        try:
            gen["validate"](invalid)
        except ValueError:
            pass
        else:
            raise AssertionError("A840 CLX feature id 2 was accepted")

    print("A840 CLX catalog extraction and header generation passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
