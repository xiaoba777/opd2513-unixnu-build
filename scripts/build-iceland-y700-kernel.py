#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the opt-in OPD2513 Y700 A840 4K TurnipMetal-only XNU kernel.

The repository's root board.toml and configs/iceland_macos_defconfig remain
the default 16 KiB NativeMetal route.  This tool creates a separate Git
worktree from the current commit, overlays the checked-in profiles/y700-4k
board and defconfig there, injects the external A840 CLX header path, and runs
UniXNU's defconfig + kernel build with the validated direct-archive link
inputs.  It is host-only: it never calls adb/fastboot or writes a device.

The Y700 link gate needs a previous native kernel as its symbol baseline under
the selected output root.  Use --prepare-only to inspect the materialized board
without building.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PROFILE_REL = Path("profiles/y700-4k")
PROFILE_BOARD_REL = PROFILE_REL / "board.toml"
PROFILE_DEFCONFIG_REL = PROFILE_REL / "iceland_macos_defconfig"
PROFILE_DEFCONFIG_NAME = "iceland_macos_defconfig"
CLX_PLACEHOLDER = "@Y700_CLX_HEADER@"
BASELINE_REL = Path(
    "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/"
    "mach.development.bcm2837.unstripped"
)
UNSAFE_PATH_CHARS = set(" \t\r\n'\"\\$;&|()<>`*?[]{}")


def fail(message: str) -> None:
    raise SystemExit(f"FATAL: {message}")


def check_path(label: str, path: Path) -> None:
    """The kernel and archive commands pass paths through shell-like parsing."""
    if not path.is_absolute():
        fail(f"{label} must be an absolute path: {path}")
    bad = sorted({char for char in str(path) if char in UNSAFE_PATH_CHARS})
    if bad:
        fail(f"{label} path contains shell-unsafe characters {bad!r}: {path}")


def git(repo: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        ["git", "-C", str(repo), *args],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if check and result.returncode != 0:
        fail(f"git {' '.join(args)} failed: {result.stderr.strip()}")
    return result


def render_profile_board(template: str, clx_header: Path) -> str:
    if template.count(CLX_PLACEHOLDER) != 1:
        fail(f"profile board must contain exactly one {CLX_PLACEHOLDER} placeholder")
    check_path("CLX header", clx_header)
    rendered = template.replace(CLX_PLACEHOLDER, str(clx_header))
    try:
        tomllib.loads(rendered)
    except tomllib.TOMLDecodeError as exc:
        fail(f"rendered profile board is not valid TOML: {exc}")
    return rendered


def output_work(out_root: Path, profile: dict) -> Path:
    name = profile["board"]["name"]
    os_profile = profile["board"]["os_profile"]
    defconfig = profile["kernel"]["defconfig"]
    if any(Path(part).name != part or part in (".", "..") for part in (name, os_profile, defconfig)):
        fail("profile board has an invalid name/os_profile/defconfig path component")
    return out_root / name / os_profile / defconfig.removesuffix("_defconfig")


def direct_link_archives(tree: Path) -> str:
    """Match the validated R39 final link: never use the ld -r combined object."""
    return (
        f"-Wl,-force_load,{tree}/build/y700-a840-link/libTurnipMetal-y700-core.a "
        f"-Wl,-force_load,{tree}/build/y700-a840/libY700A840.a "
        f"{tree}/build/y700-a840-compat/libY700A840Compat.a"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core-dir", type=Path,
                        default=Path(os.environ["CORE_DIR"]) if os.environ.get("CORE_DIR") else None,
                        help="UniXNU checkout (default: $CORE_DIR or <repo>/../UniXNU)")
    parser.add_argument("--board-dir", type=Path,
                        help="new board worktree directory (default: <repo>-y700-4k beside the repo)")
    parser.add_argument("--clx-header", type=Path,
                        default=Path(os.environ["Y700_CLX_HEADER"]) if os.environ.get("Y700_CLX_HEADER") else None,
                        help="external generated A840ClxOpd.h (required; not in Git)")
    parser.add_argument("--ath12k-objs", type=Path,
                        help="prebuilt Ath12k objects directory (sets ICELAND_ATH12K_OBJS_DIR)")
    parser.add_argument("--out", type=Path,
                        help="output root passed to UniXNU (default: $UNIXNU_OUT or <core>/out)")
    parser.add_argument("--target", choices=("DEBUG", "RELEASE"), default="DEBUG")
    parser.add_argument("-j", "--jobs", type=int)
    parser.add_argument("--prepare-only", action="store_true",
                        help="materialize the board worktree and stop before building")
    args = parser.parse_args()

    repo = Path(git(ROOT, "rev-parse", "--show-toplevel").stdout.strip())
    for rel in (PROFILE_BOARD_REL, PROFILE_DEFCONFIG_REL):
        if git(repo, "cat-file", "-e", f"HEAD:{rel.as_posix()}", check=False).returncode != 0:
            fail(f"current commit does not contain {rel}; commit the Y700 profile first")
    dirty = git(repo, "status", "--porcelain").stdout.strip()
    if dirty:
        print("WARNING: source checkout has uncommitted changes; the board worktree "
              "is created from HEAD and will not include them.", file=sys.stderr)

    if args.clx_header is None:
        fail("--clx-header (or Y700_CLX_HEADER) is required")
    clx_header = args.clx_header.resolve()
    check_path("CLX header", clx_header)
    if not clx_header.is_file():
        fail(f"CLX header not found: {clx_header}")

    core_dir = (args.core_dir or (repo.parent / "UniXNU")).resolve()
    check_path("core", core_dir)
    unixnu = core_dir / "unixnu"
    if not unixnu.is_file():
        fail(f"UniXNU checkout not found: {core_dir}")

    board_dir = (args.board_dir or (repo.parent / f"{repo.name}-y700-4k")).resolve()
    check_path("board", board_dir)
    if board_dir == repo or repo in board_dir.parents:
        fail("the board worktree must be outside the source checkout")
    if board_dir.exists():
        fail(f"board worktree already exists: {board_dir}; remove it first")
    if not board_dir.parent.is_dir():
        fail(f"board worktree parent directory does not exist: {board_dir.parent}")

    if args.out:
        out_root = args.out
    elif os.environ.get("UNIXNU_OUT"):
        out_root = Path(os.environ["UNIXNU_OUT"])
    else:
        out_root = core_dir / "out"
    out_root = out_root.resolve()
    check_path("output root", out_root)

    git(repo, "worktree", "add", "--detach", str(board_dir), "HEAD")

    profile_dir = board_dir / PROFILE_REL
    board_template = profile_dir / "board.toml"
    defconfig_source = profile_dir / "iceland_macos_defconfig"
    if not board_template.is_file() or not defconfig_source.is_file():
        fail(f"materialized board is missing the Y700 profile files: {profile_dir}")
    rendered = render_profile_board(board_template.read_text(encoding="utf-8"), clx_header)
    profile = tomllib.loads(rendered)
    if profile["kernel"]["defconfig"] != PROFILE_DEFCONFIG_NAME:
        fail("Y700 profile must use config.iceland_macos_defconfig")
    if not (board_dir / "configs").is_dir():
        fail(f"board worktree has no configs directory: {board_dir / 'configs'}")
    (board_dir / "board.toml").write_text(rendered, encoding="utf-8")
    (board_dir / "configs" / PROFILE_DEFCONFIG_NAME).write_bytes(
        defconfig_source.read_bytes())

    work = output_work(out_root, profile)
    tree = work / "tree"
    check_path("build tree", tree)
    baseline = tree / BASELINE_REL
    baseline_note = "present" if baseline.is_file() else "missing"
    print(f"Y700 4K kernel board: {board_dir}")
    print(f"Y700 4K output tree:  {tree}")
    print(f"Y700 link baseline:   {baseline_note} ({baseline})")
    if args.prepare_only:
        print("Prepared only; not building.")
        print(f"Remove with: git -C {repo} worktree remove {board_dir}")
        return 0
    if not baseline.is_file():
        fail("the Y700 link gate needs an existing native kernel baseline under this "
             "output root; build or restore one first, or use --prepare-only")

    env = os.environ.copy()
    env["UNIXNU_DEVICE"] = str(board_dir)
    env["CORE_DIR"] = str(core_dir)
    env["XNU_EXTRA_LD_ARCHIVES"] = direct_link_archives(tree)
    env["ZERO_AR_DATE"] = "1"
    if sys.platform == "darwin" and not env.get("DEVELOPER_DIR"):
        xcode = Path("/Applications/Xcode.app/Contents/Developer")
        if xcode.is_dir():
            env["DEVELOPER_DIR"] = str(xcode)
    ath12k = args.ath12k_objs or (Path(os.environ["ICELAND_ATH12K_OBJS_DIR"])
                                  if os.environ.get("ICELAND_ATH12K_OBJS_DIR") else None)
    if ath12k:
        ath12k = ath12k.resolve()
        check_path("Ath12k objects", ath12k)
        if not ath12k.is_dir():
            fail(f"Ath12k objects directory not found: {ath12k}")
        env["ICELAND_ATH12K_OBJS_DIR"] = str(ath12k)

    common = ["-D", str(board_dir), "--target", args.target, "--out", str(out_root)]
    if args.jobs:
        common += ["-j", str(args.jobs)]
    unixnu_cmd = [sys.executable, str(unixnu)]
    commands = [
        unixnu_cmd + ["defconfig", PROFILE_DEFCONFIG_NAME, *common],
        unixnu_cmd + ["build", "kernel", *common],
    ]
    # The kernel scripts invoke `python3` from several places.  Point that name
    # at this interpreter even when it was installed without a python3 alias.
    with tempfile.TemporaryDirectory(prefix="opd-y700-python-") as shim_dir:
        os.symlink(sys.executable, Path(shim_dir) / "python3")
        env["PATH"] = shim_dir + os.pathsep + env.get("PATH", "")
        for command in commands:
            try:
                subprocess.run(command, cwd=core_dir, env=env, check=True)
            except subprocess.CalledProcessError as exc:
                print(f"FATAL: build command failed with exit code {exc.returncode}; "
                      f"board kept at {board_dir}; logs under {work / 'logs'}", file=sys.stderr)
                return exc.returncode

    kernel = work / "kernel" / "kernel.macho"
    if not kernel.is_file():
        fail(f"build succeeded but {kernel} is missing")
    digest = hashlib.sha256(kernel.read_bytes()).hexdigest()
    print(f"kernel: {kernel} ({kernel.stat().st_size} B, SHA-256 {digest})")
    info_path = work / "kernel" / "kernel.json"
    if info_path.is_file():
        info = json.loads(info_path.read_text(encoding="utf-8"))
        print(f"mapping_complete={info.get('mapping_complete')} missing={info.get('missing')}")
        if info.get("mapping_complete") is False:
            fail("prelink mapping is incomplete")
    print(f"Remove the board worktree with: git -C {repo} worktree remove {board_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
