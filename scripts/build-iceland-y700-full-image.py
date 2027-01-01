#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and verify the OPD2513 Y700 4K full host image stage.

The kernel-only builder, scripts/build-iceland-y700-kernel.py, stops after the
XNU kernel.  This wrapper runs the full-image stage validated by R42:

  ipsw fetch -> build payload firmware -> bootimg ->
  pack-opd2513-bootimg.py -> 96 MiB AVB wrapper

It requires an already-built 4K Y700 kernel under the selected output root and
an explicit prebuilt runtime base addon/trust.  It never rebuilds the kernel
and does not support a from-source runtime base: UniXNU's source-GPU-addon ABI
guard requires a NativeMetal ABI record, which this TurnipMetal-only kernel
does not carry.  The OPD runtime wrapper strips the base's NativeMetal entries
and stages TurnipMetal.  The wrapper is host-only: it never calls adb/fastboot,
starts a device, or writes boot_a or /data/adb/macos.  A host image built here
still has hardware_tested=false; any device validation needs explicit user
approval first.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import runpy
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from dataclasses import dataclass
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
UNSAFE_PATH_CHARS = set(" \t\r\n'\"\\$;&|()<>`*?[]{}")
Y700_REQUIRED_ARGS = (
    "no-lc=1",
    "gpu-metal=2",
    "gpu-addon=1",
    "gpu-bundle-system=1",
    "baldur-gpu-platform=12",
    "baldur-gpu-db=1",
    "baldur-gpu-idle=300",
    "baldur-gpu-idle-host=1",
    "baldur-gpu-irq=1",
    "baldur-gpu-active=1",
)
FORBIDDEN_C2_ARGS = {"gpu-metal=1", "fb-gpu=1"}
TURNIPMETAL_PREFIX = "GPUBundles/TurnipMetal.bundle/"
REQUIRED_AUDIO_ENTRIES = (
    "Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Contents/Info.plist",
    "Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Contents/MacOS/ShengAudio",
    "Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Contents/_CodeSignature/CodeResources",
)
BOOTSHIM_ENTRY = "bootshim/apfs_boot_util"
AVB_IMAGE_BYTES = 100_663_296
TRAILER_LIMIT_BYTES = 224 * 1024 * 1024
DEFAULT_UNIQUE_CHIP_ID = "25130001"
KERNEL_JSON_FORMAT = "MH_FILESET"
KERNEL_PAGE_SIZE = 4096
SOURCE_BASE_GUARD_NOTE = (
    "an explicit runtime base is required: UniXNU's require_adreno_abi guard "
    "rejects a from-source NativeMetal GPU addon for this TurnipMetal-only "
    "kernel (R45; see profiles/y700-4k/RUNTIME_BASE.md)"
)


@dataclass(frozen=True)
class BoardInfo:
    profile: dict
    args: tuple[str, ...]
    args_line: str
    defconfig_name: str
    defconfig_text: str
    os_profile: str
    os_version: str
    os_build: str
    runtime_target: str


@dataclass(frozen=True)
class KernelInfo:
    image: Path
    json_path: Path
    info: dict


@dataclass(frozen=True)
class Command:
    label: str
    argv: tuple[str, ...]


@dataclass(frozen=True)
class RunConfig:
    core: Path
    board: Path
    out_root: Path
    target: str
    uefi: Path
    seed: Path
    base_addon: Path
    base_trust: Path
    bundle: Path
    metadata: Path
    gpu_fw_dir: Path
    avb_wrapper: Path
    out: Path
    unique_chip_id: str
    jobs: int | None
    skip_ipsw_fetch: bool
    work: Path
    kernel_info: KernelInfo
    runtime_script: Path
    packer_script: Path
    board_info: BoardInfo


def fail(message: str) -> None:
    raise SystemExit(f"FATAL: {message}")


def check_path(label: str, path: Path) -> None:
    """The UniXNU scripts pass several paths through shell-like parsing."""
    if not path.is_absolute():
        fail(f"{label} must be an absolute path: {path}")
    bad = sorted({char for char in str(path) if char in UNSAFE_PATH_CHARS})
    if bad:
        fail(f"{label} path contains shell-unsafe characters {bad!r}: {path}")


def _resolve_path(label: str, value: Path | str | None) -> Path:
    if value is None:
        fail(f"{label} is required")
    path = Path(value).expanduser().resolve()
    check_path(label, path)
    return path


def _require_file(label: str, path: Path) -> Path:
    if not path.is_file():
        fail(f"{label} not found: {path}")
    return path


def _require_dir(label: str, path: Path) -> Path:
    if not path.is_dir():
        fail(f"{label} is not a directory: {path}")
    return path


def _safe_component(part: str) -> bool:
    return bool(part) and Path(part).name == part and part not in (".", "..")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _git_capture(repo: Path, *args: str) -> str | None:
    try:
        completed = subprocess.run(
            ["git", "-C", str(repo), *args],
            capture_output=True, check=False,
        )
    except OSError:
        return None
    if completed.returncode != 0:
        return None
    return completed.stdout.decode("utf-8", "replace").strip()


def _uefi_git_metadata(repo: Path) -> tuple[str | None, bool | None]:
    commit = _git_capture(repo, "rev-parse", "HEAD")
    if commit is None or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", commit) is None:
        commit = None
    status = _git_capture(repo, "status", "--porcelain", "--untracked-files=no")
    return commit, (None if status is None else bool(status))


def _load_json(path: Path, label: str) -> dict:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        fail(f"cannot read {label} {path}: {exc}")
    if not isinstance(value, dict):
        fail(f"{label} is not a JSON object: {path}")
    return value


def _dict_field(obj: dict, key: str, label: str) -> dict:
    value = obj.get(key)
    if not isinstance(value, dict):
        fail(f"{label} is missing object field {key!r}")
    return value


def _list_field(obj: dict, key: str, label: str) -> list:
    value = obj.get(key)
    if not isinstance(value, list):
        fail(f"{label} is missing array field {key!r}")
    return value


def _str_field(obj: dict, key: str, label: str) -> str:
    value = obj.get(key)
    if not isinstance(value, str) or not value:
        fail(f"{label} is missing non-empty string field {key!r}")
    return value


def _int_field(obj: dict, key: str, label: str) -> int:
    value = obj.get(key)
    if not isinstance(value, int) or isinstance(value, bool):
        fail(f"{label} is missing integer field {key!r}")
    return value


def _bool_field(obj: dict, key: str, label: str) -> bool:
    value = obj.get(key)
    if not isinstance(value, bool):
        fail(f"{label} is missing boolean field {key!r}")
    return value


def _hash_field(obj: dict, key: str, label: str) -> str:
    value = _str_field(obj, key, label)
    if len(value) != 64 or any(char not in "0123456789abcdef" for char in value):
        fail(f"{label}.{key} is not a lowercase SHA-256 hex value")
    return value


def _hex_cdhash(obj: dict, key: str, label: str) -> str:
    value = _str_field(obj, key, label)
    if len(value) != 40 or any(char not in "0123456789abcdef" for char in value):
        fail(f"{label}.{key} is not a lowercase CDHash hex value")
    return value


def _validate_kernel_info(info: dict, label: str) -> None:
    if _str_field(info, "format", label) != KERNEL_JSON_FORMAT:
        fail(f"{label} is not a {KERNEL_JSON_FORMAT} kernel report")
    if _int_field(info, "page_size", label) != KERNEL_PAGE_SIZE:
        fail(f"{label} is not a 4096-byte kernel")
    if info.get("mapping_complete") is not True:
        fail(f"{label} reports an incomplete prelink mapping")
    if info.get("missing") != {}:
        fail(f"{label} reports missing prelink symbols: {info.get('missing')!r}")
    if info.get("allow_missing") is not False:
        fail(f"{label} has allow_missing != false")


def load_board(board_dir: Path) -> BoardInfo:
    board_toml = _require_file("board.toml", board_dir / "board.toml")
    try:
        profile = tomllib.loads(board_toml.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, tomllib.TOMLDecodeError) as exc:
        fail(f"cannot parse {board_toml}: {exc}")
    board = _dict_field(profile, "board", str(board_toml))
    kernel = _dict_field(profile, "kernel", str(board_toml))
    payload = _dict_field(profile, "payload", str(board_toml))
    name = _str_field(board, "name", "board")
    os_profile = _str_field(board, "os_profile", "board")
    defconfig_name = _str_field(kernel, "defconfig", "kernel")
    for label, part in (("board.name", name), ("board.os_profile", os_profile),
                        ("kernel.defconfig", defconfig_name)):
        if not _safe_component(part):
            fail(f"invalid {label}: {part!r}")
    if not defconfig_name.endswith("_defconfig"):
        fail(f"kernel.defconfig must end in _defconfig: {defconfig_name}")

    raw_args = _list_field(payload, "kernel_args", "payload")
    if not raw_args or any(not isinstance(arg, str) or not arg for arg in raw_args):
        fail("payload.kernel_args must be a non-empty list of strings")
    args = tuple(raw_args)
    missing = [arg for arg in Y700_REQUIRED_ARGS if arg not in args]
    if missing:
        fail("board is not the verified Y700 TurnipMetal profile; missing "
             f"boot arguments: {', '.join(missing)}")
    old = [arg for arg in args
           if arg in FORBIDDEN_C2_ARGS or arg.startswith("iceland-gpu=")]
    if old:
        fail("board still contains old C2 GPU arguments: " + ", ".join(old))
    runtime = _dict_field(payload, "runtime", "payload")
    if runtime.get("gpu_addon") is not True:
        fail("payload.runtime.gpu_addon must be true for the full-image stage")
    os_profile_match = re.fullmatch(
        r"macos-([0-9]+(?:\.[0-9]+)*)-([A-Za-z0-9]+)", os_profile)
    if os_profile_match is None:
        fail("board.os_profile must be macos-<version>-<build>: " + os_profile)
    os_version, os_build = os_profile_match.groups()
    runtime_target = _str_field(runtime, "target", "payload.runtime")
    runtime_build = _str_field(runtime, "build", "payload.runtime")
    if runtime_build != os_build:
        fail("payload.runtime.build must match the board.os_profile build: "
             f"{runtime_build!r} != {os_build!r}")
    args_line = " ".join(args)
    if len(args_line.encode("utf-8")) > 1000:
        fail("payload.kernel_args is "
             f"{len(args_line.encode('utf-8'))} bytes; DarwinBoot allows 1000")

    defconfig_path = board_dir / "configs" / defconfig_name
    defconfig = _require_file(f"board defconfig {defconfig_name}", defconfig_path)
    defconfig_text = defconfig.read_text(encoding="utf-8")
    defconfig_lines = {line.strip() for line in defconfig_text.splitlines()
                       if line.strip() and not line.lstrip().startswith("#")}
    if "CONFIG_XNU_ARM64_16K_PAGES=n" not in defconfig_lines:
        fail("board defconfig is not the 4 KiB XNU route "
             "(missing CONFIG_XNU_ARM64_16K_PAGES=n)")
    if "CONFIG_XNU_NATIVE_CS_HASH_CACHE=y" not in defconfig_lines:
        fail("board defconfig must enable CONFIG_XNU_NATIVE_CS_HASH_CACHE=y "
             "for 4 KiB XNU code signing")
    if "CONFIG_XNU_NATIVE_ADRENO=n" not in defconfig_lines:
        fail("board defconfig still enables the old NativeMetal KMD "
             "(missing CONFIG_XNU_NATIVE_ADRENO=n)")
    if "ICELAND_VM16K" in defconfig_text:
        fail("board defconfig contains ICELAND_VM16K; this wrapper is for the 4 KiB Y700 route")
    return BoardInfo(profile=profile, args=args, args_line=args_line,
                     defconfig_name=defconfig_name,
                     defconfig_text=defconfig_text,
                     os_profile=os_profile, os_version=os_version,
                     os_build=os_build, runtime_target=runtime_target)


def output_work(out_root: Path, board_info: BoardInfo) -> Path:
    profile = board_info.profile
    name = _str_field(_dict_field(profile, "board", "board"),
                      "name", "board")
    os_profile = _str_field(_dict_field(profile, "board", "board"),
                            "os_profile", "board")
    defconfig = _str_field(_dict_field(profile, "kernel", "kernel"),
                           "defconfig", "kernel")
    for label, part in (("board.name", name), ("board.os_profile", os_profile),
                        ("kernel.defconfig", defconfig)):
        if not _safe_component(part):
            fail(f"invalid {label}: {part!r}")
    return out_root / name / os_profile / defconfig.removesuffix("_defconfig")


def load_kernel(work: Path) -> KernelInfo:
    image = _require_file("built Y700 kernel", work / "kernel" / "kernel.macho")
    json_path = _require_file("built Y700 kernel.json", work / "kernel" / "kernel.json")
    info = _load_json(json_path, "kernel.json")
    _validate_kernel_info(info, "kernel.json")
    return KernelInfo(image=image, json_path=json_path, info=info)


def _resolve_inputs(args: argparse.Namespace) -> RunConfig:
    core = _resolve_path("core directory", args.core_dir)
    _require_dir("core directory", core)
    _require_file("UniXNU core executable", core / "unixnu")
    board = _require_dir("board directory", _resolve_path("board directory", args.board_dir))
    out_root = _resolve_path("output root", args.out_root if args.out_root is not None else core / "out")
    _require_dir("output root", out_root)
    uefi = _require_dir("UEFI checkout", _resolve_path("UEFI checkout", args.uefi))
    seed = _require_file("Data seed", _resolve_path("Data seed", args.seed))
    avb = _require_file("AVB wrapper", _resolve_path("AVB wrapper", args.avb_wrapper))
    gpu_fw = _require_dir("GPU firmware directory",
                          _resolve_path("GPU firmware directory", args.gpu_firmware_dir))
    bundle = _require_dir("TurnipMetal bundle",
                          _resolve_path("TurnipMetal bundle", args.turnipmetal_bundle))

    runtime_base = None
    if args.runtime_base is not None:
        runtime_base = _require_dir("runtime base", _resolve_path("runtime base", args.runtime_base))
    if args.gpu_addon_base is None:
        if runtime_base is None:
            fail("provide --runtime-base or --gpu-addon-base; " + SOURCE_BASE_GUARD_NOTE)
        base_addon_raw = runtime_base / "base-gpu-addon.bin"
    else:
        base_addon_raw = args.gpu_addon_base
    if args.owner_trust_base is None:
        if runtime_base is None:
            fail("provide --runtime-base or --owner-trust-base; " + SOURCE_BASE_GUARD_NOTE)
        base_trust_raw = runtime_base / "base-owner-trust.bundle"
    else:
        base_trust_raw = args.owner_trust_base
    base_addon = _require_file("base GPU addon", _resolve_path("base GPU addon", base_addon_raw))
    base_trust = _require_file("base owner trust", _resolve_path("base owner trust", base_trust_raw))

    if args.turnipmetal_metadata is not None:
        metadata = _require_file("TurnipMetal metadata",
                                 _resolve_path("TurnipMetal metadata", args.turnipmetal_metadata))
    else:
        adjacent = bundle.parent / "TurnipMetal.json"
        if not adjacent.is_file():
            fail("TurnipMetal.json was not supplied and is not beside the bundle")
        metadata = _require_file("TurnipMetal metadata", _resolve_path("TurnipMetal metadata", adjacent))

    if args.jobs is not None and args.jobs <= 0:
        fail("--jobs must be positive")
    chip_id = str(args.unique_chip_id)
    if not re.fullmatch(r"[0-9a-fA-F]+", chip_id):
        fail("--unique-chip-id must be hexadecimal")

    board_info = load_board(board)
    work = output_work(out_root, board_info)
    kernel_info = load_kernel(work)
    runtime_script = _require_file("runtime builder", board / "scripts" / "build-opd2513-runtime.py")
    packer_script = _require_file("boot image packer", board / "scripts" / "pack-opd2513-bootimg.py")

    out = _resolve_path("output directory", args.out)
    if out.exists():
        fail(f"output directory already exists: {out}")
    if not out.parent.is_dir():
        fail(f"output directory parent is missing: {out.parent}")
    return RunConfig(
        core=core, board=board, out_root=out_root, target=args.target, uefi=uefi,
        seed=seed, base_addon=base_addon, base_trust=base_trust, bundle=bundle,
        metadata=metadata, gpu_fw_dir=gpu_fw, avb_wrapper=avb, out=out,
        unique_chip_id=chip_id, jobs=args.jobs,
        skip_ipsw_fetch=bool(args.skip_ipsw_fetch), work=work,
        kernel_info=kernel_info, runtime_script=runtime_script,
        packer_script=packer_script, board_info=board_info,
    )


def plan_pre_commands(config: RunConfig) -> list[Command]:
    py = sys.executable
    unixnu = str(config.core / "unixnu")
    common_data = ("-D", str(config.board), "--out", str(config.out_root),
                   "--target", config.target)
    commands: list[Command] = []
    if not config.skip_ipsw_fetch:
        commands.append(Command("ipsw fetch", (py, unixnu, "ipsw", "fetch", *common_data)))
    build = [py, unixnu, "build", "payload", "firmware", *common_data,
             "--uefi", str(config.uefi), "--data-ramdisk", str(config.seed),
             "--unique-chip-id", config.unique_chip_id,
             "--gpu-addon", str(config.base_addon),
             "--owner-trust-cache", str(config.base_trust)]
    if config.jobs is not None:
        build += ["-j", str(config.jobs)]
    commands.append(Command("build payload firmware", tuple(build)))
    bootimg = [py, unixnu, "bootimg", *common_data, "--uefi", str(config.uefi)]
    if config.jobs is not None:
        bootimg += ["-j", str(config.jobs)]
    commands.append(Command("boot image", tuple(bootimg)))
    return commands


def plan_image_commands(config: RunConfig) -> list[Command]:
    py = sys.executable
    embedded = config.out / "boot-opd2513-embedded.img"
    avb_image = config.out / "boot-macos-opd2513-local.img"
    return [
        Command("embedded boot image", (
            py, str(config.packer_script), "--core", str(config.core),
            "--uefi", str(config.uefi), "--board", str(config.board),
            "--target", config.target, "--output", str(embedded),
        )),
        Command("AVB 96 MiB image", (
            py, str(config.avb_wrapper), str(embedded), str(avb_image),
        )),
    ]


def _link_archives_env(config: RunConfig) -> str:
    tree = config.work / "tree"
    return (
        f"-Wl,-force_load,{tree}/build/y700-a840-link/libTurnipMetal-y700-core.a "
        f"-Wl,-force_load,{tree}/build/y700-a840/libY700A840.a "
        f"{tree}/build/y700-a840-compat/libY700A840Compat.a"
    )


def build_env(config: RunConfig, python_shim: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["CORE_DIR"] = str(config.core)
    env["BOARD_DIR"] = str(config.board)
    env["UEFI_DIR"] = str(config.uefi)
    env["UNIXNU_DEVICE"] = str(config.board)
    env["UNIXNU_UEFI"] = str(config.uefi)
    env["ZERO_AR_DATE"] = "1"
    env["XNU_EXTRA_LD_ARCHIVES"] = _link_archives_env(config)
    env["OPD_TURNIPMETAL_BUNDLE"] = str(config.bundle)
    env["OPD_TURNIPMETAL_METADATA"] = str(config.metadata)
    env["OPD_GPU_FIRMWARE_DIR"] = str(config.gpu_fw_dir)
    env["PATH"] = str(python_shim) + os.pathsep + env.get("PATH", "")
    xcode = Path("/Applications/Xcode.app/Contents/Developer")
    if not env.get("DEVELOPER_DIR") and xcode.is_dir():
        env["DEVELOPER_DIR"] = str(xcode)
    return env


def _print_plan(config: RunConfig) -> None:
    print("Host-only dry run; no command will be executed.")
    print(f"kernel: {config.kernel_info.image}")
    print(f"target OS: {config.board_info.os_profile} "
          f"(runtime target {config.board_info.runtime_target})")
    print("OPD_TURNIPMETAL_BUNDLE=" + str(config.bundle))
    print("OPD_TURNIPMETAL_METADATA=" + str(config.metadata))
    print("OPD_GPU_FIRMWARE_DIR=" + str(config.gpu_fw_dir))
    print("XNU_EXTRA_LD_ARCHIVES=" + _link_archives_env(config))
    for command in plan_pre_commands(config) + plan_image_commands(config):
        print(f"[{command.label}] {shlex.join(command.argv)}")
    print(f"output: {config.out} (would be created after the pre-build stages)")


def run_command(command: Command, config: RunConfig, env: dict[str, str]) -> None:
    print(f"== {command.label} ==", flush=True)
    print(shlex.join(command.argv), flush=True)
    rc = subprocess.run(command.argv, cwd=str(config.core), env=env, check=False).returncode
    if rc != 0:
        fail(f"{command.label} failed with exit status {rc}")


def copy_artifacts(config: RunConfig, out: Path) -> None:
    profile_dir = out / "profile"
    profile_dir.mkdir(parents=True, exist_ok=True)
    copies = [
        (config.kernel_info.image, out / "kernel.macho"),
        (config.kernel_info.json_path, out / "kernel.json"),
        (config.work / "payload" / "payload.img", out / "payload.img"),
        (config.work / "payload" / "payload.json", out / "payload.json"),
        (config.work / "boot" / "boot.img", out / "boot.img"),
        (config.work / "boot" / "boot.json", out / "boot.json"),
        (config.work / "runtime" / "opd2513-full-addon.bin", out / "opd2513-full-addon.bin"),
        (config.work / "runtime" / "opd2513-owner-trust.bundle", out / "opd2513-owner-trust.bundle"),
        (config.work / "runtime" / "opd2513-turnipmetal.json", out / "opd2513-turnipmetal.json"),
        (config.work / "runtime" / "opd2513-gpu-firmware.json", out / "opd2513-gpu-firmware.json"),
        (config.board / "board.toml", profile_dir / "board.toml"),
        (config.board / "configs" / config.board_info.defconfig_name,
         profile_dir / config.board_info.defconfig_name),
    ]
    for source, destination in copies:
        _require_file(f"artifact {source.name}", source)
        shutil.copy2(source, destination)
    print("== collect artifacts ==", flush=True)


def load_runtime(board_dir: Path) -> dict:
    runtime_path = board_dir / "scripts" / "build-opd2513-runtime.py"
    _require_file("runtime builder", runtime_path)
    runtime = runpy.run_path(str(runtime_path))
    required = ("read_gpu_addon", "valid_like_the_loader", "existing_trust_hashes",
                "is_native_metal_entry")
    missing = [name for name in required if not callable(runtime.get(name))]
    if missing:
        fail(f"{runtime_path} lacks helper(s): {', '.join(missing)}")
    return runtime


def _verify_addon_and_trust(out: Path, runtime: dict) -> dict:
    addon_path = _require_file("GPU addon", out / "opd2513-full-addon.bin")
    trust_path = _require_file("owner trust cache", out / "opd2513-owner-trust.bundle")
    entries = runtime["read_gpu_addon"](addon_path)
    names = [name for name, _, _ in entries]
    native = [name for name in names if runtime["is_native_metal_entry"](name)]
    if native:
        fail("final addon still contains NativeMetal entries: " + ", ".join(native[:8]))
    entry_map = {name: body for name, _, body in entries}

    turnip = _load_json(out / "opd2513-turnipmetal.json", "TurnipMetal report")
    gpu_fw = _load_json(out / "opd2513-gpu-firmware.json", "GPU firmware report")
    metadata = _dict_field(turnip, "metadata", "TurnipMetal report")
    metadata_files = _dict_field(metadata, "files", "TurnipMetal report")
    turnip_expected: dict[str, str] = {}
    for rel, digest in metadata_files.items():
        if not isinstance(rel, str) or not isinstance(digest, str):
            fail("TurnipMetal report metadata.files must map names to SHA-256")
        turnip_expected[TURNIPMETAL_PREFIX + rel] = digest
    if not turnip_expected:
        fail("TurnipMetal report has no staged files")
    actual_turnip = {name for name in names if name.startswith(TURNIPMETAL_PREFIX)}
    if actual_turnip != set(turnip_expected):
        missing = sorted(set(turnip_expected) - actual_turnip)
        extra = sorted(actual_turnip - set(turnip_expected))
        fail(f"TurnipMetal addon entries differ from metadata; missing={missing[:6]} extra={extra[:6]}")
    for name, expected in turnip_expected.items():
        if hashlib.sha256(entry_map[name]).hexdigest() != expected:
            fail(f"TurnipMetal addon file hash mismatch: {name}")

    firmware_prefix = _str_field(gpu_fw, "firmware_prefix", "GPU firmware report").rstrip("/")
    loader = _dict_field(gpu_fw, "loader", "GPU firmware report")
    contract = _dict_field(gpu_fw, "contract", "GPU firmware report")
    firmware_files = _list_field(contract, "files", "GPU firmware report")
    required_gpu = [
        _str_field(loader, "addon_path", "GPU firmware report").lstrip("/"),
        _str_field(loader, "launchd_plist", "GPU firmware report").lstrip("/"),
    ]
    for item in firmware_files:
        if not isinstance(item, dict):
            fail("GPU firmware contract file entry is not an object")
        name = _str_field(item, "name", "GPU firmware report")
        length = _int_field(item, "length", "GPU firmware report")
        raw_digest = _str_field(item, "sha256", "GPU firmware report")
        if len(raw_digest) != 64 or any(c not in "0123456789abcdef" for c in raw_digest):
            fail("GPU firmware contract file has an invalid SHA-256")
        entry_name = firmware_prefix + "/" + name
        if entry_name not in entry_map:
            fail(f"GPU firmware addon entry missing: {entry_name}")
        body = entry_map[entry_name]
        if len(body) != length or hashlib.sha256(body).hexdigest() != raw_digest:
            fail(f"GPU firmware addon entry content mismatch: {entry_name}")
        required_gpu.append(entry_name)
    required_entries = list(required_gpu) + list(REQUIRED_AUDIO_ENTRIES)
    required_entries.append(BOOTSHIM_ENTRY)
    missing = [name for name in required_entries if name not in entry_map]
    if missing:
        fail("final addon is missing required entries: " + ", ".join(missing))

    trust_data = trust_path.read_bytes()
    if not runtime["valid_like_the_loader"](trust_data):
        fail("owner trust cache does not have the loader-compatible format")
    turnip_cdhashes = _list_field(turnip, "cdhashes", "TurnipMetal report")
    if not turnip_cdhashes or any(not isinstance(h, str) for h in turnip_cdhashes):
        fail("TurnipMetal report has no CDHash list")
    helper_cdhash = _hex_cdhash(loader, "cdhash", "GPU firmware report")
    known = runtime["existing_trust_hashes"](trust_data)
    required_hashes = turnip_cdhashes + [helper_cdhash]
    missing_hashes = [h for h in required_hashes if h not in known]
    if missing_hashes:
        fail("owner trust cache lacks required CDHash(es): " + ", ".join(missing_hashes))
    modules, cdhashes = _trust_stats(trust_data)

    return {
        "bytes": addon_path.stat().st_size,
        "sha256": sha256_file(addon_path),
        "entries": len(entries),
        "native_metal_entries": 0,
        "turnipmetal_entries": sorted(actual_turnip),
        "audio_entries": list(REQUIRED_AUDIO_ENTRIES),
        "bootshim_entries": [BOOTSHIM_ENTRY],
        "firmware_entries": sorted(required_gpu),
        "apps_prefix_entries": sum(1 for n in names if n.startswith("apps/")),
        "required_files_verified": True,
        "trust_cache": {
            "bytes": trust_path.stat().st_size,
            "sha256": sha256_file(trust_path),
            "modules": modules,
            "cdhashes": cdhashes,
            "valid_like_loader": True,
            "turnipmetal_cdhashes_present": True,
            "firmware_loader_cdhash_present": True,
        },
    }


def _trust_stats(data: bytes) -> tuple[int, int]:
    if len(data) < 8:
        fail("owner trust cache is too short")
    count = struct.unpack_from("<I", data, 0)[0]
    if not 0 < count <= 128:
        fail("owner trust cache has an invalid module count")
    starts = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
    modules = 0
    cdhashes = 0
    for index in range(count):
        module = data[starts[index]:starts[index + 1]]
        if len(module) < 24:
            fail("owner trust cache module is truncated")
        version, _, entries = struct.unpack_from("<I16sI", module, 0)
        stride = {0: 20, 1: 22, 2: 24}.get(version)
        if stride is None or len(module) != 24 + entries * stride:
            fail("owner trust cache module has an unsupported layout")
        modules += 1
        cdhashes += entries
    return modules, cdhashes


def verify_output(out: Path, board: BoardInfo, runtime: dict,
                  expected_kernel_sha: str, avb_bytes: int = AVB_IMAGE_BYTES) -> dict:
    kernel_path = _require_file("kernel", out / "kernel.macho")
    kernel_json_path = _require_file("kernel report", out / "kernel.json")
    kernel_info = _load_json(kernel_json_path, "kernel.json")
    _validate_kernel_info(kernel_info, "output kernel.json")
    kernel_sha = sha256_file(kernel_path)
    if kernel_sha != expected_kernel_sha:
        fail("kernel.macho changed during the full-image stage")

    payload_path = _require_file("payload image", out / "payload.img")
    payload_json_path = _require_file("payload report", out / "payload.json")
    payload = _load_json(payload_json_path, "payload.json")
    payload_bytes = payload_path.stat().st_size
    payload_sha = sha256_file(payload_path)
    if _int_field(payload, "payload_bytes", "payload.json") != payload_bytes:
        fail("payload.json payload_bytes does not match payload.img")
    if _hash_field(payload, "payload_sha256", "payload.json") != payload_sha:
        fail("payload.json payload_sha256 does not match payload.img")
    if _hash_field(payload, "kernel_sha256", "payload.json") != kernel_sha:
        fail("payload.json kernel_sha256 does not match kernel.macho")
    if _hash_field(payload, "payload_kernel_sha256", "payload.json") != kernel_sha:
        fail("payload.json payload_kernel_sha256 does not match kernel.macho")
    if _bool_field(payload, "hardware_tested", "payload.json") is not False:
        fail("payload.json records hardware_tested=true")
    args = _str_field(payload, "kernel_args", "payload.json")
    if args != board.args_line:
        fail("payload kernel_args differs from the materialized board profile")
    args_bytes = len(args.encode("utf-8"))
    if args_bytes > 1000:
        fail(f"payload kernel_args is {args_bytes} bytes; DarwinBoot allows 1000")
    if any(arg in FORBIDDEN_C2_ARGS or arg.startswith("iceland-gpu=")
           for arg in args.split()):
        fail("payload kernel_args contains old C2 GPU arguments")

    addon_path = _require_file("GPU addon", out / "opd2513-full-addon.bin")
    trust_path = _require_file("owner trust cache", out / "opd2513-owner-trust.bundle")
    addon_sha = sha256_file(addon_path)
    trust_sha = sha256_file(trust_path)
    if _hash_field(payload, "gpu_addon_sha256", "payload.json") != addon_sha:
        fail("payload.json gpu_addon_sha256 does not match the addon")
    if _hash_field(payload, "trust_cache_sha256", "payload.json") != trust_sha:
        fail("payload.json trust_cache_sha256 does not match the trust cache")

    boot_path = _require_file("boot image", out / "boot.img")
    boot_json_path = _require_file("boot report", out / "boot.json")
    boot = _load_json(boot_json_path, "boot.json")
    boot_bytes = boot_path.stat().st_size
    boot_sha = sha256_file(boot_path)
    if _int_field(boot, "image_bytes", "boot.json") != boot_bytes:
        fail("boot.json image_bytes does not match boot.img")
    if _hash_field(boot, "image_sha256", "boot.json") != boot_sha:
        fail("boot.json image_sha256 does not match boot.img")
    if _int_field(boot, "header_version", "boot.json") != 4:
        fail("boot.json is not an Android boot header v4 image")
    if _int_field(boot, "ramdisk_bytes", "boot.json") != payload_bytes:
        fail("boot.json ramdisk_bytes does not match the payload")
    if _bool_field(boot, "hardware_tested", "boot.json") is not False:
        fail("boot.json records hardware_tested=true")
    fd_sha = _hash_field(boot, "fd_sha256", "boot.json")

    embedded_path = _require_file("embedded boot image",
                                  out / "boot-opd2513-embedded.img")
    embedded_json_path = _require_file("embedded boot report",
                                       out / "boot-opd2513-embedded.json")
    embedded = _load_json(embedded_json_path, "boot-opd2513-embedded.json")
    embedded_bytes = embedded_path.stat().st_size
    embedded_sha = sha256_file(embedded_path)
    if _int_field(embedded, "bytes", "boot-opd2513-embedded.json") != embedded_bytes:
        fail("embedded report bytes does not match the embedded image")
    if _hash_field(embedded, "sha256", "boot-opd2513-embedded.json") != embedded_sha:
        fail("embedded report sha256 does not match the embedded image")
    if _int_field(embedded, "header_version", "boot-opd2513-embedded.json") != 4:
        fail("embedded report is not a v4 boot image")
    if _int_field(embedded, "pagesize", "boot-opd2513-embedded.json") != KERNEL_PAGE_SIZE:
        fail("embedded report pagesize is not 4096")
    if _int_field(embedded, "fat_bytes", "boot-opd2513-embedded.json") != payload_bytes:
        fail("embedded report fat_bytes does not match the payload")
    if _hash_field(embedded, "payload_sha256", "boot-opd2513-embedded.json") != payload_sha:
        fail("embedded report payload_sha256 does not match payload.img")
    if _hash_field(embedded, "fd_sha256", "boot-opd2513-embedded.json") != fd_sha:
        fail("embedded report fd_sha256 does not match boot.json")
    if _bool_field(embedded, "hardware_tested", "boot-opd2513-embedded.json") is not False:
        fail("embedded report records hardware_tested=true")
    embedded_size = _int_field(embedded, "image_size_field_after",
                               "boot-opd2513-embedded.json")
    if boot_bytes >= TRAILER_LIMIT_BYTES or embedded_size >= TRAILER_LIMIT_BYTES:
        fail("boot image or embedded size field is not below the 224 MiB trailer limit")

    avb_path = _require_file("AVB image", out / "boot-macos-opd2513-local.img")
    avb_sha_path = _require_file("AVB SHA-256", out / "boot-macos-opd2513-local.img.sha256")
    if avb_path.stat().st_size != avb_bytes:
        fail(f"AVB image is {avb_path.stat().st_size} bytes, expected {avb_bytes}")
    avb_sha = sha256_file(avb_path)
    avb_sha_parts = avb_sha_path.read_text(encoding="utf-8").split()
    if not avb_sha_parts or avb_sha_parts[0] != avb_sha:
        fail("AVB SHA-256 file does not match the AVB image")

    profile_board = _require_file("output board.toml", out / "profile" / "board.toml")
    profile_defconfig = _require_file("output defconfig",
                                      out / "profile" / board.defconfig_name)
    try:
        output_profile = tomllib.loads(profile_board.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, tomllib.TOMLDecodeError) as exc:
        fail(f"cannot parse output board.toml: {exc}")
    output_payload = _dict_field(output_profile, "payload", "output board.toml")
    output_args = _list_field(output_payload, "kernel_args", "output board.toml")
    if tuple(output_args) != board.args:
        fail("output board.toml kernel_args differs from the build profile")
    if profile_defconfig.read_text(encoding="utf-8") != board.defconfig_text:
        fail("output defconfig differs from the build profile")

    addon_result = _verify_addon_and_trust(out, runtime)
    return {
        "kernel": {
            "bytes": kernel_path.stat().st_size,
            "sha256": kernel_sha,
            "page_size": KERNEL_PAGE_SIZE,
            "mapping_complete": True,
            "missing": {},
            "format": KERNEL_JSON_FORMAT,
            "original_branches": len(kernel_info.get("native_original_branches", [])),
        },
        "payload": {
            "bytes": payload_bytes,
            "sha256": payload_sha,
            "kernel_sha256": kernel_sha,
            "gpu_addon_sha256": addon_sha,
            "trust_cache_sha256": trust_sha,
            "kernel_args_bytes": args_bytes,
            "hardware_tested": False,
        },
        "boot_image": {
            "bytes": boot_bytes,
            "sha256": boot_sha,
            "header_version": 4,
            "ramdisk_bytes": payload_bytes,
            "fd_sha256": fd_sha,
            "hardware_tested": False,
        },
        "embedded_boot": {
            "bytes": embedded_bytes,
            "sha256": embedded_sha,
            "pagesize": KERNEL_PAGE_SIZE,
            "fat_bytes": payload_bytes,
            "image_size_field_after": embedded_size,
            "payload_sha256": payload_sha,
            "fd_sha256": fd_sha,
            "hardware_tested": False,
        },
        "avb96": {"bytes": avb_path.stat().st_size, "sha256": avb_sha},
        "gpu_addon": addon_result,
        "profile": {
            "kernel_args_bytes": args_bytes,
            "defconfig": board.defconfig_name,
            "output_board_toml": str(profile_board),
            "output_defconfig": str(profile_defconfig),
        },
        "kernel_args": args,
    }


def build_summary(config: RunConfig, verified: dict) -> dict:
    base_addon_sha = sha256_file(config.base_addon)
    base_trust_sha = sha256_file(config.base_trust)
    uefi_commit, uefi_dirty = _uefi_git_metadata(config.uefi)
    return {
        "schema_version": 1,
        "created_at": dt.datetime.now().astimezone().isoformat(timespec="seconds"),
        "tool": "scripts/build-iceland-y700-full-image.py",
        "host_only": True,
        "hardware_tested": False,
        "target": config.target,
        "unique_chip_id": config.unique_chip_id,
        "ipsw_fetch_skipped": config.skip_ipsw_fetch,
        "inputs": {
            "core": str(config.core),
            "board": str(config.board),
            "out_root": str(config.out_root),
            "os_profile": config.board_info.os_profile,
            "os_version": config.board_info.os_version,
            "os_build": config.board_info.os_build,
            "runtime_target": config.board_info.runtime_target,
            "uefi": str(config.uefi),
            "uefi_commit": uefi_commit,
            "uefi_dirty": uefi_dirty,
            "seed": str(config.seed),
            "base_addon": str(config.base_addon),
            "base_addon_sha256": base_addon_sha,
            "base_trust": str(config.base_trust),
            "base_trust_sha256": base_trust_sha,
            "turnipmetal_bundle": str(config.bundle),
            "turnipmetal_metadata": str(config.metadata),
            "gpu_firmware_dir": str(config.gpu_fw_dir),
            "avb_wrapper": str(config.avb_wrapper),
            "jobs": config.jobs,
        },
        "profile": {
            "defconfig": config.board_info.defconfig_name,
            "kernel_args_bytes": len(config.board_info.args_line.encode("utf-8")),
            "gpu_addon": True,
            "baldur_gpu_top": "baldur-gpu-top=" in config.board_info.args_line,
        },
        "outputs": verified,
        "normalized": {
            "target": config.target,
            "os_profile": config.board_info.os_profile,
            "os_version": config.board_info.os_version,
            "os_build": config.board_info.os_build,
            "runtime_target": config.board_info.runtime_target,
            "unique_chip_id": config.unique_chip_id,
            "kernel_sha256": verified["kernel"]["sha256"],
            "kernel_bytes": verified["kernel"]["bytes"],
            "kernel_args_bytes": verified["payload"]["kernel_args_bytes"],
            "base_addon_sha256": base_addon_sha,
            "base_trust_sha256": base_trust_sha,
            "gpu_addon_sha256": verified["gpu_addon"]["sha256"],
            "trust_cache_sha256": verified["gpu_addon"]["trust_cache"]["sha256"],
            "payload_sha256": verified["payload"]["sha256"],
            "boot_image_sha256": verified["boot_image"]["sha256"],
            "uefi_fd_sha256": verified["boot_image"]["fd_sha256"],
            "embedded_boot_sha256": verified["embedded_boot"]["sha256"],
            "avb96_sha256": verified["avb96"]["sha256"],
            "uefi_commit": uefi_commit,
            "uefi_dirty": uefi_dirty,
            "hardware_tested": False,
        },
        "safety": {
            "device_touched": False,
            "adb_used": False,
            "fastboot_used": False,
            "device_rebooted": False,
            "boot_a_modified": False,
            "data_adb_macos_written": False,
        },
        "limitations": [
            "No device validation was performed; any tablet boot or reboot requires explicit user approval.",
            "The wrapper reuses the existing kernel and an explicit prebuilt runtime base addon/trust; it never rebuilds the kernel, and a from-source NativeMetal runtime base is rejected by UniXNU's Adreno ABI guard for this TurnipMetal-only kernel (R45).",
            "baldur-gpu-top stays at whatever the materialized board profile specifies; the wrapper does not enable it.",
        ],
    }


def write_checksums(out: Path) -> None:
    lines = []
    for path in sorted(p for p in out.rglob("*") if p.is_file() and p.name != "SHA256SUMS"):
        lines.append(f"{sha256_file(path)}  {path.relative_to(out).as_posix()}")
    (out / "SHA256SUMS").write_text("\n".join(lines) + "\n", encoding="utf-8")


def create_parser() -> argparse.ArgumentParser:
    def env_path(name: str) -> Path | None:
        value = os.environ.get(name)
        return Path(value) if value else None

    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Example:\n"
            "  python3 scripts/build-iceland-y700-full-image.py \\\n"
            "    --core-dir ../UniXNU \\\n"
            "    --board-dir ../opd2513-unixnu-build-y700-4k \\\n"
            "    --uefi ../uefi-iceland --seed ../data-seed.dbr \\\n"
            "    --runtime-base ../inputs/y700-runtime-base-4k \\\n"
            "    --turnipmetal-bundle /path/TurnipMetal.bundle \\\n"
            "    --turnipmetal-metadata /path/TurnipMetal.json \\\n"
            "    --gpu-firmware-dir ../inputs/gpu-fw \\\n"
            "    --avb-wrapper /path/wrap-opd2513-avb96.py \\\n"
            "    --out ../dist-y700-r43\n\n"
            "Use --dry-run to print the planned host commands. The kernel must\n"
            "already have been built by scripts/build-iceland-y700-kernel.py."
        ),
    )
    parser.add_argument("--core-dir", type=Path, default=env_path("CORE_DIR"),
                        help="UniXNU core checkout (or CORE_DIR)")
    parser.add_argument("--board-dir", type=Path, default=env_path("UNIXNU_DEVICE"),
                        help="materialized Y700 board worktree (or UNIXNU_DEVICE)")
    parser.add_argument("--out-root", type=Path, default=env_path("UNIXNU_OUT"),
                        help="UniXNU output root (default: <core>/out; or UNIXNU_OUT)")
    parser.add_argument("--target", choices=("DEBUG", "RELEASE"), default="DEBUG")
    parser.add_argument("--uefi", type=Path, default=env_path("UNIXNU_UEFI"),
                        help="UEFI checkout (or UNIXNU_UEFI)")
    parser.add_argument("--seed", type=Path, required=True,
                        help="preserved Data seed")
    parser.add_argument("--runtime-base", type=Path,
                        help="directory with base-gpu-addon.bin and base-owner-trust.bundle "
                             "(required; a source-built base is rejected by the kernel ABI guard)")
    parser.add_argument("--gpu-addon-base", type=Path,
                        help="explicit base GPU addon (overrides --runtime-base)")
    parser.add_argument("--owner-trust-base", type=Path,
                        help="explicit base owner trust (overrides --runtime-base)")
    parser.add_argument("--turnipmetal-bundle", type=Path,
                        default=env_path("OPD_TURNIPMETAL_BUNDLE"),
                        help="prebuilt TurnipMetal.bundle (or OPD_TURNIPMETAL_BUNDLE)")
    parser.add_argument("--turnipmetal-metadata", type=Path,
                        default=env_path("OPD_TURNIPMETAL_METADATA"),
                        help="TurnipMetal.json (or OPD_TURNIPMETAL_METADATA)")
    parser.add_argument("--gpu-firmware-dir", type=Path,
                        default=env_path("OPD_GPU_FIRMWARE_DIR"),
                        help="gen80200 firmware directory (or OPD_GPU_FIRMWARE_DIR)")
    parser.add_argument("--avb-wrapper", type=Path, required=True,
                        help="external wrap-opd2513-avb96.py")
    parser.add_argument("--out", type=Path, required=True,
                        help="new output directory for the collected host artifacts")
    parser.add_argument("--unique-chip-id", default=DEFAULT_UNIQUE_CHIP_ID)
    parser.add_argument("-j", "--jobs", type=int)
    parser.add_argument("--skip-ipsw-fetch", action="store_true",
                        help="use the existing IPSW cache instead of running ipsw fetch")
    parser.add_argument("--dry-run", action="store_true",
                        help="validate inputs and print commands without building")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = create_parser().parse_args(argv)
    config = _resolve_inputs(args)
    if args.dry_run:
        _print_plan(config)
        return 0
    pre = plan_pre_commands(config)
    image = plan_image_commands(config)
    kernel_before = sha256_file(config.kernel_info.image)
    with tempfile.TemporaryDirectory(prefix="opd-y700-full-python-") as shim_dir:
        shim = Path(shim_dir)
        os.symlink(sys.executable, shim / "python3")
        env = build_env(config, shim)
        for command in pre:
            run_command(command, config, env)
        if sha256_file(config.kernel_info.image) != kernel_before:
            fail("the full-image stage changed kernel.macho; rebuild the Y700 kernel first")
        config.out.mkdir(parents=True, exist_ok=False)
        for command in image:
            run_command(command, config, env)
        copy_artifacts(config, config.out)
        runtime = load_runtime(config.board)
        verified = verify_output(config.out, config.board_info, runtime, kernel_before)
        summary_text = json.dumps(build_summary(config, verified), indent=2) + "\n"
        (config.out / "summary.json").write_text(summary_text, encoding="utf-8")
        write_checksums(config.out)
    print(f"SUCCESS: {config.out}")
    print(f"kernel:  {verified['kernel']['sha256']} ({verified['kernel']['bytes']} B)")
    print(f"payload: {verified['payload']['sha256']} ({verified['payload']['bytes']} B)")
    print(f"boot:    {verified['boot_image']['sha256']} ({verified['boot_image']['bytes']} B)")
    print(f"embedded: {verified['embedded_boot']['sha256']} ({verified['embedded_boot']['bytes']} B)")
    print(f"AVB:     {verified['avb96']['sha256']} ({verified['avb96']['bytes']} B)")
    print(f"addon:   {verified['gpu_addon']['entries']} entries, "
          f"{verified['gpu_addon']['native_metal_entries']} NativeMetal; "
          f"trust: {verified['gpu_addon']['trust_cache']['modules']} modules")
    print(f"summary: {config.out / 'summary.json'}")
    print("Hardware was not tested; no device operation was performed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
