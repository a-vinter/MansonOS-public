#!/usr/bin/env python3
"""Disposable VirtualBox platform integration runner for MansonOS."""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import sys
import time

from platform_validation import platform_result_errors
from test import (SHELL_PATHS, ahci_diagnostic_errors,
                  block_ahci_diagnostic_errors,
                  block_publication_diagnostic_errors, fault_probe_complete,
                  loaded_pid, prepare_ahci_test_disk_at,
                  process_reaped, process_trace_missing,
                  serial_record_errors)

ROOT = pathlib.Path(__file__).resolve().parents[1]


class VBoxFailure(RuntimeError):
    pass


def run_command(command: list[str], *, check: bool = True) -> str:
    result = subprocess.run(command, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    if check and result.returncode:
        raise VBoxFailure(
            f"command failed ({result.returncode}): {' '.join(command)}\n"
            f"{result.stdout}")
    return result.stdout


def machine_info(vbox: str, machine: str) -> dict[str, str] | None:
    result = subprocess.run([vbox, "showvminfo", machine, "--machinereadable"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True)
    if result.returncode:
        return None
    info: dict[str, str] = {}
    for line in result.stdout.splitlines():
        match = re.fullmatch(r'([^=]+)="(.*)"', line)
        if match:
            info[match.group(1)] = match.group(2)
    return info


def resolved_within(path: pathlib.Path, directory: pathlib.Path) -> bool:
    try:
        path.resolve().relative_to(directory.resolve())
        return True
    except ValueError:
        return False


def owned_machine(vbox: str, name: str, state_path: pathlib.Path,
                  work: pathlib.Path) -> str | None:
    info = machine_info(vbox, name)
    if info is None:
        return None
    try:
        state = json.loads(state_path.read_text(encoding="utf-8"))
    except (FileNotFoundError, json.JSONDecodeError) as error:
        raise VBoxFailure(
            f"refusing to touch existing VM {name!r}: no valid ownership state") from error
    uuid = info.get("UUID")
    config = info.get("CfgFile")
    if (not uuid or state.get("uuid") != uuid or state.get("name") != name or
            not config or not resolved_within(pathlib.Path(config), work)):
        raise VBoxFailure(
            f"refusing to touch existing VM {name!r}: ownership mismatch")
    return uuid


def poweroff_and_unregister(vbox: str, uuid: str) -> None:
    info = machine_info(vbox, uuid)
    if info is None:
        return
    if info.get("VMState") not in {"poweroff", "aborted", "saved"}:
        run_command([vbox, "controlvm", uuid, "poweroff"], check=False)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            current = machine_info(vbox, uuid)
            if current is None or current.get("VMState") == "poweroff":
                break
            time.sleep(0.1)
    run_command([vbox, "unregistervm", uuid, "--delete"])


def create_machine(vbox: str, name: str, work: pathlib.Path,
                   state_path: pathlib.Path) -> str:
    output = run_command([
        vbox, "createvm", "--name", name, "--basefolder", str(work / "vm"),
        "--ostype", "Other_64", "--register",
    ])
    match = re.search(r"UUID:\s*([0-9a-fA-F-]+)", output)
    if not match:
        raise VBoxFailure(f"VBoxManage createvm did not report a UUID:\n{output}")
    uuid = match.group(1)
    state_path.write_text(json.dumps({"name": name, "uuid": uuid}, indent=2),
                          encoding="utf-8")
    return uuid


def configure_machine(vbox: str, uuid: str, iso: pathlib.Path,
                      serial: pathlib.Path) -> None:
    run_command([
        vbox, "modifyvm", uuid,
        "--chipset", "ich9", "--firmware", "bios",
        "--cpus", "4", "--memory", "2048", "--vram", "16",
        "--graphicscontroller", "vboxvga", "--ioapic", "on",
        "--nic1", "none", "--audio-enabled", "off",
        "--uart1", "0x3f8", "4", "--uartmode1", "file", str(serial),
        "--boot1", "dvd", "--boot2", "none", "--boot3", "none",
        "--boot4", "none",
    ])
    run_command([
        vbox, "storagectl", uuid, "--name", "IDE", "--add", "ide",
        "--controller", "PIIX4", "--bootable", "on",
    ])
    run_command([
        vbox, "storageattach", uuid, "--storagectl", "IDE", "--port", "0",
        "--device", "0", "--type", "dvddrive", "--medium", str(iso),
    ])
    run_command([
        vbox, "storagectl", uuid, "--name", "SATA", "--add", "sata",
        "--controller", "IntelAhci", "--portcount", "1", "--bootable", "off",
    ])


def keyboard_line(vbox: str, uuid: str, line: str) -> None:
    run_command([vbox, "controlvm", uuid, "keyboardputstring", line])
    run_command([vbox, "controlvm", uuid, "keyboardputscancode", "1c", "9c"])


def read_serial(path: pathlib.Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


def exercise_console(vbox: str, uuid: str, serial: pathlib.Path,
                     timeout: float) -> str:
    stage = 0
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        text = read_serial(serial)
        normalized = text.replace("\r", "")
        prompt_count = normalized.count("manson$ ")
        if (stage == 0 and "MANSON userspace shell\n" in normalized and
                "manson$ " in normalized and
                "TEST RESULT PASS failures=0 skipped=" in normalized):
            keyboard_line(vbox, uuid, "help")
            stage = 1
        elif (stage == 1 and prompt_count >= 2 and
              "builtins: help ls exit; executables: /bin/*\n" in normalized):
            keyboard_line(vbox, uuid, "ls")
            stage = 2
        elif (stage == 2 and prompt_count >= 3 and
              all(f"{path}\n" in normalized for path in SHELL_PATHS)):
            keyboard_line(vbox, uuid, "hello")
            stage = 3
        elif (stage == 3 and prompt_count >= 4 and
              "hello: exit 42\n" in normalized):
            keyboard_line(vbox, uuid, "nosuch")
            stage = 4
        elif (stage == 4 and prompt_count >= 5 and
              "sh: command not found: nosuch\n" in normalized):
            keyboard_line(vbox, uuid, "exit")
            stage = 5
        elif (stage == 5 and "MANSON kernel monitor\n" in normalized and
              "manson> " in normalized):
            keyboard_line(vbox, uuid, "uptime")
            stage = 6
        elif (stage == 6 and "uptime=" in normalized and
              normalized.count("manson> ") >= 2):
            keyboard_line(vbox, uuid, "stats")
            stage = 7
        elif (stage == 7 and "STATS cpus=4" in normalized and
              normalized.count("manson> ") >= 3):
            keyboard_line(vbox, uuid, "shutdown")
            return normalized
        time.sleep(0.05)
    raise VBoxFailure(f"VirtualBox serial/console timeout at stage {stage}")


def integration_errors(text: str) -> list[str]:
    required = [
        "MansonOS Performance Core", "framebuffer=yes",
        "TEST block.core PASS", "TEST block.registry PASS",
        "TEST block.publication PASS", "TEST pci.driver_substrate PASS",
        "TEST pci.msi PASS", "TEST driver.ahci PASS",
        "TEST block.ahci PASS", "fixture=tagged tag_version=1 scratch=10+1",
        "USERSPACE fs open/read/close ok", "USERSPACE spawn/wait child exit=42 ok",
        "USERSPACE sleep blocking/witness ok",
        "USERSPACE timer preemption spin/witness ok", "MANSON userspace shell",
        "builtins: help ls exit; executables: /bin/*", "hello: exit 42",
        "sh: command not found: nosuch", "USERSPACE shell exited status=0",
        "MANSON kernel monitor", "uptime=", "STATS cpus=4", "syscalls=",
    ]
    errors = [item for item in required if item not in text]
    errors.extend(platform_result_errors(text, "virtualbox"))
    errors.extend(ahci_diagnostic_errors(text, require_qemu_topology=False))
    errors.extend(block_ahci_diagnostic_errors(text))
    errors.extend(block_publication_diagnostic_errors(
        text, expected_virtio=0, expected_ahci=1, expected_gpt=0))
    errors.extend(process_trace_missing(text))
    errors.extend(serial_record_errors(text))
    init_pid = loaded_pid(text, "init")
    if not process_reaped(text, init_pid):
        errors.append("init process reaped")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--profile", default="release")
    parser.add_argument("--timeout", type=float, default=180.0)
    parser.add_argument("--name", default="MansonOS-Platform-Matrix-Test")
    parser.add_argument("--iso", type=pathlib.Path)
    parser.add_argument("--keep-vm", action="store_true")
    args = parser.parse_args()

    vbox = shutil.which("VBoxManage")
    if not vbox:
        raise SystemExit("VBoxManage not found; install VirtualBox 7.2 or newer")
    version = run_command([vbox, "--version"]).strip()
    match = re.match(r"(\d+)\.(\d+)", version)
    if not match or tuple(map(int, match.groups())) < (7, 2):
        raise SystemExit(f"VirtualBox 7.2 or newer required, found {version!r}")

    iso = (args.iso or ROOT / "build" / args.profile / "mansonos.iso").resolve()
    if not iso.is_file():
        raise SystemExit(f"MansonOS ISO not found: {iso}")
    work = (ROOT / "build" / args.profile / "virtualbox-platform").resolve()
    work.mkdir(parents=True, exist_ok=True)
    state_path = work / "owner.json"
    serial = work / "serial.log"
    raw_disk = work / "ahci-tagged.raw"
    vdi_disk = work / "ahci-tagged.vdi"

    artifacts_owned = False
    try:
        prior_state = json.loads(state_path.read_text(encoding="utf-8"))
        artifacts_owned = prior_state.get("name") == args.name and bool(
            prior_state.get("uuid"))
    except (FileNotFoundError, json.JSONDecodeError):
        pass

    previous = owned_machine(vbox, args.name, state_path, work)
    if previous:
        poweroff_and_unregister(vbox, previous)
    if not artifacts_owned and (raw_disk.exists() or vdi_disk.exists()):
        raise SystemExit(
            f"refusing to replace unowned VirtualBox disk in {work}")
    serial.unlink(missing_ok=True)
    vdi_disk.unlink(missing_ok=True)
    prepare_ahci_test_disk_at(raw_disk)

    uuid: str | None = None
    exit_code = 1
    try:
        uuid = create_machine(vbox, args.name, work, state_path)
        configure_machine(vbox, uuid, iso, serial)
        run_command([vbox, "convertfromraw", str(raw_disk), str(vdi_disk),
                     "--format", "VDI", "--variant", "Fixed"])
        run_command([
            vbox, "storageattach", uuid, "--storagectl", "SATA",
            "--port", "0", "--device", "0", "--type", "hdd",
            "--medium", str(vdi_disk),
        ])
        run_command([vbox, "startvm", uuid, "--type", "headless"])
        text = exercise_console(vbox, uuid, serial, args.timeout)
        errors = integration_errors(text)
        if errors:
            print("\nVIRTUALBOX INTEGRATION FAIL", file=sys.stderr)
            for error in errors:
                print(f"  missing/invalid: {error}", file=sys.stderr)
            print("\n--- serial tail ---\n" + text[-8000:], file=sys.stderr)
        else:
            print("VIRTUALBOX INTEGRATION PASS")
            exit_code = 0
    except VBoxFailure as error:
        print(f"VIRTUALBOX INTEGRATION FAIL: {error}", file=sys.stderr)
    finally:
        if uuid and not args.keep_vm:
            try:
                poweroff_and_unregister(vbox, uuid)
            except VBoxFailure as error:
                print(f"VirtualBox cleanup failed: {error}", file=sys.stderr)
                exit_code = 1
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
