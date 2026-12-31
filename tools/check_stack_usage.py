#!/usr/bin/env python3
"""Enforce a conservative static frame budget for kernel C code.

Clang's -fstack-usage emits one .su record per compiled function.  Dynamic
MansonOS threads currently have a one-page (4 KiB) kernel stack, so large
single frames are forbidden by default.  A small allowlist covers code that is
intentionally confined to the BSP bootstrap stack; keeping that list explicit
makes any future stack growth a reviewed change instead of a silent accident.

This checks per-function static frame size, not whole-call-chain consumption.
The limit therefore leaves substantial headroom for nested calls, interrupt
entry, and scheduler/syscall frames.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import sys


# These functions execute only on the BSP bootstrap stack in the current boot
# and monitor paths.  They may exceed the dynamic-thread frame budget, but are
# still capped to catch accidental giant local allocations.
BOOTSTRAP_ONLY = {
    ("kernel/bench/bench.c", "ring_local_once"),
    ("kernel/memory/pmm.c", "pmm_selftest"),
    ("tests/selftest.c", "scheduler_capacity_test"),
    ("tests/selftest.c", "selftest_run"),
}
BOOTSTRAP_FRAME_LIMIT = 32 * 1024


def parse_record(line: str) -> tuple[str, int, str, int, str] | None:
    parts = line.rstrip("\n").rsplit("\t", 2)
    if len(parts) != 3:
        return None
    location, size_text, kind = parts
    try:
        size = int(size_text)
    except ValueError:
        return None
    try:
        source, line_text, function = location.rsplit(":", 2)
        line_no = int(line_text)
    except (ValueError, TypeError):
        return None
    return source, line_no, function, size, kind


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--limit", type=int, required=True)
    args = parser.parse_args()

    if args.limit <= 0:
        parser.error("--limit must be positive")

    files = sorted(args.root.rglob("*.su"))
    if not files:
        print(f"STACK-CHECK FAIL: no .su files under {args.root}", file=sys.stderr)
        return 1

    violations: list[str] = []
    checked = 0
    largest_dynamic = (0, "")
    largest_bootstrap = (0, "")

    for usage_file in files:
        for raw in usage_file.read_text(encoding="utf-8", errors="replace").splitlines():
            record = parse_record(raw)
            if record is None:
                violations.append(f"malformed stack-usage record: {usage_file}: {raw!r}")
                continue
            source, line_no, function, size, kind = record
            checked += 1
            label = f"{source}:{line_no}:{function}"

            if kind != "static":
                violations.append(f"{label}: unsupported stack usage kind={kind} bytes={size}")
                continue

            if (source, function) in BOOTSTRAP_ONLY:
                if size > largest_bootstrap[0]:
                    largest_bootstrap = (size, label)
                if size > BOOTSTRAP_FRAME_LIMIT:
                    violations.append(
                        f"{label}: bootstrap frame {size} > {BOOTSTRAP_FRAME_LIMIT} bytes"
                    )
                continue

            if size > largest_dynamic[0]:
                largest_dynamic = (size, label)
            if size > args.limit:
                violations.append(f"{label}: frame {size} > {args.limit} bytes")

    if violations:
        print("STACK-CHECK FAIL", file=sys.stderr)
        for violation in violations:
            print(f"  {violation}", file=sys.stderr)
        return 1

    print(
        "STACK-CHECK PASS "
        f"functions={checked} limit={args.limit} "
        f"largest_dynamic={largest_dynamic[0]}:{largest_dynamic[1]} "
        f"largest_bootstrap={largest_bootstrap[0]}:{largest_bootstrap[1]}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
