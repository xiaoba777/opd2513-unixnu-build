#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Contract tests for scripts/build-iceland-y700-full-image.py."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
WRAPPER = ROOT / "scripts/build-iceland-y700-full-image.py"
mod = runpy.run_path(str(WRAPPER))
runtime = runpy.run_path(str(ROOT / "scripts/build-opd2513-runtime.py"))


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_json(path: Path, value: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def expect_fail(func, needle: str) -> None:
    try:
        func()
    except SystemExit as exc:
        assert needle in str(exc), f"expected {needle!r}, got {exc!s}"
        return
    raise AssertionError(f"expected SystemExit containing {needle!r}")


def make_git_repo(base: Path) -> tuple[Path, str]:
    base.mkdir(parents=True)
    (base / "README").write_text("uefi test checkout\n", encoding="utf-8")

    def git(*args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            ["git", "-C", str(base), *args],
            text=True, capture_output=True, check=True,
        )

    git("init", "-q")
    git("config", "user.email", "test@example.invalid")
    git("config", "user.name", "Y700 Full Image Test")
    git("config", "commit.gpgsign", "false")
    git("add", "README")
    git("commit", "-q", "-m", "initial")
    head = git("rev-parse", "HEAD").stdout.strip()
    return base, head


def make_board(base: Path, mutate_board=None, mutate_defconfig=None) -> Path:
    board = base / "board"
    (board / "configs").mkdir(parents=True)
    (board / "scripts").mkdir()
    board_text = (ROOT / "profiles/y700-4k/board.toml").read_text(encoding="utf-8")
    defconfig_text = (ROOT / "profiles/y700-4k/iceland_macos_defconfig").read_text(encoding="utf-8")
    if mutate_board:
        board_text = mutate_board(board_text)
    if mutate_defconfig:
        defconfig_text = mutate_defconfig(defconfig_text)
    (board / "board.toml").write_text(board_text, encoding="utf-8")
    (board / "configs/iceland_macos_defconfig").write_text(defconfig_text, encoding="utf-8")
    (board / "scripts/pack-opd2513-bootimg.py").write_text("", encoding="utf-8")
    (board / "scripts/build-opd2513-runtime.py").write_text("", encoding="utf-8")
    return board


def make_trust(hashes: list[str]) -> bytes:
    ordered = sorted(set(hashes))
    entries = b"".join(bytes.fromhex(h) + b"\x02\x00\x00\x00" for h in ordered)
    module = struct.pack("<I16sI", 2, bytes(16), len(ordered)) + entries
    return struct.pack("<II", 1, 8) + module


def make_fixture(root: Path, board_info) -> dict:
    root.mkdir(parents=True, exist_ok=True)
    out = root / "out"
    out.mkdir()
    (out / "profile").mkdir()
    shutil.copy2(ROOT / "profiles/y700-4k/board.toml", out / "profile/board.toml")
    shutil.copy2(ROOT / "profiles/y700-4k/iceland_macos_defconfig",
                 out / "profile/iceland_macos_defconfig")

    kernel = b"test-y700-kernel"
    (out / "kernel.macho").write_bytes(kernel)
    kernel_sha = sha(kernel)
    write_json(out / "kernel.json", {
        "format": "MH_FILESET",
        "page_size": 4096,
        "mapping_complete": True,
        "missing": {},
        "allow_missing": False,
        "native_original_branches": [],
    })

    turnip_cdhashes = ["11" * 20, "22" * 20]
    helper_cdhash = "44" * 20
    turnip_files = (
        "Contents/Info.plist",
        "Contents/MacOS/TurnipMetal",
        "Contents/Resources/compiler.identity",
        "Contents/Resources/libAdrenoCompiler.dylib",
        "Contents/_CodeSignature/CodeResources",
    )
    entries = []
    metadata_files = {}
    for rel in turnip_files:
        body = ("turnip-" + rel).encode()
        entries.append((mod["TURNIPMETAL_PREFIX"] + rel, 0o644, body))
        metadata_files[rel] = sha(body)

    helper_path = "Library/PrivilegedHelperTools/adreno-firmware"
    plist_path = "Library/LaunchDaemons/org.unixnu.adreno-firmware.plist"
    entries.append((helper_path, 0o755, b"test-helper"))
    entries.append((plist_path, 0o644, b"test-plist"))
    firmware_files = []
    for name in ("gen80200_gmu.bin", "gen80200_sqe.fw", "gen80200_aqe.fw",
                 "gen80200_zap.mbn"):
        body = ("firmware-" + name).encode()
        entries.append((f"Library/Firmware/Adreno840/{name}", 0o644, body))
        firmware_files.append({"name": name, "length": len(body), "sha256": sha(body)})
    for name in mod["REQUIRED_AUDIO_ENTRIES"]:
        entries.append((name, 0o644, ("audio-" + name).encode()))
    entries.append((mod["BOOTSHIM_ENTRY"], 0o755, b"test-bootshim"))
    entries.append(("apps/Test.app/Contents/Info.plist", 0o644, b"test-app"))

    addon = out / "opd2513-full-addon.bin"
    runtime["write_gpu_addon"](addon, entries)
    addon_sha = sha(addon.read_bytes())
    trust = out / "opd2513-owner-trust.bundle"
    trust.write_bytes(make_trust(turnip_cdhashes + [helper_cdhash]))
    trust_sha = sha(trust.read_bytes())
    write_json(out / "opd2513-turnipmetal.json", {
        "metadata": {"files": metadata_files},
        "cdhashes": turnip_cdhashes,
    })
    write_json(out / "opd2513-gpu-firmware.json", {
        "firmware_prefix": "Library/Firmware/Adreno840",
        "loader": {
            "addon_path": "/" + helper_path,
            "launchd_plist": "/" + plist_path,
            "cdhash": helper_cdhash,
        },
        "contract": {"files": firmware_files},
    })

    payload = b"test-payload"
    (out / "payload.img").write_bytes(payload)
    payload_sha = sha(payload)
    payload_json = {
        "kernel_sha256": kernel_sha,
        "payload_kernel_sha256": kernel_sha,
        "payload_bytes": len(payload),
        "payload_sha256": payload_sha,
        "gpu_addon_sha256": addon_sha,
        "trust_cache_sha256": trust_sha,
        "kernel_args": board_info.args_line,
        "hardware_tested": False,
    }
    write_json(out / "payload.json", payload_json)

    boot = b"test-boot"
    (out / "boot.img").write_bytes(boot)
    boot_sha = sha(boot)
    fd_sha = "ab" * 32
    write_json(out / "boot.json", {
        "image_bytes": len(boot),
        "image_sha256": boot_sha,
        "header_version": 4,
        "ramdisk_bytes": len(payload),
        "fd_sha256": fd_sha,
        "dtb_sha256": "cd" * 32,
        "hardware_tested": False,
    })

    embedded = b"test-embedded"
    (out / "boot-opd2513-embedded.img").write_bytes(embedded)
    embedded_sha = sha(embedded)
    embedded_size = len(boot) + 4096
    write_json(out / "boot-opd2513-embedded.json", {
        "bytes": len(embedded),
        "sha256": embedded_sha,
        "header_version": 4,
        "pagesize": 4096,
        "fat_bytes": len(payload),
        "payload_sha256": payload_sha,
        "fd_sha256": fd_sha,
        "image_size_field_after": embedded_size,
        "hardware_tested": False,
    })

    avb = b"test-avb"
    (out / "boot-macos-opd2513-local.img").write_bytes(avb)
    (out / "boot-macos-opd2513-local.img.sha256").write_text(
        f"{sha(avb)}  boot-macos-opd2513-local.img\n", encoding="utf-8")

    return {
        "out": out, "kernel_sha": kernel_sha, "addon": addon,
        "entries": entries, "metadata_files": metadata_files,
        "turnip_cdhashes": turnip_cdhashes, "helper_cdhash": helper_cdhash,
        "trust": trust, "avb": avb,
    }


def test_profile_contract(tmp: Path) -> None:
    board = make_board(tmp / "valid")
    info = mod["load_board"](board)
    assert len(info.args) == 63
    assert info.args.count("iceland-idle-hz=60") == 1
    assert info.args_line == " ".join(info.args)
    assert len(info.args_line.encode()) == 998
    for required in mod["Y700_REQUIRED_ARGS"]:
        assert required in info.args
    assert info.defconfig_name == "iceland_macos_defconfig"
    assert info.os_profile == "macos-27.3-26C5035r"
    assert info.os_version == "27.3"
    assert info.os_build == "26C5035r"
    assert info.runtime_target == "macos27"

    cases = [
        ("old C2", {"mutate_board": lambda t: t.replace(
            '  "window-auto=0",\n', '  "window-auto=0",\n  "iceland-gpu=11",\n')},
         "old C2 GPU arguments"),
        ("missing db", {"mutate_board": lambda t: t.replace('  "baldur-gpu-db=1",\n', "")},
         "baldur-gpu-db=1"),
        ("missing no-lc", {"mutate_board": lambda t: t.replace('  "no-lc=1",\n', "")},
         "no-lc=1"),
        ("gpu addon off", {"mutate_board": lambda t: t.replace(
            "gpu_addon = true", "gpu_addon = false")}, "gpu_addon must be true"),
        ("16K pages", {"mutate_defconfig": lambda t: t.replace(
            "CONFIG_XNU_ARM64_16K_PAGES=n", "CONFIG_XNU_ARM64_16K_PAGES=y")},
         "not the 4 KiB XNU route"),
        ("cs hash cache off", {"mutate_defconfig": lambda t: t.replace(
            "CONFIG_XNU_NATIVE_CS_HASH_CACHE=y", "CONFIG_XNU_NATIVE_CS_HASH_CACHE=n")},
         "CONFIG_XNU_NATIVE_CS_HASH_CACHE=y"),
        ("native adreno", {"mutate_defconfig": lambda t: t.replace(
            "CONFIG_XNU_NATIVE_ADRENO=n", "CONFIG_XNU_NATIVE_ADRENO=y")},
         "still enables the old NativeMetal KMD"),
        ("vm16k", {"mutate_defconfig": lambda t: t + "\n# ICELAND_VM16K=1\n"},
         "contains ICELAND_VM16K"),
        ("os profile shape", {"mutate_board": lambda t: t.replace(
            'os_profile = "macos-27.3-26C5035r"', 'os_profile = "macos-27.3"')},
         "board.os_profile must be"),
        ("runtime build mismatch", {"mutate_board": lambda t: t.replace(
            'target = "macos27"\nbuild = "26C5035r"',
            'target = "macos27"\nbuild = "26C9999x"', 1)},
         "payload.runtime.build must match"),
        ("too long", {"mutate_board": lambda t: t.replace(
            '  "window-auto=0",\n',
            '  "window-auto=0",\n  "' + "x" * 80 + '",\n')},
         "DarwinBoot allows 1000"),
    ]
    for index, (label, kwargs, needle) in enumerate(cases):
        invalid = make_board(tmp / f"invalid-{index}", **kwargs)
        expect_fail(lambda b=invalid: mod["load_board"](b), needle)
        del label


def test_paths(tmp: Path) -> None:
    mod["check_path"]("good", tmp / "good")
    expect_fail(lambda: mod["check_path"]("relative", Path("relative")), "absolute")
    expect_fail(lambda: mod["check_path"]("bad", tmp / "bad path"), "shell-unsafe")


def test_plan_and_env(tmp: Path) -> None:
    shim = tmp / "shim"
    shim.mkdir()
    cfg = SimpleNamespace(
        core=Path("/work/UniXNU"), board=Path("/work/board"),
        out_root=Path("/work/out"), target="DEBUG",
        uefi=Path("/work/uefi"), seed=Path("/work/seed"),
        unique_chip_id="25130001", base_addon=Path("/work/base.bin"),
        base_trust=Path("/work/base.bundle"), jobs=4,
        skip_ipsw_fetch=False, work=Path("/work/out/iceland/macos-27.3-26C5035r/iceland_macos"),
        packer_script=Path("/work/board/scripts/pack-opd2513-bootimg.py"),
        out=Path("/work/dist"), avb_wrapper=Path("/work/wrap.py"),
        bundle=Path("/work/TurnipMetal.bundle"),
        metadata=Path("/work/TurnipMetal.json"),
        gpu_fw_dir=Path("/work/gpu-fw"),
    )
    pre = mod["plan_pre_commands"](cfg)
    assert [c.label for c in pre] == ["ipsw fetch", "build payload firmware", "boot image"]
    build = next(c.argv for c in pre if c.label == "build payload firmware")
    assert "--gpu-addon" in build and "/work/base.bin" in build
    assert "--owner-trust-cache" in build and "/work/base.bundle" in build
    assert "--data-ramdisk" in build and "--unique-chip-id" in build
    assert "-j" in build and "4" in build
    assert any("ipsw" in part for part in pre[0].argv)
    image = mod["plan_image_commands"](cfg)
    assert [c.label for c in image] == ["embedded boot image", "AVB 96 MiB image"]
    assert "--output" in image[0].argv and str(cfg.out / "boot-opd2513-embedded.img") in image[0].argv
    assert str(cfg.out / "boot-macos-opd2513-local.img") in image[1].argv
    for command in pre + image:
        assert not any("adb" in part.lower() or "fastboot" in part.lower()
                       for part in command.argv)

    skipped = SimpleNamespace(**vars(cfg))
    skipped.skip_ipsw_fetch = True
    assert [c.label for c in mod["plan_pre_commands"](skipped)] == [
        "build payload firmware", "boot image"]

    env = mod["build_env"](cfg, shim)
    assert env["UNIXNU_DEVICE"] == "/work/board"
    assert env["UNIXNU_UEFI"] == "/work/uefi"
    assert env["OPD_TURNIPMETAL_BUNDLE"] == "/work/TurnipMetal.bundle"
    assert env["OPD_TURNIPMETAL_METADATA"] == "/work/TurnipMetal.json"
    assert env["OPD_GPU_FIRMWARE_DIR"] == "/work/gpu-fw"
    assert env["ZERO_AR_DATE"] == "1"
    assert env["PATH"].split(os.pathsep)[0] == str(shim)
    assert env["XNU_EXTRA_LD_ARCHIVES"].startswith("-Wl,-force_load,")
    assert "libTurnipMetal-y700-core.a" in env["XNU_EXTRA_LD_ARCHIVES"]
    assert "libY700A840Compat.a" in env["XNU_EXTRA_LD_ARCHIVES"]


def test_verify(tmp: Path) -> None:
    board = make_board(tmp / "verify-board")
    info = mod["load_board"](board)
    fixture = make_fixture(tmp / "verify", info)
    out = fixture["out"]
    verified = mod["verify_output"](out, info, runtime, fixture["kernel_sha"],
                                    avb_bytes=len(fixture["avb"]))
    assert verified["kernel"]["sha256"] == fixture["kernel_sha"]
    assert verified["payload"]["kernel_sha256"] == fixture["kernel_sha"]
    assert verified["boot_image"]["header_version"] == 4
    assert verified["embedded_boot"]["pagesize"] == 4096
    assert verified["gpu_addon"]["native_metal_entries"] == 0
    assert verified["gpu_addon"]["entries"] == len(fixture["entries"])
    assert verified["gpu_addon"]["trust_cache"]["modules"] == 1
    assert verified["gpu_addon"]["trust_cache"]["cdhashes"] == 3
    assert verified["avb96"]["bytes"] == len(fixture["avb"])

    payload_path = out / "payload.json"
    payload = json.loads(payload_path.read_text())
    payload["kernel_sha256"] = "00" * 32
    write_json(payload_path, payload)
    expect_fail(lambda: mod["verify_output"](out, info, runtime, fixture["kernel_sha"],
                                             avb_bytes=len(fixture["avb"])),
                "kernel_sha256 does not match")

    fresh = make_fixture(tmp / "verify-boot", info)
    boot_path = fresh["out"] / "boot.json"
    boot = json.loads(boot_path.read_text())
    boot["header_version"] = 3
    write_json(boot_path, boot)
    expect_fail(lambda: mod["verify_output"](fresh["out"], info, runtime,
                                             fresh["kernel_sha"],
                                             avb_bytes=len(fresh["avb"])),
                "not an Android boot header v4 image")

    fresh = make_fixture(tmp / "verify-args", info)
    p = fresh["out"] / "payload.json"
    data = json.loads(p.read_text())
    data["kernel_args"] = " ".join(data["kernel_args"].split()[:-1])
    write_json(p, data)
    expect_fail(lambda: mod["verify_output"](fresh["out"], info, runtime,
                                             fresh["kernel_sha"],
                                             avb_bytes=len(fresh["avb"])),
                "differs from the materialized board profile")

    fresh = make_fixture(tmp / "verify-limit", info)
    p = fresh["out"] / "boot-opd2513-embedded.json"
    data = json.loads(p.read_text())
    data["image_size_field_after"] = 224 * 1024 * 1024
    write_json(p, data)
    expect_fail(lambda: mod["verify_output"](fresh["out"], info, runtime,
                                             fresh["kernel_sha"],
                                             avb_bytes=len(fresh["avb"])),
                "224 MiB trailer limit")

    fresh = make_fixture(tmp / "verify-avb", info)
    (fresh["out"] / "boot-macos-opd2513-local.img.sha256").write_text(
        "00" * 32 + "  boot-macos-opd2513-local.img\n", encoding="utf-8")
    expect_fail(lambda: mod["verify_output"](fresh["out"], info, runtime,
                                             fresh["kernel_sha"],
                                             avb_bytes=len(fresh["avb"])),
                "AVB SHA-256 file does not match")

    # Addon/trust checks: add a NativeMetal entry, drop audio, corrupt a
    # firmware hash, drop a required CDHash, and break the trust format.
    fresh = make_fixture(tmp / "verify-addon", info)
    entries = runtime["read_gpu_addon"](fresh["addon"])
    entries.append(("GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist", 0o644, b"x"))
    runtime["write_gpu_addon"](fresh["addon"], entries)
    expect_fail(lambda: mod["_verify_addon_and_trust"](fresh["out"], runtime),
                "NativeMetal entries")

    fresh = make_fixture(tmp / "verify-audio", info)
    entries = runtime["read_gpu_addon"](fresh["addon"])
    entries = [entry for entry in entries
               if "ShengAudio.driver/Contents/MacOS/ShengAudio" not in entry[0]]
    runtime["write_gpu_addon"](fresh["addon"], entries)
    expect_fail(lambda: mod["_verify_addon_and_trust"](fresh["out"], runtime),
                "missing required entries")

    fresh = make_fixture(tmp / "verify-firmware", info)
    entries = runtime["read_gpu_addon"](fresh["addon"])
    changed = []
    for name, mode, body in entries:
        if name.endswith("gen80200_gmu.bin"):
            body = body + b"corrupt"
        changed.append((name, mode, body))
    runtime["write_gpu_addon"](fresh["addon"], changed)
    expect_fail(lambda: mod["_verify_addon_and_trust"](fresh["out"], runtime),
                "GPU firmware addon entry content mismatch")

    fresh = make_fixture(tmp / "verify-trust", info)
    fresh["trust"].write_bytes(make_trust(fresh["turnip_cdhashes"]))
    expect_fail(lambda: mod["_verify_addon_and_trust"](fresh["out"], runtime),
                "lacks required CDHash")

    fresh = make_fixture(tmp / "verify-trust-format", info)
    fresh["trust"].write_bytes(b"not a trust cache")
    expect_fail(lambda: mod["_verify_addon_and_trust"](fresh["out"], runtime),
                "loader-compatible format")


def test_summary_and_checksums(tmp: Path) -> None:
    board = make_board(tmp / "summary-board")
    info = mod["load_board"](board)
    fixture = make_fixture(tmp / "summary", info)
    verified = mod["verify_output"](fixture["out"], info, runtime,
                                    fixture["kernel_sha"],
                                    avb_bytes=len(fixture["avb"]))
    base_addon = tmp / "base.bin"
    base_trust = tmp / "base.bundle"
    base_addon.write_bytes(b"base-addon")
    base_trust.write_bytes(b"base-trust")
    uefi_repo, uefi_commit = make_git_repo(tmp / "summary-uefi")
    cfg = SimpleNamespace(
        core=Path("/work/UniXNU"), board=board, out_root=Path("/work/out"),
        target="DEBUG", uefi=uefi_repo, seed=Path("/work/seed"),
        base_addon=base_addon, base_trust=base_trust,
        bundle=Path("/work/TurnipMetal.bundle"),
        metadata=Path("/work/TurnipMetal.json"),
        gpu_fw_dir=Path("/work/gpu-fw"), avb_wrapper=Path("/work/wrap.py"),
        out=fixture["out"], unique_chip_id="25130001", jobs=None,
        skip_ipsw_fetch=False, board_info=info,
    )
    summary = mod["build_summary"](cfg, verified)
    assert summary["host_only"] is True
    assert summary["hardware_tested"] is False
    assert summary["safety"]["device_touched"] is False
    assert summary["safety"]["adb_used"] is False
    assert summary["safety"]["fastboot_used"] is False
    assert summary["safety"]["device_rebooted"] is False
    assert summary["inputs"]["base_addon_sha256"] == sha(b"base-addon")
    assert summary["inputs"]["os_profile"] == "macos-27.3-26C5035r"
    assert summary["inputs"]["os_version"] == "27.3"
    assert summary["inputs"]["os_build"] == "26C5035r"
    assert summary["inputs"]["runtime_target"] == "macos27"
    assert summary["inputs"]["uefi_commit"] == uefi_commit
    assert summary["inputs"]["uefi_dirty"] is False
    assert summary["outputs"]["gpu_addon"]["native_metal_entries"] == 0
    assert summary["profile"]["gpu_addon"] is True
    normalized = summary["normalized"]
    assert normalized["target"] == "DEBUG"
    assert normalized["os_build"] == "26C5035r"
    assert normalized["kernel_sha256"] == fixture["kernel_sha"]
    assert normalized["base_addon_sha256"] == sha(b"base-addon")
    assert normalized["uefi_commit"] == uefi_commit
    assert normalized["hardware_tested"] is False
    assert not any(isinstance(v, str) and v.startswith("/")
                   for v in normalized.values())

    (uefi_repo / "README").write_text("dirty uefi checkout\n", encoding="utf-8")
    dirty_summary = mod["build_summary"](cfg, verified)
    assert dirty_summary["inputs"]["uefi_commit"] == uefi_commit
    assert dirty_summary["inputs"]["uefi_dirty"] is True
    assert dirty_summary["normalized"]["uefi_dirty"] is True

    out = tmp / "checksums"
    out.mkdir()
    (out / "a.txt").write_bytes(b"aaaaaaaa")
    (out / "summary.json").write_text("{}\n", encoding="utf-8")
    mod["write_checksums"](out)
    sums = (out / "SHA256SUMS").read_text(encoding="utf-8").splitlines()
    names = sorted(line.split("  ", 1)[1] for line in sums)
    assert names == ["a.txt", "summary.json"]
    assert all(line.split("  ", 1)[0] == sha((out / line.split("  ", 1)[1]).read_bytes())
               for line in sums)


def test_cli_dry_run(tmp: Path) -> None:
    core = tmp / "core"
    (core / "out").mkdir(parents=True)
    (core / "unixnu").write_text("#!/bin/sh\n", encoding="utf-8")
    board = make_board(tmp / "cli-board")
    info = mod["load_board"](board)
    work = mod["output_work"](core / "out", info)
    (work / "kernel").mkdir(parents=True)
    (work / "kernel/kernel.macho").write_bytes(b"fake-kernel")
    write_json(work / "kernel/kernel.json", {
        "format": "MH_FILESET", "page_size": 4096,
        "mapping_complete": True, "missing": {}, "allow_missing": False,
        "native_original_branches": [],
    })
    uefi = tmp / "uefi"
    uefi.mkdir()
    seed = tmp / "seed"
    seed.write_bytes(b"seed")
    runtime_base = tmp / "runtime-base"
    runtime_base.mkdir()
    (runtime_base / "base-gpu-addon.bin").write_bytes(b"addon")
    (runtime_base / "base-owner-trust.bundle").write_bytes(b"trust")
    bundle = tmp / "TurnipMetal.bundle"
    bundle.mkdir()
    metadata = tmp / "TurnipMetal.json"
    metadata.write_text("{}\n", encoding="utf-8")
    gpu_fw = tmp / "gpu-fw"
    gpu_fw.mkdir()
    avb_wrapper = tmp / "wrap-opd2513-avb96.py"
    avb_wrapper.write_text("#!/usr/bin/env python3\n", encoding="utf-8")
    out = tmp / "dist-r43"
    command = [
        sys.executable, str(WRAPPER),
        "--core-dir", str(core), "--board-dir", str(board),
        "--out-root", str(core / "out"), "--target", "DEBUG",
        "--uefi", str(uefi), "--seed", str(seed),
        "--runtime-base", str(runtime_base),
        "--turnipmetal-bundle", str(bundle),
        "--turnipmetal-metadata", str(metadata),
        "--gpu-firmware-dir", str(gpu_fw),
        "--avb-wrapper", str(avb_wrapper),
        "--out", str(out), "--skip-ipsw-fetch", "--dry-run",
    ]
    completed = subprocess.run(command, text=True, capture_output=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert "Host-only dry run; no command will be executed." in completed.stdout
    assert "target OS: macos-27.3-26C5035r (runtime target macos27)" in completed.stdout
    assert "[build payload firmware]" in completed.stdout
    assert "[boot image]" in completed.stdout
    assert "[embedded boot image]" in completed.stdout
    assert "[AVB 96 MiB image]" in completed.stdout
    assert "ipsw fetch" not in completed.stdout
    assert "adb" not in completed.stdout.lower()
    assert "fastboot" not in completed.stdout.lower()
    assert not out.exists()

    missing_base_command = list(command)
    base_flag = missing_base_command.index("--runtime-base")
    del missing_base_command[base_flag:base_flag + 2]
    missing_base_out = tmp / "dist-r43-missing-base"
    out_flag = missing_base_command.index("--out")
    missing_base_command[out_flag + 1] = str(missing_base_out)
    completed = subprocess.run(
        missing_base_command, text=True, capture_output=True, check=False)
    assert completed.returncode != 0
    assert "require_adreno_abi" in completed.stderr
    assert not missing_base_out.exists()


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="y700-full-image-test-", dir="/tmp") as raw:
        tmp = Path(raw)
        test_profile_contract(tmp)
        test_paths(tmp)
        test_plan_and_env(tmp)
        test_verify(tmp)
        test_summary_and_checksums(tmp)
        test_cli_dry_run(tmp)
    print("Y700 full-image wrapper contract passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
