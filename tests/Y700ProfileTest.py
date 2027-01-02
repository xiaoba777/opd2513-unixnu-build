#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the opt-in Y700 4K profile and its board materializer."""
import copy
import json
import os
import runpy
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BUILDER = ROOT / "scripts/build-iceland-y700-kernel.py"
DEFAULT_BOARD = ROOT / "board.toml"
DEFAULT_DEFCONFIG = ROOT / "configs/iceland_macos_defconfig"
PROFILE_DIR = ROOT / "profiles/y700-4k"
PROFILE_BOARD = PROFILE_DIR / "board.toml"
PROFILE_DEFCONFIG = PROFILE_DIR / "iceland_macos_defconfig"
DUMMY_CLX = Path(tempfile.gettempdir()) / "opd-y700-profile-test" / "A840ClxOpd.h"

Y700_GPU_ARGS = [
    "gpu-metal=2",
    "gpu-addon=1",
    "gpu-bundle-system=1",
    "baldur-gpu-platform=12",
    "baldur-gpu-db=1",
    "baldur-gpu-idle=300",
    "baldur-gpu-idle-host=1",
    "baldur-gpu-irq=1",
]
Y700_REMOVED_BASE_ARGS = {
    "msgbuf=1048576",
    "debug=0x14e",
    "opd2513-panic-reboot=1",
}
KEEP_BASE_ARGS = {
    "no-lc=1",
    "use_contiguous_hint=0",
    "interrupt-masked-debug-mode=0",
    "sched_preemption_disable_debug_mode=0",
    "-no_slto_panic",
    "window-auto=0",
}


def parse_defconfig(text):
    values = {}
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        key, separator, value = stripped.partition("=")
        assert separator, f"bad defconfig line: {line}"
        values[key] = value
    return values


def main():
    builder = runpy.run_path(str(BUILDER))
    render_board = builder["render_profile_board"]

    default_board = tomllib.loads(DEFAULT_BOARD.read_text(encoding="utf-8"))
    profile = tomllib.loads(render_board(
        PROFILE_BOARD.read_text(encoding="utf-8"), DUMMY_CLX))
    rendered = profile

    # The repository default stays on the 16 KiB NativeMetal route.
    assert default_board["kernel"]["archives"][-2:] == [
        "build-iceland-legacy-display.py",
        "build-iceland-adreno840.py",
    ]
    default_cfg = parse_defconfig(DEFAULT_DEFCONFIG.read_text(encoding="utf-8"))
    assert default_cfg["CONFIG_XNU_NATIVE_ADRENO"] == "y"
    assert "-DICELAND_VM16K=1" in default_cfg["CONFIG_XNU_EXTRA_CFLAGS"]
    assert default_board["payload"]["runtime"]["gpu_addon"] is False

    # The profile changes the GPU route and opts in to adaptive panel refresh.
    expected = copy.deepcopy(default_board)
    expected["kernel"]["archives"] = default_board["kernel"]["archives"][:-2] + [
        "build-iceland-legacy-display.py --y700-gpu --output-dir build/native-legacy-display",
        "build-iceland-turnipmetal.py --compile-only",
        f"build-iceland-y700-a840.py --bootable --clx-header {DUMMY_CLX}",
        "link-iceland-y700-a840.py --link-only --require-bootable",
        "build-iceland-y700-compat.py",
        "prepare-iceland-y700-link.py",
    ]
    default_args = default_board["payload"]["kernel_args"]
    assert default_args.count("iceland-gpu-dcvs=1") == 1
    expected_args = []
    for arg in default_args:
        if arg == "dpu-direct=1":
            expected_args.extend([arg, "iceland-idle-hz=60"])
        elif arg == "iceland-gpu-dcvs=1":
            expected_args.extend(Y700_GPU_ARGS)
        elif arg in Y700_REMOVED_BASE_ARGS:
            continue
        else:
            expected_args.append(arg)
    expected["payload"]["kernel_args"] = expected_args
    expected["payload"]["runtime"]["gpu_addon"] = True
    assert profile == expected, "profiles/y700-4k/board.toml is out of sync with board.toml"
    assert all(arg not in profile["payload"]["kernel_args"]
               for arg in ("iceland-gpu=11", "gpu-metal=1", "fb-gpu=1"))
    assert not (Y700_REMOVED_BASE_ARGS & set(profile["payload"]["kernel_args"]))
    assert KEEP_BASE_ARGS.issubset(profile["payload"]["kernel_args"])
    command_line = " ".join(profile["payload"]["kernel_args"])
    assert len(command_line.encode()) <= 1000, "DarwinBoot command line exceeds 1000 bytes"

    # The only defconfig changes are removing the 16 KiB define, enabling the
    # 4 KiB CS hash cache, and disabling the old KMD.
    expected_cfg = dict(default_cfg)
    expected_cfg["CONFIG_XNU_EXTRA_CFLAGS"] = default_cfg[
        "CONFIG_XNU_EXTRA_CFLAGS"].replace(" -DICELAND_VM16K=1", "")
    expected_cfg["CONFIG_XNU_NATIVE_CS_HASH_CACHE"] = "y"
    expected_cfg["CONFIG_XNU_NATIVE_ADRENO"] = "n"
    profile_cfg = parse_defconfig(PROFILE_DEFCONFIG.read_text(encoding="utf-8"))
    assert profile_cfg == expected_cfg
    assert "-DICELAND_VM16K=1" not in profile_cfg["CONFIG_XNU_EXTRA_CFLAGS"]

    # The final link must force-load the separate archives, never the ld -r object.
    tree = Path("/tmp/opd-y700-profile-tree")
    link = builder["direct_link_archives"](tree)
    assert link == (
        f"-Wl,-force_load,{tree}/build/y700-a840-link/libTurnipMetal-y700-core.a "
        f"-Wl,-force_load,{tree}/build/y700-a840/libY700A840.a "
        f"{tree}/build/y700-a840-compat/libY700A840Compat.a"
    )
    assert "libTurnipMetalY700A840.o" not in link
    assert builder["output_work"](Path("/tmp/opd-y700-profile-out"), rendered) == Path(
        "/tmp/opd-y700-profile-out/iceland/macos-27.3-26C5035r/iceland_macos")

    # A minimal committed repository is enough to exercise worktree materialization.
    with tempfile.TemporaryDirectory(prefix="opd-y700-profile-") as temp_name:
        temp = Path(temp_name)
        repo = temp / "repo"
        (repo / "profiles" / "y700-4k").mkdir(parents=True)
        (repo / "scripts").mkdir()
        (repo / "configs").mkdir()
        shutil.copy2(PROFILE_BOARD, repo / "profiles/y700-4k/board.toml")
        shutil.copy2(PROFILE_DEFCONFIG,
                     repo / "profiles/y700-4k/iceland_macos_defconfig")
        shutil.copy2(BUILDER, repo / "scripts/build-iceland-y700-kernel.py")
        shutil.copy2(DEFAULT_DEFCONFIG,
                     repo / "configs/iceland_macos_defconfig")
        (repo / "board.toml").write_text(
            "# default sentinel; must stay untouched\nschema_version = 2\n",
            encoding="utf-8")
        subprocess.run(["git", "init", "-q", str(repo)], check=True)
        subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
        subprocess.run([
            "git", "-C", str(repo), "-c", "user.name=Test",
            "-c", "user.email=test@example.invalid", "-c", "commit.gpgSign=false",
            "commit", "-qm", "profile test",
        ], check=True)

        core = temp / "UniXNU"
        core.mkdir()
        (core / "unixnu").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        clx = temp / "clx" / "A840ClxOpd.h"
        clx.parent.mkdir()
        clx.write_text("// test header\n", encoding="utf-8")
        board_dir = temp / "board"
        result = subprocess.run(
            [sys.executable, str(repo / "scripts/build-iceland-y700-kernel.py"),
             "--core-dir", str(core), "--board-dir", str(board_dir),
             "--clx-header", str(clx), "--prepare-only"],
            text=True, capture_output=True)
        assert result.returncode == 0, result.stdout + result.stderr
        assert "Prepared only; not building." in result.stdout
        materialized = tomllib.loads(
            (board_dir / "board.toml").read_text(encoding="utf-8"))
        rendered_here = tomllib.loads(render_board(
            PROFILE_BOARD.read_text(encoding="utf-8"), clx.resolve()))
        assert materialized == rendered_here
        assert (board_dir / "configs/iceland_macos_defconfig").read_bytes() == \
            PROFILE_DEFCONFIG.read_bytes()
        assert "default sentinel" in (repo / "board.toml").read_text(encoding="utf-8")
        assert (repo / "configs/iceland_macos_defconfig").read_bytes() == \
            DEFAULT_DEFCONFIG.read_bytes()

        # Build-mode smoke test with a fake UniXNU that records commands and env.
        (core / "unixnu").write_text(
            "import json, os, shutil, subprocess, sys, tomllib\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "board = Path(args[args.index('-D') + 1])\n"
            "out = Path(args[args.index('--out') + 1])\n"
            "conf = tomllib.loads((board / 'board.toml').read_text())\n"
            "work = out / conf['board']['name'] / conf['board']['os_profile'] / "
            "conf['kernel']['defconfig'].removesuffix('_defconfig')\n"
            "python3 = shutil.which('python3') or ''\n"
            "probe = subprocess.run([python3, '-c', 'import tomllib'], capture_output=True)\n"
            "record = {'args': args, 'python3': python3,\n"
            "          'python3_tomllib': probe.returncode == 0,\n"
            "          'env': {k: os.environ.get(k) for k in (\n"
            "              'XNU_EXTRA_LD_ARCHIVES', 'UNIXNU_DEVICE', 'CORE_DIR',\n"
            "              'ICELAND_ATH12K_OBJS_DIR')}}\n"
            "with open(os.environ['Y700_FAKE_LOG'], 'a', encoding='utf-8') as log:\n"
            "    log.write(json.dumps(record) + '\\n')\n"
            "if args[0] == 'build':\n"
            "    kernel = work / 'kernel'\n"
            "    kernel.mkdir(parents=True, exist_ok=True)\n"
            "    (kernel / 'kernel.macho').write_bytes(b'fake kernel\\n')\n"
            "    (kernel / 'kernel.json').write_text(\n"
            "        json.dumps({'mapping_complete': True, 'missing': {}}))\n",
            encoding="utf-8")
        out_root = (temp / "out").resolve()
        work = builder["output_work"](out_root, rendered)
        baseline = work / "tree" / builder["BASELINE_REL"]
        baseline.parent.mkdir(parents=True)
        baseline.write_bytes(b"baseline\n")
        ath12k = temp / "ath12k"
        ath12k.mkdir()
        fake_log = temp / "fake-unixnu.log"
        fake_env = os.environ.copy()
        fake_env["Y700_FAKE_LOG"] = str(fake_log)
        build_board = temp / "board-build"
        result = subprocess.run(
            [sys.executable, str(repo / "scripts/build-iceland-y700-kernel.py"),
             "--core-dir", str(core), "--board-dir", str(build_board),
             "--clx-header", str(clx), "--out", str(out_root),
             "--ath12k-objs", str(ath12k), "-j", "2"],
            text=True, capture_output=True, env=fake_env)
        assert result.returncode == 0, result.stdout + result.stderr
        assert "mapping_complete=True" in result.stdout
        records = [json.loads(line) for line in fake_log.read_text(
            encoding="utf-8").splitlines() if line.strip()]
        assert [record["args"][0] for record in records] == ["defconfig", "build"]
        assert records[0]["args"][1] == "iceland_macos_defconfig"
        assert records[1]["args"][:2] == ["build", "kernel"]
        assert all(record["python3_tomllib"] for record in records)
        assert all(record["env"]["UNIXNU_DEVICE"] == str(build_board.resolve())
                   for record in records)
        assert all(record["env"]["CORE_DIR"] == str(core.resolve())
                   for record in records)
        assert all(record["env"]["ICELAND_ATH12K_OBJS_DIR"] == str(ath12k.resolve())
                   for record in records)
        expected_link = builder["direct_link_archives"](work / "tree")
        assert all(record["env"]["XNU_EXTRA_LD_ARCHIVES"] == expected_link
                   for record in records)
        assert (work / "kernel/kernel.macho").read_bytes() == b"fake kernel\n"

    print("Y700 4K profile and board materializer contract passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
