#!/usr/bin/env python3
"""Create a deterministic SVR4 newc initramfs from path=source arguments."""

from __future__ import annotations

import argparse
import pathlib
import stat


def pad4(data: bytearray) -> None:
    data.extend(b"\0" * ((-len(data)) & 3))


def clean_name(name: str) -> str:
    path = pathlib.PurePosixPath(name)
    if path.is_absolute() or not path.parts:
        raise ValueError(f"invalid initramfs path: {name!r}")
    if any(part in ("", ".", "..") for part in path.parts):
        raise ValueError(f"invalid initramfs path: {name!r}")
    return str(path)


def emit_entry(out: bytearray, ino: int, name: str, payload: bytes, mode: int) -> None:
    encoded = name.encode("utf-8") + b"\0"
    fields = (
        ino,
        mode,
        0, 0, 1, 0,
        len(payload),
        0, 0, 0, 0,
        len(encoded),
        0,
    )
    header = "070701" + "".join(f"{value:08x}" for value in fields)
    if len(header) != 110:
        raise AssertionError("newc header size mismatch")
    out.extend(header.encode("ascii"))
    out.extend(encoded)
    pad4(out)
    out.extend(payload)
    pad4(out)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=pathlib.Path)
    parser.add_argument("entries", nargs="+", metavar="PATH=SOURCE")
    args = parser.parse_args()

    entries: list[tuple[str, pathlib.Path]] = []
    seen: set[str] = set()
    for item in args.entries:
        if "=" not in item:
            parser.error(f"entry must be PATH=SOURCE: {item}")
        name, source = item.split("=", 1)
        try:
            name = clean_name(name)
        except ValueError as exc:
            parser.error(str(exc))
        if name in seen:
            parser.error(f"duplicate initramfs path: {name}")
        seen.add(name)
        entries.append((name, pathlib.Path(source)))

    image = bytearray()
    for ino, (name, source) in enumerate(entries, start=1):
        payload = source.read_bytes()
        emit_entry(image, ino, name, payload, stat.S_IFREG | 0o755)
    emit_entry(image, len(entries) + 1, "TRAILER!!!", b"", 0)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(image)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
