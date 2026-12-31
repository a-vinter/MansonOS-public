#!/usr/bin/env python3
"""Strict tri-state guest selftest validation for supported host profiles."""

from __future__ import annotations

import re

SELFTEST_NAMES = frozenset({
    "boot.memmap", "boot.hhdm_range", "boot.framebuffer", "display.owner",
    "arch.smp_topology", "arch.ist_paranoid", "interrupt.dynamic",
    "arch.ioapic", "vfs.initramfs", "vfs.pathname", "memory.early",
    "memory.pmm", "memory.heap", "memory.vmm", "memory.mmio",
    "memory.dma", "memory.address_space", "process.elf_overlap",
    "process.file_random_access", "process.vm",
    "ring.spsc", "ring.mpmc", "scheduler.capacity",
    "scheduler.per_cpu", "memory.tlb_shootdown",
    "scheduler.stack_reuse", "scheduler.guard_stack",
    "memory.heap_remote", "scheduler.steal", "scheduler.park_unpark",
    "scheduler.sleep", "driver.completion", "scheduler.policy_classify",
    "scheduler.policy", "timer.scale", "time.tsc_sync", "timer.event",
    "arch.pci_config", "pci.driver_substrate", "pci.msix", "pci.msi",
    "driver.virtio_rng", "block.core", "block.registry", "volume.registry",
    "gpt.parser", "fat32.parser", "fat32.read", "fat32.write", "fat32.vfs",
    "driver.virtio_blk", "block.virtio", "driver.ahci", "block.ahci",
    "block.publication", "pci.present",
    "pci.virtio", "smp.online",
})

VIRTIO_TESTS = frozenset({
    "driver.virtio_rng", "driver.virtio_blk", "block.virtio", "pci.virtio",
})
VIRTUALBOX_OPTIONAL = VIRTIO_TESTS | {"pci.msix", "fat32.vfs"}

TEST_LINE = re.compile(
    r"^TEST ([A-Za-z0-9_.-]+) (PASS|FAIL|SKIP)$", re.MULTILINE)
SUMMARY_LINE = re.compile(
    r"^TEST RESULT (PASS|FAIL) failures=(\d+) skipped=(\d+)$", re.MULTILINE)


def platform_result_errors(text: str, profile: str) -> list[str]:
    """Validate completeness and applicability without weakening QEMU gates."""
    if profile not in {"qemu", "virtualbox"}:
        raise ValueError(f"unknown platform validation profile: {profile}")

    errors: list[str] = []
    results: dict[str, str] = {}
    for name, status in TEST_LINE.findall(text.replace("\r", "")):
        if name in results:
            errors.append(f"duplicate guest selftest result: {name}")
        else:
            results[name] = status

    missing = sorted(SELFTEST_NAMES - results.keys())
    if missing:
        errors.append("missing guest selftests: " + ", ".join(missing))

    failed = sorted(name for name, status in results.items()
                    if status == "FAIL")
    if failed:
        errors.append("guest selftests failed: " + ", ".join(failed))

    skipped = {name for name, status in results.items() if status == "SKIP"}
    if profile == "qemu":
        if skipped:
            errors.append("canonical QEMU unexpectedly skipped: " +
                          ", ".join(sorted(skipped)))
    else:
        unexpected = sorted(skipped - VIRTUALBOX_OPTIONAL)
        if unexpected:
            errors.append("VirtualBox unexpectedly skipped: " +
                          ", ".join(unexpected))
        virtio_statuses = {results.get(name) for name in VIRTIO_TESTS}
        if len(virtio_statuses) != 1 or not virtio_statuses <= {"PASS", "SKIP"}:
            errors.append("VirtualBox VirtIO applicability results are inconsistent")
        for required in ("pci.driver_substrate", "pci.msi",
                         "driver.ahci", "block.ahci"):
            if results.get(required) != "PASS":
                errors.append(f"VirtualBox required hardware test not PASS: {required}")

    summaries = SUMMARY_LINE.findall(text.replace("\r", ""))
    if len(summaries) != 1:
        errors.append(f"expected one well-formed guest summary, got {len(summaries)}")
    else:
        outcome, failure_count, skip_count = summaries[0]
        if outcome != "PASS" or int(failure_count) != 0:
            errors.append("guest summary is not PASS failures=0")
        if int(skip_count) != len(skipped):
            errors.append(
                f"guest summary skipped={skip_count}, observed {len(skipped)}")

    return errors
