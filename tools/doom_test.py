#!/usr/bin/env python3
"""Run the opt-in real Doom/WAD acceptance under QEMU."""

from __future__ import annotations

import argparse
import os
import pathlib
import re
import select
import subprocess
import sys
import time

from test import (QEMU_TEST_SUMMARY, doom_frame_errors, hmp_command,
                  hmp_connect, hmp_send_keys, prepare_ahci_test_disk,
                  prepare_test_disk_at)

ROOT = pathlib.Path(__file__).resolve().parents[1]
WAD_OK = "USERSPACE DOOM wad=/disk/DOOM1.WAD opened=ok"
DISPLAY_OK = "USERSPACE DOOM display=320x200 input=owned"
CONTROLS_OK = (
    "USERSPACE DOOM controls=wasd+mouse lmb=fire rmb=forward mmb=use novert=1")
ENGINE_OK = "USERSPACE DOOM engine=running"
INPUT_OK = re.compile(
    r"USERSPACE DOOM input=consumed code=(\d+) state=(\d+) key=(\d+)")
MOUSE_MOTION_OK = re.compile(
    r"USERSPACE DOOM mouse=motion dx=(-?\d+) dy=(-?\d+)")
MOUSE_BUTTON_OK = re.compile(
    r"USERSPACE DOOM mouse=button code=(\d+) state=(\d+) buttons=(\d+)")
PERF = re.compile(r"DOOM-PERF frames=(\d+) elapsed_ns=(\d+) fps=(\d+)")


def positive_perfs(text: str) -> list[re.Match[str]]:
    return [match for match in PERF.finditer(text)
            if all(int(value) > 0 for value in match.groups())]


def positive_perf(text: str) -> re.Match[str] | None:
    matches = positive_perfs(text)
    return matches[0] if matches else None


def run(profile: str, accel: str, timeout: float,
        wad: pathlib.Path) -> tuple[int, str, pathlib.Path]:
    build = ROOT / "build" / profile
    disk = build / "doom-test-disk.raw"
    prepare_test_disk_at(disk, wad)
    ahci_disk = prepare_ahci_test_disk(profile)
    hmp_path = build / "doom-test-hmp.sock"
    screenshot = build / "doom-frame.ppm"
    hmp_path.unlink(missing_ok=True)
    screenshot.unlink(missing_ok=True)

    env = os.environ.copy()
    env["MANSON_QEMU_DISK"] = str(disk)
    env["MANSON_QEMU_AHCI_DISK"] = str(ahci_disk)
    cmd = [sys.executable, str(ROOT / "tools/qemu.py"), "--profile", profile,
           "--accel", accel, "--headless", "--hmp-socket", str(hmp_path)]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, env=env)
    assert proc.stdin and proc.stdout
    hmp = hmp_connect(hmp_path, proc)
    output = bytearray()
    launched = input_sent = screenshot_taken = quit_sent = False
    deadline = time.monotonic() + timeout

    while proc.poll() is None and time.monotonic() < deadline:
        ready, _, _ = select.select([proc.stdout], [], [], 0.2)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                break
            output.extend(chunk)
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
        text = output.decode("utf-8", errors="replace")
        if (not launched and QEMU_TEST_SUMMARY in text and
                "MANSON userspace shell" in text and "manson$ " in text):
            proc.stdin.write(b"doom\n")
            proc.stdin.flush()
            launched = True
        if launched and not input_sent and ENGINE_OK in text:
            hmp_send_keys(hmp, ("w",))
            hmp_command(hmp, "mouse_move 24 -12")
            time.sleep(0.04)
            hmp_command(hmp, "mouse_button 1")
            time.sleep(0.04)
            hmp_command(hmp, "mouse_button 0")
            input_sent = True
        perf_samples = positive_perfs(text)
        if (input_sent and not screenshot_taken and INPUT_OK.search(text) and
                MOUSE_MOTION_OK.search(text) and MOUSE_BUTTON_OK.search(text) and
                len(perf_samples) >= 2):
            hmp_command(hmp, f"screendump {screenshot}")
            screenshot_taken = True
            time.sleep(0.2)
        if screenshot_taken and screenshot.exists() and not quit_sent:
            hmp_command(hmp, "quit")
            quit_sent = True

    timed_out = proc.poll() is None
    if timed_out:
        proc.kill()
    proc.wait()
    while True:
        chunk = proc.stdout.read(4096)
        if not chunk:
            break
        output.extend(chunk)
    hmp.close()
    hmp_path.unlink(missing_ok=True)
    if timed_out:
        output.extend(b"\nDOOM RUNNER TIMEOUT\n")
    return proc.returncode, output.decode("utf-8", errors="replace").replace(
        "\r", ""), screenshot


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--profile", default="release")
    parser.add_argument("--accel", default=os.environ.get("ACCEL", "kvm"))
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--wad", default=os.environ.get("DOOM_WAD"))
    args = parser.parse_args()
    if not args.wad:
        raise SystemExit("DOOM_WAD or --wad is required and is never committed")
    wad = pathlib.Path(args.wad).expanduser().resolve()
    if not wad.is_file():
        raise SystemExit(f"DOOM WAD not found: {wad}")

    code, text, screenshot = run(args.profile, args.accel, args.timeout, wad)
    log = ROOT / "build" / args.profile / "doom-test-serial.log"
    log.write_text(text, encoding="utf-8")
    errors: list[str] = []
    for marker in (QEMU_TEST_SUMMARY, WAD_OK, DISPLAY_OK, CONTROLS_OK, ENGINE_OK):
        if marker not in text:
            errors.append(f"missing witness: {marker}")
    match = INPUT_OK.search(text)
    # QEMU sendkey 'w' is HID usage 0x1a; the platform must translate it to
    # Doom's KEY_UPARROW (0xad), proving the WASD compatibility mapping.
    if (not match or int(match.group(1)) != 0x1a or
            int(match.group(2)) not in (0, 1, 2) or
            int(match.group(3)) != 0xad):
        errors.append("native WASD keyboard consumption")
    motion = MOUSE_MOTION_OK.search(text)
    if not motion or not (int(motion.group(1)) or int(motion.group(2))):
        errors.append("native relative mouse motion consumption")
    button = MOUSE_BUTTON_OK.search(text)
    if (not button or int(button.group(1)) != 1 or
            int(button.group(2)) != 1 or not (int(button.group(3)) & 1)):
        errors.append("native mouse button consumption")
    perf = positive_perf(text)
    if not perf:
        errors.append("positive uncapped render performance witness")
    errors.extend(doom_frame_errors(screenshot))
    if code != 0:
        errors.append(f"QEMU exit status {code}")
    if errors:
        print("DOOM INTEGRATION FAIL: " + "; ".join(errors), file=sys.stderr)
        return 1
    print("DOOM INTEGRATION PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
