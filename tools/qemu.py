#!/usr/bin/env python3
"""Build a single-source-of-truth QEMU command for MansonOS."""

from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]


def ovmf_path() -> pathlib.Path:
    candidates = [
        pathlib.Path("/usr/share/OVMF/OVMF_CODE_4M.fd"),
        pathlib.Path("/usr/share/edk2/x64/OVMF_CODE.4m.fd"),
        pathlib.Path("/usr/share/OVMF/OVMF_CODE.fd"),
        pathlib.Path("/usr/share/edk2/x64/OVMF_CODE.4m.fd"),
        pathlib.Path("/usr/share/edk2/x64/OVMF_CODE.fd"),
    ]
    for path in candidates:
        if path.exists():
            return path
    raise SystemExit("OVMF firmware not found; install the ovmf package")


def command(profile: str, accel: str, headless: bool, debug: bool,
            hmp_stdio: bool = False, hmp_socket: str | None = None,
            snapshot_disk: bool = False) -> list[str]:
    qemu = shutil.which("qemu-system-x86_64")
    if not qemu:
        raise SystemExit("qemu-system-x86_64 not found")
    kvm = os.access("/dev/kvm", os.R_OK | os.W_OK)
    if profile == "native-bench" and (accel == "tcg" or not kvm):
        raise SystemExit("native-bench is KVM/host-only, but usable /dev/kvm is unavailable")
    if accel == "auto":
        accel = "kvm" if kvm else "tcg"
    if profile == "native-bench" and accel != "kvm":
        raise SystemExit("native-bench must run with KVM and -cpu host")
    if accel == "kvm" and not kvm:
        raise SystemExit("KVM requested, but /dev/kvm is not usable")
    print(f"MansonOS QEMU accelerator: {accel}", file=sys.stderr, flush=True)
    image = ROOT / "build" / profile / "mansonos.iso"
    memory = os.environ.get("MANSON_QEMU_MEMORY", "2G")
    cpu_text = os.environ.get("MANSON_QEMU_CPUS", "8")
    try:
        cpus = int(cpu_text, 10)
    except ValueError:
        raise SystemExit(f"invalid MANSON_QEMU_CPUS={cpu_text!r}; expected integer 1..64")
    if cpus < 1 or cpus > 64:
        raise SystemExit(f"invalid MANSON_QEMU_CPUS={cpus}; expected 1..64")

    disk_override = os.environ.get("MANSON_QEMU_DISK")
    disk = (pathlib.Path(disk_override) if disk_override
            else ROOT / "build" / profile / "disk.raw")
    ahci_disk_override = os.environ.get("MANSON_QEMU_AHCI_DISK")
    cmd = [
        qemu, "-machine", "q35", "-m", memory, "-smp", str(cpus),
        "-accel", "kvm" if accel == "kvm" else "tcg,thread=multi",
        "-cpu", "host" if accel == "kvm" else "max",
        "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={ovmf_path()}",
        "-cdrom", str(image),
        "-drive", (f"if=none,id=vdisk,format=raw,"
                   f"{'snapshot=on,' if snapshot_disk else ''}file={disk}"),
        "-device", "virtio-blk-pci,drive=vdisk,disable-legacy=on",
        "-netdev", "user,id=net0",
        "-device", "virtio-net-pci,netdev=net0",
        "-object", "rng-random,filename=/dev/zero,id=rng0",
        "-device", "virtio-rng-pci,rng=rng0,disable-legacy=on",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04", "-no-reboot",
    ]
    if ahci_disk_override:
        ahci_disk = pathlib.Path(ahci_disk_override)
        cmd += [
            "-drive", f"if=none,id=ahcidisk,format=raw,snapshot=on,file={ahci_disk}",
            "-device", "ich9-ahci,id=ahcitest,addr=06.0",
            "-device", "ide-hd,drive=ahcidisk,bus=ahcitest.0",
        ]
    if hmp_stdio and hmp_socket:
        raise SystemExit("--hmp-stdio and --hmp-socket are mutually exclusive")
    if hmp_socket:
        cmd += ["-serial", "stdio",
                "-monitor", f"unix:{hmp_socket},server=on,wait=off"]
    elif hmp_stdio:
        cmd += ["-serial", "mon:stdio"]
    else:
        cmd += ["-serial", "stdio", "-monitor", "none"]
    if headless:
        cmd += ["-display", "none"]
    if debug:
        cmd += ["-S", "-s"]
    return cmd


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--profile", default="release")
    parser.add_argument("--accel", choices=("auto", "kvm", "tcg"), default="auto")
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--debug", action="store_true")
    parser.add_argument("--hmp-stdio", action="store_true")
    parser.add_argument("--hmp-socket")
    parser.add_argument("--snapshot-disk", action="store_true",
                        help="discard writes to the primary virtio disk on exit")
    args = parser.parse_args()
    cmd = command(args.profile, args.accel, args.headless, args.debug,
                  args.hmp_stdio, args.hmp_socket, args.snapshot_disk)
    os.execv(cmd[0], cmd)


if __name__ == "__main__":
    main()
