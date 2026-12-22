#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Resolve one revision for both the ABI check and the userland build."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
PIN = tomllib.loads((ROOT / "pins/nativemetal.lock.toml").read_text())


def git(src, *args):
    return subprocess.check_output(["git", "-C", src, *args], text=True).strip()


def resolve(local, dev):
    commit = PIN["commit"]
    if not all(re.fullmatch("[0-9a-f]{40}", PIN[key]) for key in ("commit", "tree")):
        raise ValueError("invalid lock file")
    if local:
        src = local.resolve()
    else:
        if dev:
            raise ValueError("--dev requires --source")
        cache = ROOT / "build/native-metal"
        src = cache / commit
        if not src.exists():
            cache.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(dir=cache) as tmp:
                checkout = Path(tmp) / "source"
                subprocess.run(["git", "init", "-q", checkout], check=True)
                git(checkout, "fetch", "--depth=1", "--no-tags", PIN["url"], commit)
                git(checkout, "checkout", "--detach", commit)
                checkout.rename(src)
    if Path(git(src, "rev-parse", "--show-toplevel")).resolve() != src:
        raise ValueError("expected a userland checkout root")
    actual = git(src, "rev-parse", "HEAD", "HEAD^{tree}").splitlines()
    if not dev and actual != [commit, PIN["tree"]]:
        raise ValueError("NativeMetal commit/tree mismatch")
    if git(src, "status", "--porcelain", "--untracked-files=all"):
        raise ValueError("dirty NativeMetal checkout")
    print("DEV" if dev else "PINNED", *actual, flush=True)
    return src


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--source", type=Path, help="local clean checkout")
    cli.add_argument("--dev", action="store_true", help="explicitly test a different committed revision")
    cli.add_argument("--build", action="store_true")
    args = cli.parse_args()
    src = resolve(args.source, args.dev)
    required = [ROOT / "tools/native-bundle/build-native-bundle.sh",
                src / "tools/build-bundle"]
    if any(not f.is_file() for f in required) or any(not f.stat().st_mode & 0o111 for f in required):
        raise ValueError("missing executable")
    board = ROOT / "drivers/soc/gpu/Sm8750Gpu/board/Sm8750Gpu.cpp"
    if board.read_text().count("backendProperty(") < 4:
        raise ValueError("backend switch missing")
    if "arm64e-apple-macos27.0" not in Path(__file__).with_name("README.md").read_text():
        raise ValueError("missing target documentation")
    subprocess.run([src / "tools/build-bundle", "--check"], check=True)
    subprocess.run([sys.executable, "-B", ROOT / "tools/tests/gpu_abi_header_test.py",
                    src, str(PIN["abi"])], check=True)
    print("TEST NATIVE_BUNDLE_PREFLIGHT: PASS", flush=True)
    if args.build:
        subprocess.run([src / "tools/build-bundle"], check=True)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        sys.exit(f"FAIL: {exc}")
