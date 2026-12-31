#!/usr/bin/env python3
"""Headless serial integration runner with deterministic QEMU exit."""

from __future__ import annotations

import argparse
import os
import pathlib
import re
import select
import socket
import struct
import subprocess
import sys
import time
import uuid
import zlib

from platform_validation import platform_result_errors

ROOT = pathlib.Path(__file__).resolve().parents[1]

SHELL_PATHS = (
    "/init", "/bin/display_probe", "/bin/doom", "/bin/doom_runtime_probe", "/bin/fault_probe", "/bin/hello",
    "/bin/input_exit_probe", "/bin/input_probe", "/bin/sh", "/bin/spin_probe",
)
LOG_PREFIX = re.compile(
    r"\[\d{6}\.\d{6}\] \[cpu\d+\] (?:TRACE|DEBUG|INFO |WARN |ERROR|PANIC)")
QEMU_TEST_SUMMARY = "TEST RESULT PASS failures=0 skipped=0"
INPUT_OWNER_EXIT_WITNESS = "USERSPACE INPUT owner-exit acquired release=implicit"
INPUT_READY_WITNESS = "USERSPACE INPUT semantic ready blocking=1"
INPUT_SEMANTIC_WITNESS = (
    "USERSPACE INPUT semantic code=ok state=ok modifiers=ok release=ok"
)
INPUT_STATS = re.compile(
    r"^INPUT-STATS events=(\d+) pending=(\d+) dropped=(\d+)$", re.MULTILINE)
DISPLAY_PATTERN_WITNESS = "USERSPACE DISPLAY pattern=ready pixels=verified"
DISPLAY_RELEASE_WITNESS = "USERSPACE DISPLAY release=ok console=restored"
DISPLAY_EXIT_WITNESS = "USERSPACE DISPLAY exit-cleanup=armed"
TEST_DISK_BYTES = 64 * 1024 * 1024
TEST_DISK_SECTOR_BYTES = 512
TEST_DISK_WITNESSES = ((40, 0x11), (41, 0xA7))
TEST_DISK_SCRATCH_LBA = 42
TEST_GPT_ENTRY_COUNT = 128
TEST_GPT_ENTRY_BYTES = 128
TEST_GPT_PRIMARY_ENTRIES_LBA = 2
TEST_GPT_FIRST_USABLE_LBA = 34
TEST_GPT_PARTITION_TYPE = "0fc63daf-8483-4772-8e79-3d69d8477de4"
TEST_FAT32_TOTAL_SECTORS = 70000
TEST_FAT32_RESERVED_SECTORS = 32
TEST_FAT32_FAT_SECTORS = 544
TEST_FAT32_ROOT_CLUSTER = 2
TEST_FAT32_HELLO = b"Hello from MansonOS FAT32!\n"
TEST_FAT32_INNER = b"FAT32 subdirectory works.\n"
TEST_FAT32_CHAIN_BYTES = 700
TEST_DOOM_WAD_CLUSTER = 1024
TEST_GPT_PARTITIONS = (
    (2048, TEST_FAT32_TOTAL_SECTORS,
     "11111111-2222-3333-4455-66778899aabb", "MansonDataA"),
    (73728, 32768, "aaaaaaaa-bbbb-cccc-ddee-ff0011223344", "MansonDataB"),
)
TEST_GPT_DISK_GUID = "01234567-89ab-cdef-0123-456789abcdef"
TEST_AHCI_DISK_BYTES = 4 * 1024 * 1024
TEST_AHCI_SECTOR_BYTES = 512
TEST_AHCI_WITNESSES = ((8, 0x51), (9, 0xA6))
TEST_AHCI_TAG_LBA = 1
TEST_AHCI_TAG_MAGIC = b"MANSONOS-AHCI-DISPOSABLE-V1".ljust(32, b"\0")
TEST_AHCI_TAG_IDENTITY = bytes.fromhex(
    "714f852c9a314ed8b60dc742e1935a68")
TEST_AHCI_TAG_VERSION = 1
TEST_AHCI_TAG_HEADER_BYTES = 120
TEST_AHCI_TAG_WRITE_ALLOWED = 1
TEST_AHCI_TAG_CHECKSUM_OFFSET = 112
TEST_AHCI_SCRATCH_LBA = 10
TEST_AHCI_SCRATCH_SECTORS = 1
AHCI_DIAG = re.compile(
    r"TEST-DIAG driver\.ahci version=(\d+)\.(\d+)\.(\d+) "
    r"pi=([0-9a-fA-F]{8}) reported=(\d+) implemented=(\d+) "
    r"active=(\d+) sata=(\d+) test_port=(\d+) "
    r"device=([0-9a-fA-F]{4}):([0-9a-fA-F]{2}):"
    r"([0-9a-fA-F]{2})\.([0-7]) "
    r"fixture=tagged tag_version=(\d+) scratch=(\d+)\+(\d+) "
    r"cmd=([0-9a-fA-F]{8}) ssts=([0-9a-fA-F]{8}) "
    r"sig=([0-9a-fA-F]{8}) tfd=([0-9a-fA-F]{8}) "
    r"fis=ok rfis=([0-9a-fA-F]{2}) s64a=([01]) "
    r"bme=ok original=([01]) "
    r"engine=ok slot=(\d+) prdtl=(\d+) "
    r"ci=([0-9a-fA-F]{8}) sact=([0-9a-fA-F]{8}) "
    r"identify=ok prdbc=(\d+) sectors=(\d+) "
    r"lba48=([01]) status=([0-9a-fA-F]{2}) "
    r"read=ok reads=(\d+) first=(\d+) second=(\d+) "
    r"prdbc=(\d+) witnesses=ok status=([0-9a-fA-F]{2}) "
    r"async=ok reads=(\d+) wait=ok poll=ok reuse=ok "
    r"msi=([01]) msix=([01]) irq=ok vector=(\d+) "
    r"hits=(\d+) deliveries=(\d+) "
    r"boh=(none|firmware|forced) reset=ok reopen=ok close=ok")


BLOCK_AHCI_DIAG = re.compile(
    r"TEST-DIAG block\.ahci capacity=(\d+) sector=(\d+) "
    r"read=ok reads=(\d+) write=ok writes=(\d+) "
    r"flush=ok flushes=(\d+) readback=ok "
    r"wait=ok poll=ok depth=(\d+) bounded=ok "
    r"ro=([01]) flush_supported=([01]) "
    r"witnesses=ok irq=(\d+) fixture=tagged "
    r"tag_version=(\d+) scratch=(\d+)\+(\d+) close=ok")

BLOCK_PUBLICATION_DIAG = re.compile(
    r"TEST-DIAG block\.publication live=(\d+) virtio=(\d+) ahci=(\d+) "
    r"handles=stable pins=drained volumes=(\d+) whole=(\d+) gpt=(\d+)")

BLOCK_DEVICE_LINE = re.compile(
    r"^block(\d+):(\d+) backend=([a-z0-9-]+) capacity=(\d+) "
    r"sector=(\d+) (ro|rw) flush=(yes|no) "
    r"pci=([0-9a-f]{4}):([0-9a-f]{2}):([0-9a-f]{2})\.([0-7])"
    r"(?: target=(\d+))?$", re.MULTILINE)

VOLUME_LINE = re.compile(
    r"^volume(\d+):(\d+) kind=(whole|gpt) parent=block(\d+):(\d+) "
    r"start=(\d+) length=(\d+) sector=(\d+) (ro|rw) flush=(yes|no)"
    r"(?: type=([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-"
    r"[0-9a-f]{12}) id=([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-"
    r"[0-9a-f]{4}-[0-9a-f]{12}) attrs=([0-9a-f]{16}) name=([!-~]+))?$",
    re.MULTILINE)


def block_publication_diagnostic_errors(
        text: str, *, expected_virtio: int, expected_ahci: int,
        expected_gpt: int) -> list[str]:
    match = BLOCK_PUBLICATION_DIAG.search(text)
    if not match:
        return ["valid block.publication diagnostic"]
    live, virtio, ahci, volumes, whole, gpt = (
        int(value) for value in match.groups())
    errors: list[str] = []
    if virtio != expected_virtio:
        errors.append(f"published virtio-blk count {expected_virtio}, got {virtio}")
    if ahci != expected_ahci:
        errors.append(f"published AHCI disk count {expected_ahci}, got {ahci}")
    if live != virtio + ahci:
        errors.append("published block live/backend count consistency")
    if whole != live or gpt != expected_gpt or volumes != whole + gpt:
        errors.append("published whole/GPT volume count consistency")
    return errors


def qemu_block_inventory_errors(text: str) -> list[str]:
    """Validate production monitor evidence, independently of selftest state."""
    errors: list[str] = []
    if text.count("published block devices: 2") != 1:
        errors.append("one monitor block-device inventory with two devices")

    records = BLOCK_DEVICE_LINE.findall(text)
    if len(records) != 2:
        errors.append(f"two well-formed monitor block-device records, got {len(records)}")
        return errors

    handles = {(int(record[0]), int(record[1])) for record in records}
    if len(handles) != 2 or any(generation == 0 for _, generation in handles):
        errors.append("unique nonzero-generation monitor block handles")

    by_backend = {record[2]: record for record in records}
    if len(by_backend) != 2:
        errors.append("one monitor record per block backend")
        return errors

    virtio = by_backend.get("virtio-blk")
    if virtio is None:
        errors.append("monitor virtio-blk publication")
    elif (int(virtio[3]), int(virtio[4]), virtio[5], virtio[6],
          virtio[7], virtio[8], virtio[10]) != (
              TEST_DISK_BYTES // TEST_DISK_SECTOR_BYTES,
              512, "rw", "yes", "0000", "00", "0"):
        errors.append("monitor virtio-blk properties/topology")
    elif virtio[11]:
        errors.append("virtio-blk monitor target must be absent")

    ahci = by_backend.get("ahci-sata")
    if ahci is None:
        errors.append("monitor AHCI publication")
    elif (int(ahci[3]), int(ahci[4]), ahci[5], ahci[6], ahci[7],
          ahci[8], ahci[9], ahci[10], ahci[11]) != (
              8192, 512, "rw", "yes", "0000", "00", "06", "0", "0"):
        errors.append("monitor AHCI properties/topology")

    return errors


def qemu_volume_inventory_errors(text: str) -> list[str]:
    """Validate whole-disk and GPT views against their published parents."""
    errors: list[str] = []
    if text.count("published volumes: 4") != 1:
        errors.append("one monitor volume inventory with four volumes")

    block_records = BLOCK_DEVICE_LINE.findall(text)
    blocks = {
        (int(record[0]), int(record[1])): {
            "backend": record[2], "capacity": int(record[3]),
            "sector": int(record[4]), "access": record[5],
            "flush": record[6],
        }
        for record in block_records
    }
    records = VOLUME_LINE.findall(text)
    if len(records) != 4:
        errors.append(f"four well-formed monitor volume records, got {len(records)}")
        return errors

    handles = {(int(record[0]), int(record[1])) for record in records}
    if len(handles) != 4 or any(generation == 0 for _, generation in handles):
        errors.append("unique nonzero-generation monitor volume handles")

    whole = [record for record in records if record[2] == "whole"]
    partitions = [record for record in records if record[2] == "gpt"]
    if len(whole) != 2 or len(partitions) != len(TEST_GPT_PARTITIONS):
        errors.append("two whole volumes and two GPT partition volumes")
        return errors

    virtio_parent: tuple[int, int] | None = None
    for record in whole:
        parent = (int(record[3]), int(record[4]))
        block = blocks.get(parent)
        if block is None:
            errors.append("whole volume references a published block handle")
            continue
        if (int(record[5]), int(record[6]), int(record[7]), record[8],
                record[9]) != (0, block["capacity"], block["sector"],
                               block["access"], block["flush"]):
            errors.append("whole volume exactly inherits its parent geometry")
        if record[10] or record[11] or record[12] or record[13]:
            errors.append("whole volume must not expose GPT metadata")
        if block["backend"] == "virtio-blk":
            virtio_parent = parent

    if virtio_parent is None:
        errors.append("virtio whole-volume parent identity")
        return errors

    expected = {
        (start, length, TEST_GPT_PARTITION_TYPE, unique, name)
        for start, length, unique, name in TEST_GPT_PARTITIONS
    }
    observed: set[tuple[int, int, str, str, str]] = set()
    for record in partitions:
        parent = (int(record[3]), int(record[4]))
        start, length, sector = map(int, record[5:8])
        if parent != virtio_parent:
            errors.append("GPT partition parent is the virtio fixture")
        if not length or start > TEST_DISK_BYTES // TEST_DISK_SECTOR_BYTES - length:
            errors.append("GPT partition remains inside its parent")
        if ((sector, record[8], record[9], record[12]) !=
                (TEST_DISK_SECTOR_BYTES, "rw", "yes", "0000000000000000")):
            errors.append("GPT partition inherits capabilities and attributes")
        observed.add((start, length, record[10], record[11], record[13]))
    if observed != expected:
        errors.append("deterministic GPT partition geometry/GUID/name inventory")
    return errors


def block_ahci_diagnostic_errors(text: str) -> list[str]:
    match = BLOCK_AHCI_DIAG.search(text)
    if not match:
        return ["valid block.ahci diagnostic"]

    (capacity, sector, reads, writes, flushes,
     depth, read_only, flush_supported, irq,
     tag_version, scratch_lba, scratch_sectors) = (
        int(value) for value in match.groups()
    )

    errors: list[str] = []

    if capacity != TEST_AHCI_DISK_BYTES // TEST_AHCI_SECTOR_BYTES:
        errors.append("AHCI generic block fixture capacity")
    if sector != TEST_AHCI_SECTOR_BYTES:
        errors.append("AHCI generic block logical sector size")
    if reads != 2:
        errors.append("AHCI generic block read/readback count")
    if writes != 1:
        errors.append("AHCI generic block WRITE DMA EXT count")
    if flushes != 1:
        errors.append("AHCI generic block FLUSH CACHE EXT count")
    if depth != 1:
        errors.append("AHCI generic block single-slot depth")
    if read_only != 0 or flush_supported != 1:
        errors.append("AHCI generic block capability advertisement")
    if irq != 4:
        errors.append("AHCI generic block per-command IRQ delivery")
    if (tag_version != TEST_AHCI_TAG_VERSION or
            scratch_lba != TEST_AHCI_SCRATCH_LBA or
            scratch_sectors != TEST_AHCI_SCRATCH_SECTORS):
        errors.append("AHCI generic block tagged scratch policy")

    return errors


def _gpt_header(current_lba: int, backup_lba: int, first_usable: int,
                last_usable: int, entries_lba: int,
                entries_crc: int) -> bytes:
    header = bytearray(TEST_DISK_SECTOR_BYTES)
    struct.pack_into(
        "<8sIIIIQQQQ16sQIII", header, 0, b"EFI PART", 0x00010000,
        92, 0, 0, current_lba, backup_lba, first_usable, last_usable,
        uuid.UUID(TEST_GPT_DISK_GUID).bytes_le, entries_lba,
        TEST_GPT_ENTRY_COUNT, TEST_GPT_ENTRY_BYTES, entries_crc)
    struct.pack_into("<I", header, 16, zlib.crc32(header[:92]))
    return bytes(header)


def gpt_partition_array() -> bytes:
    entries = bytearray(TEST_GPT_ENTRY_COUNT * TEST_GPT_ENTRY_BYTES)
    type_guid = uuid.UUID(TEST_GPT_PARTITION_TYPE).bytes_le
    for index, (start, length, unique, name) in enumerate(TEST_GPT_PARTITIONS):
        offset = index * TEST_GPT_ENTRY_BYTES
        entries[offset:offset + 16] = type_guid
        entries[offset + 16:offset + 32] = uuid.UUID(unique).bytes_le
        struct.pack_into("<QQQ", entries, offset + 32,
                         start, start + length - 1, 0)
        encoded_name = name.encode("utf-16le")[:72]
        entries[offset + 56:offset + 56 + len(encoded_name)] = encoded_name
    return bytes(entries)


def install_gpt_fixture(image: bytearray) -> None:
    disk_sectors = len(image) // TEST_DISK_SECTOR_BYTES
    entry_array = gpt_partition_array()
    entry_sectors = len(entry_array) // TEST_DISK_SECTOR_BYTES
    backup_entries_lba = disk_sectors - 1 - entry_sectors
    last_usable = backup_entries_lba - 1
    entries_crc = zlib.crc32(entry_array)

    pmbr = bytearray(TEST_DISK_SECTOR_BYTES)
    pmbr[446 + 4] = 0xEE
    struct.pack_into("<II", pmbr, 446 + 8, 1,
                     min(disk_sectors - 1, 0xFFFFFFFF))
    pmbr[510:512] = b"\x55\xaa"
    image[:TEST_DISK_SECTOR_BYTES] = pmbr
    image[TEST_DISK_SECTOR_BYTES:2 * TEST_DISK_SECTOR_BYTES] = _gpt_header(
        1, disk_sectors - 1, TEST_GPT_FIRST_USABLE_LBA, last_usable,
        TEST_GPT_PRIMARY_ENTRIES_LBA, entries_crc)
    primary_start = TEST_GPT_PRIMARY_ENTRIES_LBA * TEST_DISK_SECTOR_BYTES
    image[primary_start:primary_start + len(entry_array)] = entry_array
    backup_start = backup_entries_lba * TEST_DISK_SECTOR_BYTES
    image[backup_start:backup_start + len(entry_array)] = entry_array
    image[-TEST_DISK_SECTOR_BYTES:] = _gpt_header(
        disk_sectors - 1, 1, TEST_GPT_FIRST_USABLE_LBA, last_usable,
        backup_entries_lba, entries_crc)


def gpt_fixture_errors(contents: bytes, *, max_partitions: int = 63) -> list[str]:
    """Validate generated primary GPT bytes; kernel tests remain authoritative."""
    errors: list[str] = []
    if (len(contents) < 3 * TEST_DISK_SECTOR_BYTES or
            len(contents) % TEST_DISK_SECTOR_BYTES):
        return ["disk-size"]
    disk_sectors = len(contents) // TEST_DISK_SECTOR_BYTES
    pmbr = contents[:TEST_DISK_SECTOR_BYTES]
    entries_mbr = [pmbr[446 + i * 16:446 + (i + 1) * 16] for i in range(4)]
    protective = [entry for entry in entries_mbr if entry[4] == 0xEE]
    others = [entry for entry in entries_mbr if entry[4] not in (0, 0xEE)]
    if (pmbr[510:512] != b"\x55\xaa" or len(protective) != 1 or others):
        errors.append("protective-mbr")
        return errors
    start, blocks = struct.unpack_from("<II", protective[0], 8)
    if start != 1 or blocks != min(disk_sectors - 1, 0xFFFFFFFF):
        errors.append("protective-mbr-range")

    header = bytearray(contents[TEST_DISK_SECTOR_BYTES:
                                2 * TEST_DISK_SECTOR_BYTES])
    if header[:8] != b"EFI PART":
        errors.append("header-signature")
        return errors
    revision, header_size, header_crc, reserved = struct.unpack_from(
        "<IIII", header, 8)
    if revision != 0x00010000 or not 92 <= header_size <= 512 or reserved:
        errors.append("header-layout")
        return errors
    struct.pack_into("<I", header, 16, 0)
    if zlib.crc32(header[:header_size]) != header_crc:
        errors.append("header-crc")
        return errors

    current, backup, first_usable, last_usable = struct.unpack_from(
        "<QQQQ", header, 24)
    entries_lba, entry_count, entry_size, entries_crc = struct.unpack_from(
        "<QIII", header, 72)
    if (current != 1 or backup >= disk_sectors or backup == current or
            first_usable > last_usable or last_usable >= disk_sectors or
            backup <= last_usable):
        errors.append("header-range")
        return errors
    if not entry_count or entry_size < 128 or entry_size % 8:
        errors.append("entry-layout")
        return errors
    if entry_count > (2**64 - 1) // entry_size:
        errors.append("entry-overflow")
        return errors
    entry_bytes = entry_count * entry_size
    entry_sectors = (entry_bytes + 511) // 512
    if (entries_lba >= disk_sectors or entry_sectors > disk_sectors - entries_lba or
            entries_lba <= current or entries_lba + entry_sectors > first_usable):
        errors.append("entry-range")
        return errors
    start_byte = entries_lba * 512
    table = contents[start_byte:start_byte + entry_sectors * 512]
    if len(table) != entry_sectors * 512 or zlib.crc32(table[:entry_bytes]) != entries_crc:
        errors.append("entry-crc")
        return errors

    used: list[tuple[int, int, bytes]] = []
    for index in range(entry_count):
        entry = table[index * entry_size:(index + 1) * entry_size]
        if not any(entry[:16]):
            continue
        if not any(entry[16:32]):
            errors.append("partition-guid")
            return errors
        first, last = struct.unpack_from("<QQ", entry, 32)
        if (first > last or first < first_usable or last > last_usable or
                last >= disk_sectors):
            errors.append("partition-range")
            return errors
        if len(used) == max_partitions:
            errors.append("partition-capacity")
            return errors
        for other_first, other_last, other_guid in used:
            if not (last < other_first or first > other_last):
                errors.append("partition-overlap")
                return errors
            if entry[16:32] == other_guid:
                errors.append("partition-duplicate-guid")
                return errors
        used.append((first, last, entry[16:32]))
    return errors


def test_disk_pattern(seed: int) -> bytes:
    return bytes(
        (seed + offset * 37) & 0xFF
        for offset in range(TEST_DISK_SECTOR_BYTES)
    )


def fat32_chain_pattern(length: int = TEST_FAT32_CHAIN_BYTES) -> bytes:
    return bytes((7 + offset * 13) & 0xFF for offset in range(length))


def _fat32_directory_entry(name: bytes, attributes: int, cluster: int,
                           size: int) -> bytes:
    if len(name) != 11:
        raise ValueError("FAT32 short name must be exactly 11 bytes")
    entry = bytearray(32)
    entry[:11] = name
    entry[11] = attributes
    struct.pack_into("<H", entry, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", entry, 26, cluster & 0xFFFF)
    struct.pack_into("<I", entry, 28, size)
    return bytes(entry)


def install_fat32_fixture(image: bytearray) -> None:
    partition_start = TEST_GPT_PARTITIONS[0][0]
    partition_sectors = TEST_GPT_PARTITIONS[0][1]
    if partition_sectors != TEST_FAT32_TOTAL_SECTORS:
        raise ValueError("FAT32 fixture geometry does not match GPT partition")
    base = partition_start * TEST_DISK_SECTOR_BYTES
    limit = base + partition_sectors * TEST_DISK_SECTOR_BYTES
    if limit > len(image):
        raise ValueError("FAT32 fixture exceeds disk image")

    boot = bytearray(TEST_DISK_SECTOR_BYTES)
    boot[0:3] = b"\xeb\x58\x90"
    boot[3:11] = b"MANSONOS"
    struct.pack_into("<HBHBHHBHHHII", boot, 11,
                     TEST_DISK_SECTOR_BYTES, 1,
                     TEST_FAT32_RESERVED_SECTORS, 2, 0, 0, 0xF8,
                     0, 63, 255, partition_start,
                     TEST_FAT32_TOTAL_SECTORS)
    struct.pack_into("<IHHIHH", boot, 36,
                     TEST_FAT32_FAT_SECTORS, 0, 0,
                     TEST_FAT32_ROOT_CLUSTER, 1, 6)
    boot[64] = 0x80
    boot[66] = 0x29
    struct.pack_into("<I", boot, 67, 0x4D534F4E)
    boot[71:82] = b"MANSON FAT "
    boot[82:90] = b"FAT32   "
    boot[510:512] = b"\x55\xaa"
    image[base:base + TEST_DISK_SECTOR_BYTES] = boot
    backup = base + 6 * TEST_DISK_SECTOR_BYTES
    image[backup:backup + TEST_DISK_SECTOR_BYTES] = boot

    fsinfo = bytearray(TEST_DISK_SECTOR_BYTES)
    struct.pack_into("<I", fsinfo, 0, 0x41615252)
    struct.pack_into("<I", fsinfo, 484, 0x61417272)
    struct.pack_into("<II", fsinfo, 488, 0xFFFFFFFF, 0xFFFFFFFF)
    struct.pack_into("<I", fsinfo, 508, 0xAA550000)
    image[base + TEST_DISK_SECTOR_BYTES:
          base + 2 * TEST_DISK_SECTOR_BYTES] = fsinfo
    image[base + 7 * TEST_DISK_SECTOR_BYTES:
          base + 8 * TEST_DISK_SECTOR_BYTES] = fsinfo

    fat = bytearray(TEST_FAT32_FAT_SECTORS * TEST_DISK_SECTOR_BYTES)
    entries = {
        0: 0x0FFFFFF8, 1: 0x0FFFFFFF, 2: 0x0FFFFFFF,
        3: 0x0FFFFFFF, 4: 5, 5: 0x0FFFFFFF,
        6: 0x0FFFFFFF, 7: 0x0FFFFFFF,
    }
    for cluster, value in entries.items():
        struct.pack_into("<I", fat, cluster * 4, value)
    fat1 = base + TEST_FAT32_RESERVED_SECTORS * TEST_DISK_SECTOR_BYTES
    fat2 = fat1 + len(fat)
    image[fat1:fat1 + len(fat)] = fat
    image[fat2:fat2 + len(fat)] = fat

    data_sector = (TEST_FAT32_RESERVED_SECTORS +
                   2 * TEST_FAT32_FAT_SECTORS)

    def cluster_offset(cluster: int) -> int:
        return base + (data_sector + cluster - 2) * TEST_DISK_SECTOR_BYTES

    root = bytearray(TEST_DISK_SECTOR_BYTES)
    root[0:32] = _fat32_directory_entry(b"MANSON FAT ", 0x08, 0, 0)
    root[32:64] = _fat32_directory_entry(
        b"HELLO   TXT", 0x20, 3, len(TEST_FAT32_HELLO))
    root[64:96] = _fat32_directory_entry(
        b"CHAIN   BIN", 0x20, 4, TEST_FAT32_CHAIN_BYTES)
    root[96:128] = _fat32_directory_entry(b"DIR        ", 0x10, 6, 0)
    image[cluster_offset(2):cluster_offset(2) + len(root)] = root

    hello_offset = cluster_offset(3)
    image[hello_offset:hello_offset + len(TEST_FAT32_HELLO)] = (
        TEST_FAT32_HELLO)
    chain = fat32_chain_pattern()
    chain_offset = cluster_offset(4)
    image[chain_offset:chain_offset + TEST_DISK_SECTOR_BYTES] = (
        chain[:TEST_DISK_SECTOR_BYTES])
    second = cluster_offset(5)
    image[second:second + len(chain) - TEST_DISK_SECTOR_BYTES] = (
        chain[TEST_DISK_SECTOR_BYTES:])

    directory = bytearray(TEST_DISK_SECTOR_BYTES)
    directory[0:32] = _fat32_directory_entry(b".          ", 0x10, 6, 0)
    directory[32:64] = _fat32_directory_entry(b"..         ", 0x10, 2, 0)
    directory[64:96] = _fat32_directory_entry(
        b"INNER   TXT", 0x20, 7, len(TEST_FAT32_INNER))
    image[cluster_offset(6):cluster_offset(6) + len(directory)] = directory
    inner_offset = cluster_offset(7)
    image[inner_offset:inner_offset + len(TEST_FAT32_INNER)] = TEST_FAT32_INNER


def validate_doom_wad(wad: bytes) -> None:
    if len(wad) < 12 or wad[:4] != b"IWAD":
        raise ValueError("DOOM WAD must have a valid IWAD header")
    lump_count, directory_offset = struct.unpack_from("<II", wad, 4)
    directory_bytes = lump_count * 16
    if (lump_count == 0 or directory_offset > len(wad) or
            directory_bytes > len(wad) - directory_offset):
        raise ValueError("DOOM WAD directory is outside the file")
    for index in range(lump_count):
        file_offset, file_size = struct.unpack_from(
            "<II", wad, directory_offset + index * 16)
        if file_offset > len(wad) or file_size > len(wad) - file_offset:
            raise ValueError("DOOM WAD lump is outside the file")


def install_doom_wad_fixture(image: bytearray, wad: bytes) -> None:
    """Install a host-provided IWAD without changing the canonical fixture."""
    validate_doom_wad(wad)
    partition_start, partition_sectors = TEST_GPT_PARTITIONS[0][:2]
    base = partition_start * TEST_DISK_SECTOR_BYTES
    data_sector = TEST_FAT32_RESERVED_SECTORS + 2 * TEST_FAT32_FAT_SECTORS
    data_clusters = partition_sectors - data_sector
    cluster_count = (len(wad) + TEST_DISK_SECTOR_BYTES - 1) // TEST_DISK_SECTOR_BYTES
    if (cluster_count == 0 or
            TEST_DOOM_WAD_CLUSTER + cluster_count > 2 + data_clusters):
        raise ValueError("DOOM WAD does not fit the FAT32 test partition")

    fat_bytes = TEST_FAT32_FAT_SECTORS * TEST_DISK_SECTOR_BYTES
    fat1 = base + TEST_FAT32_RESERVED_SECTORS * TEST_DISK_SECTOR_BYTES
    fat2 = fat1 + fat_bytes
    for index in range(cluster_count):
        cluster = TEST_DOOM_WAD_CLUSTER + index
        value = 0x0FFFFFFF if index + 1 == cluster_count else cluster + 1
        struct.pack_into("<I", image, fat1 + cluster * 4, value)
        struct.pack_into("<I", image, fat2 + cluster * 4, value)

    root_offset = base + data_sector * TEST_DISK_SECTOR_BYTES
    image[root_offset + 128:root_offset + 160] = _fat32_directory_entry(
        b"DOOM1   WAD", 0x20, TEST_DOOM_WAD_CLUSTER, len(wad))
    data_offset = base + (data_sector + TEST_DOOM_WAD_CLUSTER - 2) * \
        TEST_DISK_SECTOR_BYTES
    image[data_offset:data_offset + len(wad)] = wad


def doom_wad_fixture_errors(contents: bytes, wad: bytes) -> list[str]:
    try:
        validate_doom_wad(wad)
    except ValueError:
        return ["source-iwad"]
    base = TEST_GPT_PARTITIONS[0][0] * TEST_DISK_SECTOR_BYTES
    data_sector = TEST_FAT32_RESERVED_SECTORS + 2 * TEST_FAT32_FAT_SECTORS
    root_offset = base + data_sector * TEST_DISK_SECTOR_BYTES
    entry = contents[root_offset + 128:root_offset + 160]
    if (entry[:11] != b"DOOM1   WAD" or entry[11] != 0x20 or
            struct.unpack_from("<I", entry, 28)[0] != len(wad)):
        return ["root-entry"]
    cluster = (struct.unpack_from("<H", entry, 20)[0] << 16) | \
        struct.unpack_from("<H", entry, 26)[0]
    if cluster != TEST_DOOM_WAD_CLUSTER:
        return ["start-cluster"]
    data_offset = base + (data_sector + cluster - 2) * TEST_DISK_SECTOR_BYTES
    if contents[data_offset:data_offset + len(wad)] != wad:
        return ["payload"]
    return []


def fat32_fixture_errors(contents: bytes) -> list[str]:
    errors: list[str] = []
    start, length = TEST_GPT_PARTITIONS[0][:2]
    base = start * TEST_DISK_SECTOR_BYTES
    end = base + length * TEST_DISK_SECTOR_BYTES
    if end > len(contents):
        return ["fat32-partition-range"]
    boot = contents[base:base + TEST_DISK_SECTOR_BYTES]
    if boot[510:512] != b"\x55\xaa":
        return ["fat32-signature"]
    bps, spc, reserved, fats = struct.unpack_from("<HBHB", boot, 11)
    total = struct.unpack_from("<I", boot, 32)[0]
    fat_sectors = struct.unpack_from("<I", boot, 36)[0]
    root_cluster = struct.unpack_from("<I", boot, 44)[0]
    if (bps, spc, reserved, fats, total, fat_sectors, root_cluster) != (
            TEST_DISK_SECTOR_BYTES, 1, TEST_FAT32_RESERVED_SECTORS, 2,
            TEST_FAT32_TOTAL_SECTORS, TEST_FAT32_FAT_SECTORS,
            TEST_FAT32_ROOT_CLUSTER):
        return ["fat32-geometry"]
    backup = base + 6 * TEST_DISK_SECTOR_BYTES
    if contents[backup:backup + TEST_DISK_SECTOR_BYTES] != boot:
        errors.append("fat32-backup-boot")
    fsinfo = contents[base + TEST_DISK_SECTOR_BYTES:
                      base + 2 * TEST_DISK_SECTOR_BYTES]
    if (struct.unpack_from("<I", fsinfo, 0)[0] != 0x41615252 or
            struct.unpack_from("<I", fsinfo, 484)[0] != 0x61417272 or
            fsinfo[510:512] != b"\x55\xaa"):
        errors.append("fat32-fsinfo")
    fat_bytes = TEST_FAT32_FAT_SECTORS * TEST_DISK_SECTOR_BYTES
    fat1 = base + TEST_FAT32_RESERVED_SECTORS * TEST_DISK_SECTOR_BYTES
    fat2 = fat1 + fat_bytes
    if contents[fat1:fat1 + fat_bytes] != contents[fat2:fat2 + fat_bytes]:
        errors.append("fat32-fat-mirror")
    expected_entries = (0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF,
                        0x0FFFFFFF, 5, 0x0FFFFFFF,
                        0x0FFFFFFF, 0x0FFFFFFF)
    if struct.unpack_from("<8I", contents, fat1) != expected_entries:
        errors.append("fat32-fat-chain")

    data_sector = TEST_FAT32_RESERVED_SECTORS + 2 * TEST_FAT32_FAT_SECTORS

    def cluster(cluster_number: int) -> int:
        return base + (data_sector + cluster_number - 2) * TEST_DISK_SECTOR_BYTES

    root = contents[cluster(2):cluster(2) + TEST_DISK_SECTOR_BYTES]
    if not (root[32:43] == b"HELLO   TXT" and
            root[64:75] == b"CHAIN   BIN" and
            root[96:107] == b"DIR        "):
        errors.append("fat32-root-directory")
    if contents[cluster(3):cluster(3) + len(TEST_FAT32_HELLO)] != TEST_FAT32_HELLO:
        errors.append("fat32-hello")
    chain = (contents[cluster(4):cluster(4) + TEST_DISK_SECTOR_BYTES] +
             contents[cluster(5):cluster(5) +
                      TEST_FAT32_CHAIN_BYTES - TEST_DISK_SECTOR_BYTES])
    if chain != fat32_chain_pattern():
        errors.append("fat32-chain-file")
    directory = contents[cluster(6):cluster(6) + TEST_DISK_SECTOR_BYTES]
    if directory[64:75] != b"INNER   TXT":
        errors.append("fat32-subdirectory")
    if contents[cluster(7):cluster(7) + len(TEST_FAT32_INNER)] != TEST_FAT32_INNER:
        errors.append("fat32-inner")
    return errors


def prepare_test_disk(profile: str) -> pathlib.Path:
    disk = ROOT / "build" / profile / "test-disk.raw"
    prepare_test_disk_at(disk)
    return disk


def prepare_test_disk_at(disk: pathlib.Path,
                         doom_wad: pathlib.Path | None = None) -> None:
    disk.parent.mkdir(parents=True, exist_ok=True)
    contents = bytearray(TEST_DISK_BYTES)
    install_gpt_fixture(contents)
    install_fat32_fixture(contents)
    wad = doom_wad.read_bytes() if doom_wad is not None else None
    if wad is not None:
        install_doom_wad_fixture(contents, wad)
    for lba, seed in TEST_DISK_WITNESSES:
        start = lba * TEST_DISK_SECTOR_BYTES
        contents[start:start + TEST_DISK_SECTOR_BYTES] = test_disk_pattern(seed)
    scratch = TEST_DISK_SCRATCH_LBA * TEST_DISK_SECTOR_BYTES
    contents[scratch:scratch + TEST_DISK_SECTOR_BYTES] = bytes(
        TEST_DISK_SECTOR_BYTES)
    errors = gpt_fixture_errors(contents)
    if errors:
        raise RuntimeError("invalid generated GPT fixture: " + ", ".join(errors))
    errors = fat32_fixture_errors(contents)
    if errors:
        raise RuntimeError("invalid generated FAT32 fixture: " + ", ".join(errors))
    if wad is not None:
        errors = doom_wad_fixture_errors(contents, wad)
        if errors:
            raise RuntimeError("invalid generated DOOM WAD fixture: " +
                               ", ".join(errors))
    with disk.open("wb") as image:
        image.write(contents)


def prepare_ahci_test_disk(profile: str) -> pathlib.Path:
    disk = ROOT / "build" / profile / "test-ahci.raw"
    prepare_ahci_test_disk_at(disk)
    return disk


def prepare_ahci_test_disk_at(disk: pathlib.Path) -> None:
    disk.parent.mkdir(parents=True, exist_ok=True)
    with disk.open("wb") as image:
        image.truncate(TEST_AHCI_DISK_BYTES)
        image.seek(TEST_AHCI_TAG_LBA * TEST_AHCI_SECTOR_BYTES)
        image.write(ahci_fixture_tag())
        for lba, seed in TEST_AHCI_WITNESSES:
            image.seek(lba * TEST_AHCI_SECTOR_BYTES)
            image.write(bytes(
                (seed + offset * 37) & 0xFF
                for offset in range(TEST_AHCI_SECTOR_BYTES)
            ))


def fnv1a64(data: bytes) -> int:
    value = 14695981039346656037
    for byte in data:
        value ^= byte
        value = (value * 1099511628211) & ((1 << 64) - 1)
    return value


def ahci_fixture_tag() -> bytes:
    tag = bytearray(TEST_AHCI_SECTOR_BYTES)
    tag[0:32] = TEST_AHCI_TAG_MAGIC
    tag[32:48] = TEST_AHCI_TAG_IDENTITY
    struct.pack_into("<IIII", tag, 48,
                     TEST_AHCI_TAG_VERSION,
                     TEST_AHCI_TAG_HEADER_BYTES,
                     TEST_AHCI_TAG_WRITE_ALLOWED,
                     TEST_AHCI_SECTOR_BYTES)
    struct.pack_into("<QQIIQQBB", tag, 64,
                     TEST_AHCI_DISK_BYTES // TEST_AHCI_SECTOR_BYTES,
                     TEST_AHCI_SCRATCH_LBA,
                     TEST_AHCI_SCRATCH_SECTORS,
                     len(TEST_AHCI_WITNESSES),
                     TEST_AHCI_WITNESSES[0][0],
                     TEST_AHCI_WITNESSES[1][0],
                     TEST_AHCI_WITNESSES[0][1],
                     TEST_AHCI_WITNESSES[1][1])
    struct.pack_into("<Q", tag, TEST_AHCI_TAG_CHECKSUM_OFFSET,
                     fnv1a64(tag[:TEST_AHCI_TAG_CHECKSUM_OFFSET]))
    return bytes(tag)


def ahci_startup_rfis_valid(rfis: int, *, require_qemu_topology: bool) -> bool:
    """Validate the optional pre-command Register D2H FIS witness.

    QEMU's canonical ich9-ahci fixture is required to preserve its established
    0x34 witness. Other AHCI implementations may have processed the signature
    FIS before the guest installed PxFB, leaving the new receive area zeroed.
    Actual command completions are validated separately by the guest driver.
    """
    return rfis == 0x34 if require_qemu_topology else rfis in (0x00, 0x34)


def ahci_diagnostic_errors(
        text: str, *, require_qemu_topology: bool = True) -> list[str]:
    match = AHCI_DIAG.search(text)
    if not match:
        return ["valid driver.ahci diagnostic"]
    (major, minor, patch, pi_text, reported, implemented, active, sata, port,
     segment, bus, device, function, tag_version, scratch_lba, scratch_sectors,
     command, ssts, signature, tfd, rfis, s64a, original_bme,
     slot, prdtl, ci, sact,
     identify_prdbc, identify_sectors, identify_lba48, identify_status,
     read_count, read_first, read_second, read_prdbc, read_status,
     async_reads,
     msi, msix, msi_vector, msi_hits, msi_deliveries, boh) = match.groups()
    del minor, patch, tfd, boh
    pi = int(pi_text, 16)
    reported_n = int(reported)
    implemented_n = int(implemented)
    active_n = int(active)
    sata_n = int(sata)
    port_n = int(port)
    bdf = tuple(int(value, 16) for value in
                (segment, bus, device, function))
    tag_version_n = int(tag_version)
    scratch_lba_n = int(scratch_lba)
    scratch_sectors_n = int(scratch_sectors)
    command_n = int(command, 16)
    ssts_n = int(ssts, 16)
    signature_n = int(signature, 16)
    rfis_n = int(rfis, 16)
    original_bme_n = int(original_bme)
    slot_n = int(slot)
    prdtl_n = int(prdtl)
    ci_n = int(ci, 16)
    sact_n = int(sact, 16)
    identify_prdbc_n = int(identify_prdbc)
    identify_sectors_n = int(identify_sectors)
    identify_status_n = int(identify_status, 16)
    read_count_n = int(read_count)
    read_first_n = int(read_first)
    read_second_n = int(read_second)
    read_prdbc_n = int(read_prdbc)
    read_status_n = int(read_status, 16)
    async_reads_n = int(async_reads)
    msi_vector_n = int(msi_vector)
    msi_hits_n = int(msi_hits)
    msi_deliveries_n = int(msi_deliveries)
    errors: list[str] = []
    if int(major) != 1:
        errors.append(f"AHCI major version 1, got {major}")
    if not (1 <= reported_n <= 32):
        errors.append(f"AHCI reported port count 1..32, got {reported_n}")
    allowed = (1 << reported_n) - 1
    if not pi or pi & ~allowed or pi.bit_count() != implemented_n:
        errors.append("AHCI PI/implemented-port witness")
    if not (1 <= active_n <= implemented_n <= reported_n):
        errors.append("AHCI active-link witness")
    if not (0 <= sata_n <= active_n):
        errors.append("AHCI signature-classified device count")
    if active_n != 1 or port_n != 0:
        errors.append("AHCI deterministic fixture link witness")
    if not (0 <= port_n < reported_n) or not (pi & (1 << port_n)):
        errors.append("AHCI test port present in PI")
    if require_qemu_topology and bdf != (0, 0, 6, 0):
        errors.append(f"QEMU AHCI fixture BDF 0000:00:06.0, got "
                      f"{segment}:{bus}:{device}.{function}")
    if (tag_version_n != TEST_AHCI_TAG_VERSION or
            scratch_lba_n != TEST_AHCI_SCRATCH_LBA or
            scratch_sectors_n != TEST_AHCI_SCRATCH_SECTORS):
        errors.append("AHCI tagged fixture scratch policy")
    if command_n & ((1 << 0) | (1 << 4) | (1 << 14) | (1 << 15)):
        errors.append("AHCI command/FIS engines stopped")
    if (ssts_n & 0xF) != 3 or ((ssts_n >> 8) & 0xF) != 1:
        errors.append("AHCI test port active link state")
    if signature_n != 0x00000101 or sata_n != 1:
        errors.append("AHCI post-FIS ATA signature/count witness")
    if not ahci_startup_rfis_valid(
            rfis_n, require_qemu_topology=require_qemu_topology):
        errors.append("AHCI startup Register D2H FIS witness")
    if original_bme_n not in (0, 1):
        errors.append("AHCI original PCI bus-master state")
    if slot_n != 0 or prdtl_n != 0:
        errors.append("AHCI idle command-header witness")
    if ci_n != 0 or sact_n != 0:
        errors.append("AHCI idle command engine issued no command")
    if identify_prdbc_n != 512:
        errors.append("AHCI IDENTIFY PRDBC=512 witness")
    if identify_sectors_n != TEST_AHCI_DISK_BYTES // 512:
        errors.append("AHCI IDENTIFY fixture capacity")
    if identify_lba48 != "1":
        errors.append("AHCI IDENTIFY LBA48 capability")
    if (identify_status_n & 0x89) or not (identify_status_n & 0x40):
        errors.append("AHCI IDENTIFY successful ATA status")
    if read_count_n != len(TEST_AHCI_WITNESSES):
        errors.append("AHCI READ DMA EXT command count")
    expected_lbas = [lba for lba, _ in TEST_AHCI_WITNESSES]
    if [read_first_n, read_second_n] != expected_lbas:
        errors.append("AHCI READ DMA EXT fixture LBAs")
    if read_prdbc_n != TEST_AHCI_SECTOR_BYTES:
        errors.append("AHCI READ DMA EXT PRDBC")
    if (read_status_n & 0x89) or not (read_status_n & 0x40):
        errors.append("AHCI READ DMA EXT successful ATA status")
    if async_reads_n != 2:
        errors.append("AHCI async single-slot read/reuse witness")
    if msi != "1" or msix != "0":
        errors.append("QEMU ich9-ahci MSI-only capability witness")
    if not (64 <= msi_vector_n < 128):
        errors.append("AHCI MSI dynamic IRQ vector")
    expected_deliveries = (
        1 + len(TEST_AHCI_WITNESSES) + async_reads_n
    )
    if msi_deliveries_n != expected_deliveries:
        errors.append("AHCI real MSI per-command delivery witness")
    if msi_hits_n < msi_deliveries_n:
        errors.append("AHCI MSI handler hit count")
    return errors


def serial_record_errors(text: str) -> list[str]:
    """Detect MansonOS log records spliced into another runtime serial line."""
    lines = text.splitlines()
    try:
        runtime_start = lines.index("SELFTEST BEGIN")
    except ValueError:
        runtime_start = 0

    errors: list[str] = []
    for number, line in enumerate(lines[runtime_start:], runtime_start + 1):
        matches = list(LOG_PREFIX.finditer(line))
        if matches and (matches[0].start() != 0 or len(matches) != 1):
            errors.append(f"serial log record interleaving at line {number}: {line!r}")
    return errors


def loaded_pid(text: str, image: str) -> str | None:
    match = re.search(rf"ELF64 {re.escape(image)} pid=(\d+)\b", text)
    return match.group(1) if match else None


def process_reaped(text: str, pid: str | None) -> bool:
    return pid is not None and f"pid={pid} reaped" in text


def fault_probe_complete(text: str) -> bool:
    pid = loaded_pid(text, "fault_probe")
    return (pid is not None and f"pid={pid} fault probe" in text and
            f"pid={pid} fault vector=6" in text and process_reaped(text, pid))


def process_trace_missing(text: str, require_input_runtime: bool = False) -> list[str]:
    """Validate process relationships without depending on numeric PID allocation."""
    missing: list[str] = []
    init_pid = loaded_pid(text, "init")
    fault_pid = loaded_pid(text, "fault_probe")
    if init_pid is None:
        missing.append("loaded init process")
    if fault_pid is None:
        missing.append("loaded fault_probe process")
    elif not fault_probe_complete(text):
        missing.append("fault_probe fault/reap lifecycle")

    load_pairs = re.findall(r"ELF64 ([^ ]+) pid=(\d+)\b", text)
    loaded_by_pid = {pid: name for name, pid in load_pairs}
    spawn_pairs = re.findall(
        r"pid=(\d+) spawned child=(\d+) path=/([^ ]+) cpu=\d+", text)

    def children(parent: str | None, path: str) -> list[str]:
        if parent is None:
            return []
        return [child for ppid, child, child_path in spawn_pairs
                if ppid == parent and child_path == path]

    def lifecycle(parent: str | None, child: str, image: str, status: int) -> bool:
        if parent is None or loaded_by_pid.get(child) != image:
            return False
        if f"pid={child} exited status={status}" not in text:
            return False
        if not process_reaped(text, child):
            return False
        return re.search(
            rf"pid={re.escape(parent)} wait child={re.escape(child)} "
            rf"status={status} blocked=[01]", text) is not None

    init_hello = children(init_pid, "bin/hello")
    if len(init_hello) < 2:
        missing.append("init spawned both hello witnesses")
    elif any(not lifecycle(init_pid, child, "bin/hello", 42) for child in init_hello):
        missing.append("init/hello spawn-exit-reap-wait lifecycle")

    spin_children = children(init_pid, "bin/spin_probe")
    if not spin_children:
        missing.append("init spawned spin_probe")
    else:
        spin_pid = spin_children[0]
        if not lifecycle(init_pid, spin_pid, "bin/spin_probe", 77):
            missing.append("spin_probe exit/reap/wait lifecycle")
        spin_hello = children(spin_pid, "bin/hello")
        if not spin_hello or any(
                not lifecycle(spin_pid, child, "bin/hello", 42) for child in spin_hello):
            missing.append("spin_probe/hello preemption witness lifecycle")

    runtime_children = children(init_pid, "bin/doom_runtime_probe")
    if len(runtime_children) != 1 or not lifecycle(
            init_pid, runtime_children[0], "bin/doom_runtime_probe", 0):
        missing.append("doom_runtime_probe exit/reap/wait lifecycle")

    shell_children = children(init_pid, "bin/sh")
    if not shell_children:
        missing.append("init spawned userspace shell")
    else:
        shell_pid = shell_children[0]
        if not lifecycle(init_pid, shell_pid, "bin/sh", 0):
            missing.append("shell exit/reap/wait lifecycle")
        shell_hello = children(shell_pid, "bin/hello")
        if not shell_hello or any(
                not lifecycle(shell_pid, child, "bin/hello", 42) for child in shell_hello):
            missing.append("shell/hello spawn-exit-reap-wait lifecycle")
        if require_input_runtime:
            input_exit_children = children(shell_pid, "bin/input_exit_probe")
            if len(input_exit_children) != 1 or not lifecycle(
                    shell_pid, input_exit_children[0], "bin/input_exit_probe", 0):
                missing.append("input_exit_probe exit/reap/wait lifecycle")
            input_children = children(shell_pid, "bin/input_probe")
            if len(input_children) != 1 or not lifecycle(
                    shell_pid, input_children[0], "bin/input_probe", 0):
                missing.append("input_probe exit/reap/wait lifecycle")
            display_children = children(shell_pid, "bin/display_probe")
            if len(display_children) != 1 or not lifecycle(
                    shell_pid, display_children[0], "bin/display_probe", 0):
                missing.append("display_probe exit/reap/wait lifecycle")

    if init_pid is not None:
        if f"pid={init_pid} exited status=0" not in text or not process_reaped(text, init_pid):
            missing.append("init exit/reap lifecycle")
    return missing


def input_runtime_errors(text: str) -> list[str]:
    """Validate semantic delivery, exit cleanup, and legacy-route restoration."""
    errors: list[str] = []
    markers = (
        INPUT_OWNER_EXIT_WITNESS,
        "input_exit_probe: exit 0",
        "builtins: help ls exit; executables: /bin/*",
        INPUT_READY_WITNESS,
        INPUT_SEMANTIC_WITNESS,
        "input_probe: exit 0",
        "hello: exit 42",
    )
    positions = [text.find(marker) for marker in markers]
    if any(position < 0 for position in positions):
        for marker, position in zip(markers, positions):
            if position < 0:
                errors.append(f"native input runtime witness: {marker}")
    elif positions != sorted(positions):
        errors.append("native input runtime witness ordering")

    stats = INPUT_STATS.findall(text.replace("\r", ""))
    if len(stats) != 1:
        errors.append(f"expected one native input stats record, got {len(stats)}")
    else:
        events, pending, dropped = (int(value) for value in stats[0])
        if events < 4:
            errors.append("native input stats did not observe semantic stimulus")
        if pending != 0:
            errors.append(f"native input queue retained {pending} events")
        if dropped != 0:
            errors.append(f"native input queue dropped {dropped} events")
    return errors


def read_ppm(path: pathlib.Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    offset = 0

    def token() -> bytes:
        nonlocal offset
        while offset < len(data):
            if data[offset:offset + 1] == b"#":
                newline = data.find(b"\n", offset)
                if newline < 0:
                    raise ValueError("unterminated PPM comment")
                offset = newline + 1
            elif data[offset:offset + 1].isspace():
                offset += 1
            else:
                break
        start = offset
        while offset < len(data) and not data[offset:offset + 1].isspace():
            offset += 1
        if start == offset:
            raise ValueError("truncated PPM header")
        return data[start:offset]

    if token() != b"P6":
        raise ValueError("not a binary PPM")
    width = int(token())
    height = int(token())
    if int(token()) != 255 or width <= 0 or height <= 0:
        raise ValueError("unsupported PPM geometry")
    if offset >= len(data) or not data[offset:offset + 1].isspace():
        raise ValueError("missing PPM raster separator")
    offset += 1
    raster = data[offset:]
    if len(raster) != width * height * 3:
        raise ValueError("invalid PPM raster length")
    return width, height, raster


def display_pattern_errors(path: pathlib.Path) -> list[str]:
    try:
        width, height, raster = read_ppm(path)
    except (OSError, ValueError) as exc:
        return [f"display pattern screenshot: {exc}"]
    if width < 320 or height < 200:
        return [f"display pattern screenshot too small: {width}x{height}"]

    scale = min(width // 320, height // 200)
    origin_x = (width - 320 * scale) // 2
    origin_y = (height - 200 * scale) // 2

    def pixel(x: int, y: int) -> bytes:
        start = (y * width + x) * 3
        return raster[start:start + 3]

    def logical_pixel(x: int, y: int) -> bytes:
        return pixel(origin_x + x * scale + scale // 2,
                     origin_y + y * scale + scale // 2)

    samples = (
        (80, 50, b"\xff\x00\x00", "red"),
        (240, 50, b"\x00\xff\x00", "green"),
        (80, 150, b"\x00\x00\xff", "blue"),
        (240, 150, b"\xff\xff\xff", "white"),
    )
    errors = [f"display pattern {name} quadrant"
              for x, y, expected, name in samples
              if logical_pixel(x, y) != expected]
    if origin_x or origin_y:
        for x, y in ((0, 0), (width - 1, height - 1)):
            if pixel(x, y) != b"\x00\x00\x00":
                errors.append("display pattern black border")
                break
    return errors


def doom_frame_errors(path: pathlib.Path) -> list[str]:
    """Reject blank/test-pattern scanout while allowing any real Doom frame."""
    try:
        width, height, raster = read_ppm(path)
    except (OSError, ValueError) as exc:
        return [f"Doom screenshot: {exc}"]
    if width < 320 or height < 200:
        return [f"Doom screenshot too small: {width}x{height}"]
    scale = min(width // 320, height // 200)
    origin_x = (width - 320 * scale) // 2
    origin_y = (height - 200 * scale) // 2
    colors: set[bytes] = set()
    transitions = 0
    nonblack = 0
    previous = b""
    for logical_y in range(0, 200, 2):
        y = origin_y + logical_y * scale + scale // 2
        for logical_x in range(0, 320, 2):
            x = origin_x + logical_x * scale + scale // 2
            offset = (y * width + x) * 3
            pixel = raster[offset:offset + 3]
            colors.add(pixel)
            if pixel != b"\0\0\0": nonblack += 1
            if previous and pixel != previous: transitions += 1
            previous = pixel
    errors: list[str] = []
    if len(colors) < 32:
        errors.append(f"Doom screenshot color diversity ({len(colors)})")
    if nonblack < 4000:
        errors.append(f"Doom screenshot nonblack coverage ({nonblack})")
    if transitions < 1000:
        errors.append(f"Doom screenshot spatial detail ({transitions})")
    return errors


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


def run_vm(profile: str, accel: str, timeout: float) -> tuple[int, str]:
    test_disk = prepare_test_disk(profile)
    ahci_test_disk = prepare_ahci_test_disk(profile)
    env = os.environ.copy()
    env["MANSON_QEMU_DISK"] = str(test_disk)
    env["MANSON_QEMU_AHCI_DISK"] = str(ahci_test_disk)
    hmp_path = ROOT / "build" / profile / "test-hmp.sock"
    hmp_path.unlink(missing_ok=True)
    cmd = [sys.executable, str(ROOT / "tools/qemu.py"), "--profile", profile,
           "--accel", accel, "--headless", "--hmp-socket", str(hmp_path)]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, env=env)
    assert proc.stdin and proc.stdout
    hmp = hmp_connect(hmp_path, proc)
    output = bytearray()
    screenshot = ROOT / "build" / profile / "test-screen.ppm"
    display_pattern = ROOT / "build" / profile / "display-pattern.ppm"
    screenshot.unlink(missing_ok=True)
    display_pattern.unlink(missing_ok=True)
    shell_keys_sent = shutdown_sent = False
    shell_stage = 0
    deadline = time.monotonic() + timeout
    eof = False
    while proc.poll() is None and time.monotonic() < deadline:
        ready, _, _ = select.select([proc.stdout], [], [], 0.2)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                eof = True
                break
            output.extend(chunk)
            sys.stdout.buffer.write(chunk); sys.stdout.buffer.flush()
        text = output.decode("utf-8", errors="replace")
        shell_ready = (f"{QEMU_TEST_SUMMARY}\r\n" in text and
                       "USERSPACE spawn/wait child exit=42 ok" in text and
                       "USERSPACE timer preemption spin/witness ok" in text and
                       "MANSON userspace shell\r\n" in text and
                       "manson$ " in text and fault_probe_complete(text))
        if shell_stage == 0 and shell_ready:
            proc.stdin.write(b"input_exit_probe\n")
            proc.stdin.flush()
            shell_stage = 1
        elif (shell_stage == 1 and
              INPUT_OWNER_EXIT_WITNESS in text and
              "input_exit_probe: exit 0\r\n" in text and
              text.count("manson$ ") >= 2):
            hmp_send_keys(hmp, ("h", "e", "l", "p", "ret"))
            shell_stage = 2
        elif (shell_stage == 2 and
              "builtins: help ls exit; executables: /bin/*\r\n" in text and
              text.count("manson$ ") >= 3):
            proc.stdin.write(b"input_probe\n")
            proc.stdin.flush()
            shell_stage = 3
        elif shell_stage == 3 and INPUT_READY_WITNESS in text:
            hmp_send_keys(hmp, ("a", "shift"))
            shell_stage = 4
        elif (shell_stage == 4 and
              INPUT_SEMANTIC_WITNESS in text and
              "input_probe: exit 0\r\n" in text and
              text.count("manson$ ") >= 4):
            proc.stdin.write(b"display_probe\n")
            proc.stdin.flush()
            shell_stage = 5
        elif shell_stage == 5 and DISPLAY_PATTERN_WITNESS in text:
            hmp_command(hmp, f"screendump {display_pattern}")
            shell_stage = 6
        elif (shell_stage == 6 and DISPLAY_RELEASE_WITNESS in text and
              DISPLAY_EXIT_WITNESS in text and
              "display_probe: exit 0\r\n" in text and
              text.count("manson$ ") >= 5):
            hmp_command(hmp, f"screendump {screenshot}")
            time.sleep(0.15)
            hmp_send_keys(hmp, ("l", "s", "ret"))
            shell_stage = 7
        elif (shell_stage == 7 and
              all(f"{path}\r\n" in text for path in SHELL_PATHS) and
              text.count("manson$ ") >= 6):
            hmp_send_keys(hmp, ("h", "e", "l", "l", "o", "ret"))
            shell_stage = 8
        elif (shell_stage == 8 and
              "hello: exit 42\r\n" in text and
              text.count("manson$ ") >= 7):
            hmp_send_keys(hmp, ("n", "o", "s", "u", "c", "h", "ret"))
            shell_stage = 9
        elif (shell_stage == 9 and
              "sh: command not found: nosuch\r\n" in text and
              text.count("manson$ ") >= 8):
            hmp_send_keys(hmp, ("e", "x", "i", "t", "ret"))
            shell_stage = 10
            shell_keys_sent = True
        init_pid = loaded_pid(text, "init")
        kernel_ready = ("MANSON kernel monitor\r\n" in text and
                        "USERSPACE shell exited status=0" in text and
                        process_reaped(text, init_pid))
        if shell_keys_sent and kernel_ready and not shutdown_sent:
            proc.stdin.write(
                b"uptime\nls\nstats\ndevices\nvolumes\nshutdown\n")
            proc.stdin.flush()
            shutdown_sent = True
    if proc.poll() is None:
        if eof:
            try: proc.wait(timeout=2)
            except subprocess.TimeoutExpired: proc.kill(); proc.wait()
        else:
            proc.kill(); proc.wait()
            output.extend(b"\nRUNNER TIMEOUT\n")
    while True:
        chunk = proc.stdout.read(4096)
        if not chunk: break
        output.extend(chunk)
    hmp.close()
    hmp_path.unlink(missing_ok=True)
    return proc.returncode, output.decode("utf-8", errors="replace").replace("\r", "")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--profile", default="release")
    parser.add_argument("--accel", default=os.environ.get("ACCEL", "tcg"))
    parser.add_argument("--timeout", type=float, default=180)
    args = parser.parse_args()
    code, text = run_vm(args.profile, args.accel, args.timeout)
    log = ROOT / "build" / args.profile / "test-serial.log"
    log.write_text(text, encoding="utf-8")

    cpu_text = os.environ.get("MANSON_QEMU_CPUS", "8")
    try:
        cpus = int(cpu_text, 10)
    except ValueError:
        raise SystemExit(f"invalid MANSON_QEMU_CPUS={cpu_text!r}; expected integer 1..64")
    if cpus < 1 or cpus > 64:
        raise SystemExit(f"invalid MANSON_QEMU_CPUS={cpus}; expected 1..64")

    required = [
        "MansonOS Performance Core", "framebuffer=yes", QEMU_TEST_SUMMARY,
        "TEST arch.smp_topology PASS", "TEST boot.hhdm_range PASS",
        "TEST memory.pmm PASS", "TEST memory.heap PASS", "TEST memory.vmm PASS",
        "TEST memory.mmio PASS",
        "TEST memory.dma PASS",
        "TEST arch.ist_paranoid PASS", "TEST arch.ioapic PASS",
        "INFO  input: ps2 mouse=ready",
        "TEST interrupt.dynamic PASS",
        "TEST-DIAG arch.ioapic source=madt", "TEST vfs.initramfs PASS",
        "TEST vfs.pathname PASS", "TEST-DIAG vfs.pathname interior_nul=rejected bounded_name=ok",
        "TEST memory.address_space PASS", "TEST process.elf_overlap PASS",
        "TEST process.file_random_access PASS",
        "TEST-DIAG process.file_random_access size=ok read_at=ok "
        "cursor=preserved user_range=checked",
        "TEST process.vm PASS",
        "TEST-DIAG process.vm anonymous=rw-nx zero=ok exact_release=ok "
        "reuse=ok regions=16 exit_cleanup=ok",
        "TEST display.owner PASS",
        "TEST-DIAG display.owner exclusive=ok cleanup=ok "
        "surface=320x200 format=xrgb8888",
        "TEST-DIAG process.elf_overlap shared_page=ok permissions=rx wx_conflict=rejected",
        "TEST-DIAG process.user_copy writable=ok cross_page=ok "
        "unmapped=rejected overflow=rejected", "TEST process.user_copy PASS",
        "TEST scheduler.guard_stack PASS",
        "TEST memory.heap_remote PASS", "TEST ring.spsc PASS",
        "TEST-DIAG input.queue fifo=ok press_release=ok modifiers=ok "
        "overflow=drop-new dropped=1 wrap=ok", "TEST input.queue PASS",
        "TEST-DIAG input.ps2_set1 press_release=ok modifiers=ok "
        "dual_shift=ok e0=ok text=preserved", "TEST input.ps2_set1 PASS",
        "TEST-DIAG input.ps2_mouse packet=3byte sync=ok motion=relative "
        "buttons=3 overflow=drop-motion", "TEST input.ps2_mouse PASS",
        "TEST-DIAG input.owner exclusive=ok second=rejected cleanup=ok "
        "stale=closed routing=exclusive", "TEST input.owner PASS",
        "INPUT-STATS events=",
        "TEST ring.mpmc PASS",
        "TEST scheduler.per_cpu PASS", "TEST scheduler.steal PASS",
        "TEST scheduler.park_unpark PASS",
        "TEST input.blocking PASS",
        "TEST-DIAG input.syscall acquire=12 read=13 release=14 poll=24 "
        "event_size=20 max_batch=8 reserved=zero bounds=ok",
        "TEST input.syscall PASS",
        "TEST scheduler.sleep PASS",
        "TEST driver.completion PASS",
        "TEST scheduler.policy PASS",
        "TEST timer.event PASS", "TEST arch.pci_config PASS",
        "TEST-DIAG arch.pci_config backend=ecam", "TEST pci.driver_substrate PASS",
        "TEST pci.msix PASS",
        "TEST pci.msi PASS",
        "TEST driver.virtio_rng PASS",
        "TEST-DIAG driver.virtio_rng bytes=",
        "requests=5 peak_outstanding=4 batch=4 recycle=ok",
        "irq=1 reset=ok",
        "TEST block.core PASS", "TEST block.registry PASS",
        "TEST volume.registry PASS", "TEST gpt.parser PASS",
        "TEST fat32.parser PASS", "TEST fat32.read PASS", "TEST fat32.write PASS",
        "TEST driver.virtio_blk PASS",
        "TEST-DIAG driver.virtio_blk capacity=131072 reads=3 writes=1 "
        "flush=1 witnesses=ok readback=ok irq=1 reset=ok",
        "TEST block.virtio PASS",
        "TEST-DIAG block.virtio capacity=131072 sector=512 "
        "read=ok write=ok flush=ok readback=ok",
        "TEST driver.ahci PASS",
        "TEST block.ahci PASS",
        "TEST-DIAG block.ahci capacity=8192 sector=512 "
        "read=ok reads=2 write=ok writes=1 "
        "flush=ok flushes=1 readback=ok "
        "wait=ok poll=ok depth=1 bounded=ok "
        "ro=0 flush_supported=1 witnesses=ok irq=4 fixture=tagged "
        "tag_version=1 scratch=10+1 close=ok",
        "TEST block.publication PASS",
        "TEST fat32.vfs PASS",
        "TEST-DIAG fat32.parser bpb=validated sector=512",
        "TEST-DIAG fat32.read directory=ok short83=ok multicluster=ok",
        "TEST-DIAG fat32.alloc free=10 mirrored=2 highbits=preserved "
        "full=bounded mismatch=rejected link=5->10",
        "TEST-DIAG fat32.recovery tail_slack=accepted reuse=10 no_realloc=ok",
        "TEST-DIAG fat32.failure mirror_partial=fail-closed "
        "noflush=rejected flush_error=fail-closed holes=rejected "
        "overflow=rejected",
        "TEST-DIAG fat32.write inplace=ok cross_cluster=ok tail_append=ok "
        "dirent_size=2049 allocation_extend=multi_cluster clusters=2 max_alloc=8 "
        "rmw=preserved flush=1 ro=rejected",
        "fat32: mounted volume=", "namespace=/disk",
        "TEST-DIAG fat32.vfs namespace=/disk hello=ok chain=700 subdir=ok",
        "TEST-DIAG pci.driver_substrate write=ok", "TEST pci.virtio PASS",
        "vfs: initramfs mounted files=10", "/init ", "/bin/display_probe ",
        "/bin/doom_runtime_probe ",
        "/bin/fault_probe ", "/bin/hello ", "/bin/input_exit_probe ", "/bin/input_probe ",
        "/bin/sh ", "/bin/spin_probe ", f"STATS cpus={cpus}", "uptime=",
        "ELF64 init pid=", "ELF64 fault_probe pid=", "ELF64 bin/hello pid=",
        "ELF64 bin/spin_probe pid=", "ELF64 bin/sh pid=",
        "ELF64 bin/input_exit_probe pid=", "ELF64 bin/input_probe pid=",
        "ELF64 bin/display_probe pid=",
        "ELF64 bin/doom_runtime_probe pid=",
        "USERSPACE hello from ring3 via native syscall",
        "USERSPACE fs open/read/close ok", "USERSPACE FAT32 disk read ok",
        "USERSPACE FAT32 disk write/reopen/readback ok",
        "USERSPACE FAT32 tail append/reopen/readback ok",
        "USERSPACE FAT32 one-cluster allocation/reopen/readback ok",
        "USERSPACE FAT32 multi-cluster allocation/reopen/readback ok",
        "USERSPACE spawn/wait child exit=42 ok",
        "hello from MansonOS userspace", "USERSPACE sleep start", "USERSPACE sleep done",
        "USERSPACE sleep blocking/witness ok", "PREEMPT spin start", "PREEMPT spin done",
        "USERSPACE timer preemption spin/witness ok",
        "USERSPACE DOOM-RUNTIME clock=ok sleep=ok",
        "USERSPACE DOOM-RUNTIME file_size=ok read_at=ok cursor=preserved",
        "USERSPACE DOOM-RUNTIME vm=ok zero=ok rw=ok release=ok",
        INPUT_OWNER_EXIT_WITNESS, INPUT_READY_WITNESS, INPUT_SEMANTIC_WITNESS,
        "input_exit_probe: exit 0", "input_probe: exit 0",
        DISPLAY_PATTERN_WITNESS, DISPLAY_RELEASE_WITNESS, DISPLAY_EXIT_WITNESS,
        "display_probe: exit 0",
        "MANSON userspace shell", "type 'help' for commands", "manson$ ",
        "builtins: help ls exit; executables: /bin/*", "hello: exit 42",
        "sh: command not found: nosuch", "logout", "USERSPACE shell exited status=0",
        "MANSON kernel monitor", "syscalls=",
    ] + [f"cpu{i} lapic=" for i in range(cpus)]
    required.append(
        "TEST-DIAG input.blocking " +
        ("wake_before_park=ok cross_cpu=1 " if cpus > 1 else
         "wake_before_park=na cross_cpu=0 ") +
        ("spurious=ok " if cpus > 1 else "spurious=na ") +
        "teardown_wake=ok lost=0 duplicate=0 polling=none")
    memory = os.environ.get("MANSON_QEMU_MEMORY", "2G").strip().upper()
    match_memory = re.fullmatch(r"([0-9]+)([KMGT]?)", memory)
    if match_memory:
        scale = {"": 1, "K": 1024, "M": 1024**2, "G": 1024**3, "T": 1024**4}
        memory_bytes = int(match_memory.group(1)) * scale[match_memory.group(2)]
        if memory_bytes > 4 * 1024**3:
            required.append("TEST-DIAG memory.pmm_range")
            required.append("highmem=tested")

    missing = [item for item in required if item not in text]
    missing.extend(platform_result_errors(text, "qemu"))
    missing.extend(ahci_diagnostic_errors(text))
    missing.extend(block_ahci_diagnostic_errors(text))
    missing.extend(block_publication_diagnostic_errors(
        text, expected_virtio=1, expected_ahci=1, expected_gpt=2))
    missing.extend(qemu_block_inventory_errors(text))
    missing.extend(qemu_volume_inventory_errors(text))
    missing.extend(process_trace_missing(text, require_input_runtime=True))
    missing.extend(input_runtime_errors(text))
    missing.extend(serial_record_errors(text))
    for path in SHELL_PATHS:
        if f"{path}\n" not in text:
            missing.append(f"userspace shell ls entry {path}")
    if "sleep_ns=20000000 blocked=1" not in text:
        missing.append("SLEEP_NS performed a physical scheduler block")

    spin_start = text.find("PREEMPT spin start")
    witness = text.find("hello from MansonOS userspace", spin_start + 1)
    spin_done = text.find("PREEMPT spin done", spin_start + 1)
    if not (spin_start >= 0 and spin_start < witness < spin_done):
        missing.append("timer preemption ordering: spin start < witness < spin done")
    sleep_start = text.find("USERSPACE sleep start")
    sleep_witness = text.find("hello from MansonOS userspace", sleep_start + 1)
    sleep_done = text.find("USERSPACE sleep done", sleep_start + 1)
    if not (sleep_start >= 0 and sleep_start < sleep_witness < sleep_done):
        missing.append("blocking sleep ordering: sleep start < witness < sleep done")
    match = re.search(r"preemptions=(\d+)", text)
    if not match or int(match.group(1)) == 0:
        missing.append("nonzero scheduler preemptions")

    screenshot = ROOT / "build" / args.profile / "test-screen.ppm"
    if not screenshot.exists() or screenshot.stat().st_size < 1024 or screenshot.read_bytes()[:2] != b"P6":
        missing.append("valid framebuffer screendump")
    pattern = ROOT / "build" / args.profile / "display-pattern.ppm"
    missing.extend(display_pattern_errors(pattern))
    if code != 33:
        missing.append(f"QEMU exit code 33 expected, got {code}")
    if missing:
        print("\nINTEGRATION FAIL", file=sys.stderr)
        for item in missing: print(f"  missing: {item}", file=sys.stderr)
        print("\n--- serial tail ---\n" + text[-8000:], file=sys.stderr)
        return 1
    print("TEST userspace.fs_syscalls PASS")
    print("TEST userspace.fat32 PASS")
    print("TEST userspace.spawn_wait PASS")
    print("TEST userspace.sleep PASS")
    print("TEST userspace.console_shell PASS")
    print("TEST userspace.shell_exec PASS")
    print("TEST userspace.preempt PASS")
    print("TEST userspace.input_semantic PASS")
    print("TEST userspace.input_exit_cleanup PASS")
    print("TEST serial.record_atomicity PASS")
    print("\nINTEGRATION PASS: boot/SMP/memory/heap/VMM/VFS/FAT32/ring/scheduler/timer/PCI/userspace-preempt-shell/monitor")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
