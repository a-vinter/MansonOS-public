#!/usr/bin/env python3
"""Boot MansonOS, request all benchmarks, and print parseable results."""

from __future__ import annotations

import argparse
import os
import pathlib
import re
import select
import socket
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]


def hmp_connect(path: pathlib.Path, proc: subprocess.Popen[bytes],
                timeout: float = 5.0) -> socket.socket:
    deadline = time.monotonic() + timeout
    last_error: OSError | None = None
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"QEMU exited before HMP became ready: {proc.returncode}")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(str(path))
            sock.settimeout(1.0)
            return sock
        except OSError as exc:
            last_error = exc
            sock.close()
            time.sleep(0.02)
    raise RuntimeError(f"HMP socket did not become ready: {last_error}")


def hmp_command(sock: socket.socket, command: str) -> None:
    sock.sendall((command + "\n").encode())


def hmp_send_keys(sock: socket.socket, keys: tuple[str, ...]) -> None:
    for key in keys:
        hmp_command(sock, f"sendkey {key} 20")
        time.sleep(0.04)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--profile", default="release")
    parser.add_argument("--accel", default=os.environ.get("ACCEL", "auto"))
    parser.add_argument("--timeout", type=float, default=240)
    args = parser.parse_args()
    hmp_path = ROOT / "build" / args.profile / "bench-hmp.sock"
    hmp_path.unlink(missing_ok=True)
    cmd = [sys.executable, str(ROOT / "tools/qemu.py"), "--profile", args.profile,
           "--accel", args.accel, "--headless", "--hmp-socket", str(hmp_path)]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    assert proc.stdin and proc.stdout
    hmp = hmp_connect(hmp_path, proc)
    buf = bytearray(); shell_exit_sent = bench_sent = shutdown_sent = False
    deadline = time.monotonic() + args.timeout
    while proc.poll() is None and time.monotonic() < deadline:
        ready, _, _ = select.select([proc.stdout], [], [], 0.2)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 8192)
            if not chunk: break
            buf.extend(chunk)
        text = buf.decode("utf-8", errors="replace")
        if (not shell_exit_sent and "MANSON userspace shell\r\n" in text and
                "manson$ " in text):
            hmp_send_keys(hmp, ("e", "x", "i", "t", "ret"))
            shell_exit_sent = True
        userspace_done = re.search(r"pid=1 exited status=0 cpu=\d+\r\n", text) is not None
        if not bench_sent and "TEST RESULT PASS" in text and userspace_done:
            proc.stdin.write(b"bench\n"); proc.stdin.flush(); bench_sent = True
        if bench_sent and not shutdown_sent and "BENCH ctxswitch" in text:
            proc.stdin.write(b"stats\nshutdown\n"); proc.stdin.flush(); shutdown_sent = True
    if proc.poll() is None: proc.kill()
    proc.wait()
    if proc.stdout:
        buf.extend(proc.stdout.read())
    hmp.close()
    hmp_path.unlink(missing_ok=True)
    text = buf.decode("utf-8", errors="replace").replace("\r", "")
    (ROOT / "build" / args.profile / "bench-serial.log").write_text(text, encoding="utf-8")
    lines = re.findall(r"^BENCH .+$", text, flags=re.MULTILINE)
    for line in lines: print(line)
    if proc.returncode != 33 or len(lines) < 9:
        print(f"benchmark run failed: exit={proc.returncode} results={len(lines)}", file=sys.stderr)
        print(text[-6000:], file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
