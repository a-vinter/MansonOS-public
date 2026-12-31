#!/usr/bin/env python3
"""Host-only regression tests for platform applicability policy."""

from __future__ import annotations

import unittest
import pathlib
import struct
import tempfile
import uuid
import zlib

from platform_validation import SELFTEST_NAMES, VIRTIO_TESTS, platform_result_errors
from test import (TEST_AHCI_DISK_BYTES, TEST_AHCI_SECTOR_BYTES,
                  TEST_AHCI_TAG_CHECKSUM_OFFSET, TEST_AHCI_TAG_LBA,
                  TEST_AHCI_TAG_MAGIC, TEST_AHCI_WITNESSES,
                  TEST_DISK_BYTES, TEST_DISK_SECTOR_BYTES,
                  TEST_DISK_SCRATCH_LBA, TEST_DISK_WITNESSES,
                  TEST_GPT_ENTRY_BYTES, TEST_GPT_PARTITIONS,
                  TEST_GPT_PARTITION_TYPE,
                  ahci_fixture_tag, ahci_startup_rfis_valid, fnv1a64,
                  doom_frame_errors, doom_wad_fixture_errors,
                  fat32_fixture_errors, gpt_fixture_errors, install_gpt_fixture,
                  prepare_ahci_test_disk_at, prepare_test_disk_at,
                  block_publication_diagnostic_errors,
                  display_pattern_errors,
                  input_runtime_errors,
                  qemu_block_inventory_errors, qemu_volume_inventory_errors,
                  serial_record_errors, test_disk_pattern)


def refresh_primary_gpt(image: bytearray, *, entries_changed: bool) -> None:
    header_offset = TEST_DISK_SECTOR_BYTES
    header_size = struct.unpack_from("<I", image, header_offset + 12)[0]
    entries_lba, entry_count, entry_size = struct.unpack_from(
        "<QII", image, header_offset + 72)
    if entries_changed:
        start = entries_lba * TEST_DISK_SECTOR_BYTES
        length = entry_count * entry_size
        struct.pack_into("<I", image, header_offset + 88,
                         zlib.crc32(image[start:start + length]))
    struct.pack_into("<I", image, header_offset + 16, 0)
    struct.pack_into("<I", image, header_offset + 16,
                     zlib.crc32(image[header_offset:
                                         header_offset + header_size]))


def test_gpt_image() -> bytearray:
    image = bytearray(TEST_DISK_BYTES)
    install_gpt_fixture(image)
    return image


def serial_results(overrides: dict[str, str] | None = None,
                   summary_skips: int | None = None) -> str:
    statuses = {name: "PASS" for name in SELFTEST_NAMES}
    statuses.update(overrides or {})
    skipped = sum(status == "SKIP" for status in statuses.values())
    if summary_skips is not None:
        skipped = summary_skips
    lines = [f"TEST {name} {statuses[name]}" for name in sorted(statuses)]
    lines.append(f"TEST RESULT PASS failures=0 skipped={skipped}")
    return "\n".join(lines) + "\n"


class PlatformValidationTests(unittest.TestCase):
    def test_qemu_all_pass(self) -> None:
        self.assertEqual(platform_result_errors(serial_results(), "qemu"), [])

    def test_qemu_rejects_hardware_skip(self) -> None:
        errors = platform_result_errors(
            serial_results({"pci.msix": "SKIP"}), "qemu")
        self.assertTrue(any("unexpectedly skipped" in error for error in errors))

    def test_virtualbox_accepts_absent_virtio_and_msix(self) -> None:
        skips = {name: "SKIP" for name in VIRTIO_TESTS | {"pci.msix"}}
        self.assertEqual(
            platform_result_errors(serial_results(skips), "virtualbox"), [])

    def test_virtualbox_accepts_present_virtio(self) -> None:
        self.assertEqual(
            platform_result_errors(serial_results(), "virtualbox"), [])

    def test_virtualbox_accepts_absent_fat32_fixture(self) -> None:
        skips = {name: "SKIP" for name in
                 VIRTIO_TESTS | {"pci.msix", "fat32.vfs"}}
        self.assertEqual(
            platform_result_errors(serial_results(skips), "virtualbox"), [])

    def test_virtualbox_rejects_partial_virtio(self) -> None:
        errors = platform_result_errors(
            serial_results({"pci.virtio": "SKIP"}), "virtualbox")
        self.assertTrue(any("inconsistent" in error for error in errors))

    def test_virtualbox_rejects_core_skip(self) -> None:
        errors = platform_result_errors(
            serial_results({"memory.pmm": "SKIP"}), "virtualbox")
        self.assertTrue(any("unexpectedly skipped" in error for error in errors))

    def test_summary_count_must_match(self) -> None:
        errors = platform_result_errors(serial_results(summary_skips=1), "qemu")
        self.assertTrue(any("observed" in error for error in errors))

    def test_serial_interleaving_oracle(self) -> None:
        clean = ("SELFTEST BEGIN\n"
                 "[000001.000002] [cpu1] INFO  test: intact\n")
        spliced = ("SELFTEST BEGIN\n"
                   "manson$ [000001.000002] [cpu1] INFO  test: spliced\n")
        self.assertEqual(serial_record_errors(clean), [])
        self.assertTrue(serial_record_errors(spliced))

    def test_native_input_runtime_oracle(self) -> None:
        valid = (
            "USERSPACE INPUT owner-exit acquired release=implicit\n"
            "input_exit_probe: exit 0\n"
            "builtins: help ls exit; executables: /bin/*\n"
            "USERSPACE INPUT semantic ready blocking=1\n"
            "USERSPACE INPUT semantic code=ok state=ok modifiers=ok release=ok\n"
            "input_probe: exit 0\n"
            "hello: exit 42\n"
            "INPUT-STATS events=120 pending=0 dropped=0\n"
        )
        self.assertEqual(input_runtime_errors(valid), [])
        self.assertTrue(input_runtime_errors(valid.replace(
            "code=ok state=ok modifiers=ok", "code=bad state=ok modifiers=ok")))
        self.assertTrue(input_runtime_errors(valid.replace(
            "pending=0 dropped=0", "pending=1 dropped=0")))
        self.assertTrue(input_runtime_errors(valid.replace(
            "input_exit_probe: exit 0\n", "")))

    def test_display_pattern_oracle(self) -> None:
        width, height = 640, 480
        raster = bytearray(width * height * 3)
        scale = min(width // 320, height // 200)
        origin_x = (width - 320 * scale) // 2
        origin_y = (height - 200 * scale) // 2
        colors = (b"\xff\x00\x00", b"\x00\xff\x00",
                  b"\x00\x00\xff", b"\xff\xff\xff")
        for y in range(200):
            for x in range(320):
                quadrant = (2 if y >= 100 else 0) + (1 if x >= 160 else 0)
                for repeat_y in range(scale):
                    for repeat_x in range(scale):
                        px = origin_x + x * scale + repeat_x
                        py = origin_y + y * scale + repeat_y
                        offset = (py * width + px) * 3
                        raster[offset:offset + 3] = colors[quadrant]
        with tempfile.TemporaryDirectory() as directory:
            image = pathlib.Path(directory) / "pattern.ppm"
            image.write_bytes(
                f"P6\n{width} {height}\n255\n".encode() + raster)
            self.assertEqual(display_pattern_errors(image), [])
            corrupt = ((origin_y + 50 * scale + scale // 2) * width +
                       origin_x + 80 * scale + scale // 2) * 3
            raster[corrupt] = 0
            image.write_bytes(
                f"P6\n{width} {height}\n255\n".encode() + raster)
            self.assertTrue(display_pattern_errors(image))

    def test_doom_fixture_and_screenshot_oracles(self) -> None:
        wad = b"IWAD" + struct.pack("<II", 1, 12) + bytes(16)
        with tempfile.TemporaryDirectory() as directory:
            disk = pathlib.Path(directory) / "doom.raw"
            wad_path = pathlib.Path(directory) / "doom1.wad"
            wad_path.write_bytes(wad)
            prepare_test_disk_at(disk, wad_path)
            contents = disk.read_bytes()
            self.assertEqual(doom_wad_fixture_errors(contents, wad), [])

            width, height = 320, 200
            raster = bytearray(width * height * 3)
            for y in range(height):
                for x in range(width):
                    offset = (y * width + x) * 3
                    raster[offset:offset + 3] = bytes(
                        ((x * 3 + y) & 0xff, (x + y * 5) & 0xff,
                         (x * 7 + y * 11) & 0xff))
            screenshot = pathlib.Path(directory) / "doom.ppm"
            screenshot.write_bytes(b"P6\n320 200\n255\n" + raster)
            self.assertEqual(doom_frame_errors(screenshot), [])
            screenshot.write_bytes(b"P6\n320 200\n255\n" + bytes(len(raster)))
            self.assertTrue(doom_frame_errors(screenshot))

    def test_ahci_fixture_image_layout(self) -> None:
        tag = ahci_fixture_tag()
        self.assertEqual(len(tag), TEST_AHCI_SECTOR_BYTES)
        self.assertEqual(tag[:32], TEST_AHCI_TAG_MAGIC)
        expected_checksum = int.from_bytes(
            tag[TEST_AHCI_TAG_CHECKSUM_OFFSET:
                TEST_AHCI_TAG_CHECKSUM_OFFSET + 8], "little")
        self.assertEqual(
            expected_checksum,
            fnv1a64(tag[:TEST_AHCI_TAG_CHECKSUM_OFFSET]))
        self.assertFalse(any(tag[120:]))

        modified = bytearray(tag)
        modified[72] ^= 1
        self.assertNotEqual(
            expected_checksum,
            fnv1a64(modified[:TEST_AHCI_TAG_CHECKSUM_OFFSET]))

        with tempfile.TemporaryDirectory() as directory:
            image = pathlib.Path(directory) / "fixture.raw"
            prepare_ahci_test_disk_at(image)
            contents = image.read_bytes()
            self.assertEqual(len(contents), TEST_AHCI_DISK_BYTES)
            tag_start = TEST_AHCI_TAG_LBA * TEST_AHCI_SECTOR_BYTES
            self.assertEqual(
                contents[tag_start:tag_start + TEST_AHCI_SECTOR_BYTES], tag)
            for lba, seed in TEST_AHCI_WITNESSES:
                start = lba * TEST_AHCI_SECTOR_BYTES
                self.assertEqual(
                    contents[start:start + TEST_AHCI_SECTOR_BYTES],
                    test_disk_pattern(seed))

    def test_virtio_gpt_fixture_image_layout(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            image_path = pathlib.Path(directory) / "virtio-gpt.raw"
            prepare_test_disk_at(image_path)
            contents = image_path.read_bytes()
        self.assertEqual(len(contents), TEST_DISK_BYTES)
        self.assertEqual(gpt_fixture_errors(contents), [])
        self.assertEqual(fat32_fixture_errors(contents), [])
        for lba, seed in TEST_DISK_WITNESSES:
            start = lba * TEST_DISK_SECTOR_BYTES
            self.assertEqual(contents[start:start + TEST_DISK_SECTOR_BYTES],
                             test_disk_pattern(seed))
        scratch = TEST_DISK_SCRATCH_LBA * TEST_DISK_SECTOR_BYTES
        self.assertFalse(any(contents[scratch:scratch + TEST_DISK_SECTOR_BYTES]))

        mutable = bytearray(contents)
        fat_start = TEST_GPT_PARTITIONS[0][0] * TEST_DISK_SECTOR_BYTES
        mutable[fat_start + 510] = 0
        self.assertIn("fat32-signature", fat32_fixture_errors(mutable))

    def test_gpt_fixture_negative_cases(self) -> None:
        cases: list[tuple[str, bytearray]] = []

        bad_pmbr = test_gpt_image()
        bad_pmbr[446 + 4] = 0
        cases.append(("protective-mbr", bad_pmbr))

        bad_signature = test_gpt_image()
        bad_signature[TEST_DISK_SECTOR_BYTES] = ord("X")
        cases.append(("header-signature", bad_signature))

        bad_header_crc = test_gpt_image()
        bad_header_crc[TEST_DISK_SECTOR_BYTES + 16] ^= 1
        cases.append(("header-crc", bad_header_crc))

        bad_entries_crc = test_gpt_image()
        bad_entries_crc[2 * TEST_DISK_SECTOR_BYTES] ^= 1
        cases.append(("entry-crc", bad_entries_crc))

        overflow = test_gpt_image()
        struct.pack_into("<Q", overflow, TEST_DISK_SECTOR_BYTES + 72,
                         (1 << 64) - 1)
        refresh_primary_gpt(overflow, entries_changed=False)
        cases.append(("entry-range", overflow))

        outside_usable = test_gpt_image()
        struct.pack_into("<QQ", outside_usable,
                         2 * TEST_DISK_SECTOR_BYTES + 32, 33, 40)
        refresh_primary_gpt(outside_usable, entries_changed=True)
        cases.append(("partition-range", outside_usable))

        outside_disk = test_gpt_image()
        disk_sectors = TEST_DISK_BYTES // TEST_DISK_SECTOR_BYTES
        struct.pack_into("<QQ", outside_disk,
                         2 * TEST_DISK_SECTOR_BYTES + 32,
                         disk_sectors, disk_sectors)
        refresh_primary_gpt(outside_disk, entries_changed=True)
        cases.append(("partition-range", outside_disk))

        overlap = test_gpt_image()
        second = 2 * TEST_DISK_SECTOR_BYTES + TEST_GPT_ENTRY_BYTES
        struct.pack_into("<QQ", overlap, second + 32, 2050, 4095)
        refresh_primary_gpt(overlap, entries_changed=True)
        cases.append(("partition-overlap", overlap))

        duplicate = test_gpt_image()
        first = 2 * TEST_DISK_SECTOR_BYTES
        duplicate[second + 16:second + 32] = duplicate[first + 16:first + 32]
        refresh_primary_gpt(duplicate, entries_changed=True)
        cases.append(("partition-duplicate-guid", duplicate))

        too_many = test_gpt_image()
        table = 2 * TEST_DISK_SECTOR_BYTES
        too_many[table:table + 128 * TEST_GPT_ENTRY_BYTES] = bytes(
            128 * TEST_GPT_ENTRY_BYTES)
        type_guid = uuid.UUID(TEST_GPT_PARTITION_TYPE).bytes_le
        for index in range(64):
            entry = table + index * TEST_GPT_ENTRY_BYTES
            too_many[entry:entry + 16] = type_guid
            too_many[entry + 16:entry + 32] = uuid.UUID(int=index + 1).bytes_le
            struct.pack_into("<QQ", too_many, entry + 32,
                             100 + index, 100 + index)
        refresh_primary_gpt(too_many, entries_changed=True)
        cases.append(("partition-capacity", too_many))

        for expected, image in cases:
            with self.subTest(expected=expected):
                self.assertIn(expected, gpt_fixture_errors(image))

        unused = test_gpt_image()
        unused_entry = 2 * TEST_DISK_SECTOR_BYTES + 2 * TEST_GPT_ENTRY_BYTES
        unused[unused_entry:unused_entry + TEST_GPT_ENTRY_BYTES] = b"\xa5" * 128
        unused[unused_entry:unused_entry + 16] = bytes(16)
        refresh_primary_gpt(unused, entries_changed=True)
        self.assertEqual(gpt_fixture_errors(unused), [])

    def test_ahci_startup_fis_is_profile_specific(self) -> None:
        self.assertTrue(ahci_startup_rfis_valid(
            0x34, require_qemu_topology=True))
        self.assertFalse(ahci_startup_rfis_valid(
            0x00, require_qemu_topology=True))
        self.assertTrue(ahci_startup_rfis_valid(
            0x34, require_qemu_topology=False))
        self.assertTrue(ahci_startup_rfis_valid(
            0x00, require_qemu_topology=False))
        self.assertFalse(ahci_startup_rfis_valid(
            0xff, require_qemu_topology=False))

    def test_block_publication_profile_counts(self) -> None:
        qemu = ("TEST-DIAG block.publication live=2 virtio=1 ahci=1 "
                "handles=stable pins=drained volumes=4 whole=2 gpt=2")
        vbox = ("TEST-DIAG block.publication live=1 virtio=0 ahci=1 "
                "handles=stable pins=drained volumes=1 whole=1 gpt=0")
        self.assertEqual(block_publication_diagnostic_errors(
            qemu, expected_virtio=1, expected_ahci=1, expected_gpt=2), [])
        self.assertEqual(block_publication_diagnostic_errors(
            vbox, expected_virtio=0, expected_ahci=1, expected_gpt=0), [])
        self.assertTrue(block_publication_diagnostic_errors(
            vbox, expected_virtio=1, expected_ahci=1, expected_gpt=2))

    def test_qemu_block_inventory(self) -> None:
        inventory = (
            "published block devices: 2\n"
            "block0:3 backend=virtio-blk capacity=131072 sector=512 rw "
            "flush=yes pci=0000:00:03.0\n"
            "block1:2 backend=ahci-sata capacity=8192 sector=512 rw "
            "flush=yes pci=0000:00:06.0 target=0\n")
        self.assertEqual(qemu_block_inventory_errors(inventory), [])
        self.assertTrue(qemu_block_inventory_errors(
            inventory.replace("capacity=8192", "capacity=4096")))
        self.assertTrue(qemu_block_inventory_errors(
            inventory.replace("target=0", "target=1")))

    def test_qemu_volume_inventory(self) -> None:
        inventory = (
            "published block devices: 2\n"
            "block0:3 backend=virtio-blk capacity=131072 sector=512 rw "
            "flush=yes pci=0000:00:03.0\n"
            "block1:2 backend=ahci-sata capacity=8192 sector=512 rw "
            "flush=yes pci=0000:00:06.0 target=0\n"
            "published volumes: 4\n"
            "volume0:1 kind=whole parent=block0:3 start=0 length=131072 "
            "sector=512 rw flush=yes\n"
            "volume1:1 kind=whole parent=block1:2 start=0 length=8192 "
            "sector=512 rw flush=yes\n"
            "volume2:1 kind=gpt parent=block0:3 start=2048 length=70000 "
            "sector=512 rw flush=yes "
            "type=0fc63daf-8483-4772-8e79-3d69d8477de4 "
            "id=11111111-2222-3333-4455-66778899aabb "
            "attrs=0000000000000000 name=MansonDataA\n"
            "volume3:1 kind=gpt parent=block0:3 start=73728 length=32768 "
            "sector=512 rw flush=yes "
            "type=0fc63daf-8483-4772-8e79-3d69d8477de4 "
            "id=aaaaaaaa-bbbb-cccc-ddee-ff0011223344 "
            "attrs=0000000000000000 name=MansonDataB\n")
        self.assertEqual(qemu_volume_inventory_errors(inventory), [])
        self.assertTrue(qemu_volume_inventory_errors(
            inventory.replace("start=73728", "start=131072")))
        self.assertTrue(qemu_volume_inventory_errors(
            inventory.replace("parent=block0:3 start=73728",
                              "parent=block1:2 start=73728")))


if __name__ == "__main__":
    unittest.main()
