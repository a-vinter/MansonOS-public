#!/usr/bin/env python3
"""Fetch and verify pinned, source-visible MansonOS build dependencies."""

from __future__ import annotations

import hashlib
import pathlib
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[1]
THIRD = ROOT / "third_party"
LIMINE_VERSION = "v12.7.0"
LIMINE_SHA256 = "dda92cf2506712823c065e3afea592a5880408dd49a240c6811c36497e365769"
REPOS = {
    "limine-protocol": (
        "https://github.com/Limine-Bootloader/limine-protocol.git",
        "93b5284ee279c817f3ad7a640472a38485c113c3",
    ),
    "freestanding-c-hdrs": (
        "https://github.com/osdev0/freestanding-c-hdrs.git",
        "38fed4e1e3365733ddbfa03b0a28936243ad31e9",
    ),
    "font8x8": (
        "https://github.com/dhepper/font8x8.git",
        "8e279d2d864e79128e96188a6b9526cfa3fbfef9",
    ),
}


def run(*args: str, cwd: pathlib.Path | None = None) -> None:
    subprocess.run(args, cwd=cwd, check=True)


def clone_pinned(name: str, url: str, revision: str) -> None:
    target = THIRD / name
    if not (target / ".git").is_dir():
        if target.exists():
            shutil.rmtree(target)
        run("git", "clone", "--filter=blob:none", url, str(target))
    run("git", "fetch", "--depth=1", "origin", revision, cwd=target)
    run("git", "checkout", "--detach", revision, cwd=target)
    actual = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=target, text=True).strip()
    if actual != revision:
        raise RuntimeError(f"{name}: expected {revision}, got {actual}")


def fetch_limine() -> None:
    target = THIRD / "limine"
    stamp = target / f".manson-{LIMINE_VERSION}"
    if stamp.exists():
        return
    url = f"https://github.com/Limine-Bootloader/Limine/releases/download/{LIMINE_VERSION}/limine-binary.tar.gz"
    with tempfile.TemporaryDirectory() as tmp:
        archive = pathlib.Path(tmp) / "limine.tar.gz"
        urllib.request.urlretrieve(url, archive)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        if LIMINE_SHA256 and digest != LIMINE_SHA256:
            raise RuntimeError(f"Limine archive digest mismatch: {digest}")
        if target.exists():
            shutil.rmtree(target)
        with tarfile.open(archive) as tar:
            tar.extractall(THIRD, filter="data")
        extracted = THIRD / "limine-binary"
        extracted.rename(target)
        stamp.write_text(digest + "\n", encoding="ascii")


def main() -> None:
    THIRD.mkdir(exist_ok=True)
    for name, (url, revision) in REPOS.items():
        clone_pinned(name, url, revision)
    fetch_limine()
    (THIRD / ".deps-ready").write_text("pinned dependencies ready\n", encoding="ascii")


if __name__ == "__main__":
    main()
