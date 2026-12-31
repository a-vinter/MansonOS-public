#include <manson/gpt.h>
#include <manson/dma.h>
#include <manson/spinlock.h>
#include <manson/string.h>

#define GPT_SECTOR_BYTES 512U
#define GPT_HEADER_MIN_BYTES 92U
#define GPT_ENTRY_MIN_BYTES 128U
#define GPT_MAX_ENTRY_ARRAY_BYTES (64U * 1024U)
#define GPT_MAX_CANDIDATES (VOLUME_REGISTRY_CAPACITY - 1U)
#define GPT_IO_TIMEOUT_NS 1000000000ULL

#define MBR_PARTITION_OFFSET 446U
#define MBR_PARTITION_BYTES 16U
#define MBR_PARTITION_COUNT 4U
#define MBR_PROTECTIVE_TYPE 0xeeU

struct gpt_header_info {
    uint64_t backup_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint64_t entries_lba;
    uint64_t entry_bytes;
    uint64_t entry_sectors;
    uint32_t entry_count;
    uint32_t entry_size;
    uint32_t entries_crc;
};

struct gpt_candidate {
    uint64_t first_lba;
    uint64_t block_count;
    struct volume_gpt_metadata metadata;
};

static spinlock_t workspace_lock = SPINLOCK_INIT;
static bool workspace_in_use;
static struct gpt_candidate candidates[GPT_MAX_CANDIDATES];

static uint16_t read_le16(const uint8_t *bytes) {
    return (uint16_t)bytes[0] | (uint16_t)bytes[1] << 8;
}

static uint32_t read_le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint64_t read_le64(const uint8_t *bytes) {
    return (uint64_t)read_le32(bytes) |
           (uint64_t)read_le32(bytes + 4U) << 32;
}

static void write_le16(uint8_t *bytes, uint16_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

static void write_le32(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static void write_le64(uint8_t *bytes, uint64_t value) {
    write_le32(bytes, (uint32_t)value);
    write_le32(bytes + 4U, (uint32_t)(value >> 32));
}

static uint32_t crc32_ieee(const void *data, size_t length) {
    const uint8_t *bytes = data;
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; i++) {
        crc ^= bytes[i];
        for (uint32_t bit = 0; bit < 8U; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static bool bytes_zero(const uint8_t *bytes, size_t length) {
    for (size_t i = 0; i < length; i++)
        if (bytes[i]) return false;
    return true;
}

static bool reserve_workspace(void) {
    uint64_t flags = spin_lock_irqsave(&workspace_lock);
    bool reserved = !workspace_in_use;
    if (reserved) workspace_in_use = true;
    spin_unlock_irqrestore(&workspace_lock, flags);
    return reserved;
}

static void release_workspace(void) {
    uint64_t flags = spin_lock_irqsave(&workspace_lock);
    workspace_in_use = false;
    spin_unlock_irqrestore(&workspace_lock, flags);
}

const char *gpt_discovery_result_name(enum gpt_discovery_result result) {
    switch (result) {
        case GPT_DISCOVERY_VALID: return "valid";
        case GPT_DISCOVERY_NOT_PRESENT: return "not-present";
        case GPT_DISCOVERY_UNSUPPORTED: return "unsupported";
        case GPT_DISCOVERY_MALFORMED: return "malformed";
        case GPT_DISCOVERY_IO_ERROR: return "io-error";
        case GPT_DISCOVERY_INTERNAL_ERROR: return "internal-error";
    }
    return "invalid";
}

bool gpt_discovery_is_fatal(enum gpt_discovery_result result) {
    return result == GPT_DISCOVERY_INTERNAL_ERROR;
}

static enum gpt_discovery_result validate_pmbr(
        const uint8_t sector[GPT_SECTOR_BYTES], uint64_t disk_blocks,
        const char **reason) {
    bool protective = false;
    bool hybrid = false;
    uint32_t protective_start = 0;
    uint32_t protective_blocks = 0;
    for (size_t i = 0; i < MBR_PARTITION_COUNT; i++) {
        const uint8_t *entry = sector + MBR_PARTITION_OFFSET +
                               i * MBR_PARTITION_BYTES;
        uint8_t type = entry[4];
        if (!type) continue;
        if (type == MBR_PROTECTIVE_TYPE && !protective) {
            protective = true;
            protective_start = read_le32(entry + 8U);
            protective_blocks = read_le32(entry + 12U);
        } else {
            hybrid = true;
        }
    }
    if (!protective) {
        *reason = "no-protective-mbr";
        return GPT_DISCOVERY_NOT_PRESENT;
    }
    if (sector[510] != 0x55U || sector[511] != 0xaaU) {
        *reason = "protective-mbr-signature";
        return GPT_DISCOVERY_MALFORMED;
    }
    if (hybrid) {
        *reason = "hybrid-mbr";
        return GPT_DISCOVERY_UNSUPPORTED;
    }
    if (disk_blocks < 2U || protective_start != 1U || !protective_blocks) {
        *reason = "protective-mbr-range";
        return GPT_DISCOVERY_MALFORMED;
    }
    uint64_t expected = disk_blocks - 1U;
    if (expected > UINT32_MAX) expected = UINT32_MAX;
    if (protective_blocks != (uint32_t)expected) {
        *reason = "protective-mbr-coverage";
        return GPT_DISCOVERY_MALFORMED;
    }
    return GPT_DISCOVERY_VALID;
}

static enum gpt_discovery_result validate_header(
        uint8_t sector[GPT_SECTOR_BYTES], uint64_t disk_blocks,
        struct gpt_header_info *header, const char **reason) {
    static const uint8_t signature[8] = {
        'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'
    };
    if (memcmp(sector, signature, sizeof(signature))) {
        *reason = "header-signature";
        return GPT_DISCOVERY_MALFORMED;
    }
    uint32_t revision = read_le32(sector + 8U);
    if (revision != 0x00010000U) {
        *reason = "header-revision";
        return GPT_DISCOVERY_UNSUPPORTED;
    }
    uint32_t header_size = read_le32(sector + 12U);
    if (header_size < GPT_HEADER_MIN_BYTES || header_size > GPT_SECTOR_BYTES ||
        read_le32(sector + 20U)) {
        *reason = "header-size-reserved";
        return GPT_DISCOVERY_MALFORMED;
    }
    uint32_t expected_crc = read_le32(sector + 16U);
    write_le32(sector + 16U, 0);
    uint32_t actual_crc = crc32_ieee(sector, header_size);
    write_le32(sector + 16U, expected_crc);
    if (actual_crc != expected_crc) {
        *reason = "header-crc";
        return GPT_DISCOVERY_MALFORMED;
    }

    uint64_t current_lba = read_le64(sector + 24U);
    uint64_t backup_lba = read_le64(sector + 32U);
    uint64_t first_usable = read_le64(sector + 40U);
    uint64_t last_usable = read_le64(sector + 48U);
    uint64_t entries_lba = read_le64(sector + 72U);
    uint32_t entry_count = read_le32(sector + 80U);
    uint32_t entry_size = read_le32(sector + 84U);
    if (current_lba != 1U || backup_lba >= disk_blocks ||
        backup_lba == current_lba || first_usable > last_usable ||
        last_usable >= disk_blocks || first_usable <= current_lba ||
        backup_lba <= last_usable || bytes_zero(sector + 56U, 16U)) {
        *reason = "header-lba-range";
        return GPT_DISCOVERY_MALFORMED;
    }
    if (!entry_count || entry_size < GPT_ENTRY_MIN_BYTES ||
        (entry_size & 7U)) {
        *reason = "entry-layout";
        return GPT_DISCOVERY_MALFORMED;
    }

    if ((uint64_t)entry_size > UINT64_MAX / entry_count) {
        *reason = "entry-bytes-overflow";
        return GPT_DISCOVERY_MALFORMED;
    }
    uint64_t entry_bytes = (uint64_t)entry_count * entry_size;
    if (entry_bytes > GPT_MAX_ENTRY_ARRAY_BYTES) {
        *reason = "entry-array-limit";
        return GPT_DISCOVERY_UNSUPPORTED;
    }
    if (entry_bytes > UINT64_MAX - (GPT_SECTOR_BYTES - 1U)) {
        *reason = "entry-sector-overflow";
        return GPT_DISCOVERY_MALFORMED;
    }
    uint64_t entry_sectors =
        (entry_bytes + GPT_SECTOR_BYTES - 1U) / GPT_SECTOR_BYTES;
    if (!entry_sectors || entries_lba >= disk_blocks ||
        entry_sectors > disk_blocks - entries_lba) {
        *reason = "entry-array-range";
        return GPT_DISCOVERY_MALFORMED;
    }
    uint64_t entry_last = entries_lba + entry_sectors - 1U;
    if (entries_lba <= current_lba || entry_last >= first_usable ||
        (backup_lba >= entries_lba && backup_lba <= entry_last)) {
        *reason = "entry-array-placement";
        return GPT_DISCOVERY_MALFORMED;
    }

    *header = (struct gpt_header_info) {
        .backup_lba = backup_lba,
        .first_usable_lba = first_usable,
        .last_usable_lba = last_usable,
        .entries_lba = entries_lba,
        .entry_bytes = entry_bytes,
        .entry_sectors = entry_sectors,
        .entry_count = entry_count,
        .entry_size = entry_size,
        .entries_crc = read_le32(sector + 88U),
    };
    return GPT_DISCOVERY_VALID;
}

static enum gpt_discovery_result validate_entries(
        const uint8_t *entries, const struct gpt_header_info *header,
        uint64_t disk_blocks, size_t candidate_capacity,
        size_t *candidate_count, const char **reason) {
    if (crc32_ieee(entries, (size_t)header->entry_bytes) !=
        header->entries_crc) {
        *reason = "entry-array-crc";
        return GPT_DISCOVERY_MALFORMED;
    }

    size_t count = 0;
    for (uint32_t i = 0; i < header->entry_count; i++) {
        const uint8_t *entry = entries + (size_t)i * header->entry_size;
        if (bytes_zero(entry, 16U)) continue;
        if (bytes_zero(entry + 16U, 16U)) {
            *reason = "partition-unique-guid";
            return GPT_DISCOVERY_MALFORMED;
        }
        uint64_t first = read_le64(entry + 32U);
        uint64_t last = read_le64(entry + 40U);
        if (first > last || first < header->first_usable_lba ||
            last > header->last_usable_lba || last >= disk_blocks) {
            *reason = "partition-range";
            return GPT_DISCOVERY_MALFORMED;
        }
        if (count == candidate_capacity || count == GPT_MAX_CANDIDATES) {
            *reason = "partition-capacity";
            return GPT_DISCOVERY_UNSUPPORTED;
        }
        uint64_t blocks = last - first + 1U;
        if (!blocks) {
            *reason = "partition-length-overflow";
            return GPT_DISCOVERY_MALFORMED;
        }
        for (size_t previous = 0; previous < count; previous++) {
            const struct gpt_candidate *other = &candidates[previous];
            uint64_t other_last = other->first_lba +
                                  other->block_count - 1U;
            if (!(last < other->first_lba || first > other_last)) {
                *reason = "partition-overlap";
                return GPT_DISCOVERY_MALFORMED;
            }
            if (!memcmp(entry + 16U,
                        other->metadata.unique_guid.bytes, 16U)) {
                *reason = "partition-duplicate-guid";
                return GPT_DISCOVERY_MALFORMED;
            }
        }

        struct gpt_candidate *candidate = &candidates[count++];
        *candidate = (struct gpt_candidate) {
            .first_lba = first,
            .block_count = blocks,
            .metadata = {
                .attributes = read_le64(entry + 48U),
            },
        };
        memcpy(candidate->metadata.type_guid.bytes, entry, 16U);
        memcpy(candidate->metadata.unique_guid.bytes, entry + 16U, 16U);
        for (size_t unit = 0; unit < VOLUME_GPT_NAME_UNITS; unit++)
            candidate->metadata.name[unit] =
                read_le16(entry + 56U + unit * 2U);
    }
    *candidate_count = count;
    return GPT_DISCOVERY_VALID;
}

static bool read_blocks(struct block_device *device, uint64_t lba,
                        struct dma_allocation *buffer, uint64_t bytes) {
    uint8_t token;
    struct block_request request = {
        .operation = BLOCK_READ,
        .lba = lba,
        .payload_device_address = buffer->device_addr,
        .payload_bytes = bytes,
        .token = &token,
    };
    struct block_completion completion;
    return block_device_add(device, &request) && block_device_kick(device) &&
           block_device_wait(device, GPT_IO_TIMEOUT_NS, &completion) ==
               BLOCK_COMPLETION_READY &&
           completion.token == &token && completion.result == BLOCK_RESULT_OK &&
           completion.bytes == bytes;
}

static bool rollback_children(struct volume_handle *children, size_t count) {
    bool ok = true;
    for (size_t i = 0; i < count; i++)
        ok = volume_unpublish_begin(children[i]) && ok;
    for (size_t i = 0; i < count; i++)
        ok = volume_unpublish_drained(children[i]) && ok;
    for (size_t i = count; i > 0; i--)
        ok = volume_unpublish_finish(children[i - 1U]) && ok;
    return ok;
}

enum gpt_discovery_result gpt_discover_and_publish(
        struct volume_handle whole_volume, struct volume_handle *children,
        size_t child_capacity, size_t *child_count,
        struct gpt_discovery_report *report) {
    const char *reason = "invalid-arguments";
    enum gpt_discovery_result result = GPT_DISCOVERY_INTERNAL_ERROR;
    size_t found = 0;
    struct volume_info whole_info;
    struct volume_reference whole = {0};
    struct dma_allocation sector = {0};
    struct dma_allocation entry_array = {0};
    struct gpt_header_info header;
    size_t published = 0;

    if (child_count) *child_count = 0;
    if (report) *report = (struct gpt_discovery_report) {
        .result = result,
        .reason = reason,
    };
    if (!child_count || (!children && child_capacity) ||
        child_capacity > GPT_MAX_CANDIDATES || !whole_volume.generation)
        return result;
    if (!reserve_workspace()) {
        reason = "workspace-busy";
        goto out;
    }
    if (!volume_get_info(whole_volume, &whole_info) ||
        whole_info.kind != VOLUME_WHOLE_DISK ||
        whole_info.logical_block_size == 0 ||
        !volume_open(whole_volume, &whole)) {
        reason = "whole-volume-lifetime";
        goto out_workspace;
    }
    if (whole_info.logical_block_size != GPT_SECTOR_BYTES) {
        result = GPT_DISCOVERY_UNSUPPORTED;
        reason = "logical-sector-size";
        goto out_volume;
    }
    if (!dma_alloc_coherent(GPT_SECTOR_BYTES, GPT_SECTOR_BYTES,
                            UINT64_MAX, &sector)) {
        reason = "sector-buffer";
        goto out_volume;
    }
    if (!read_blocks(whole.device, 0, &sector, GPT_SECTOR_BYTES)) {
        result = GPT_DISCOVERY_IO_ERROR;
        reason = "protective-mbr-read";
        goto out_sector;
    }
    result = validate_pmbr(sector.cpu_addr, whole_info.block_count, &reason);
    if (result != GPT_DISCOVERY_VALID) goto out_sector;

    if (!read_blocks(whole.device, 1, &sector, GPT_SECTOR_BYTES)) {
        result = GPT_DISCOVERY_IO_ERROR;
        reason = "header-read";
        goto out_sector;
    }
    result = validate_header(sector.cpu_addr, whole_info.block_count,
                             &header, &reason);
    if (result != GPT_DISCOVERY_VALID) goto out_sector;

    uint64_t payload_bytes = header.entry_sectors * GPT_SECTOR_BYTES;
    if (payload_bytes > SIZE_MAX ||
        !dma_alloc_coherent((size_t)payload_bytes, PAGE_SIZE,
                            UINT64_MAX, &entry_array)) {
        result = GPT_DISCOVERY_INTERNAL_ERROR;
        reason = "entry-buffer";
        goto out_sector;
    }
    if (!read_blocks(whole.device, header.entries_lba,
                     &entry_array, payload_bytes)) {
        result = GPT_DISCOVERY_IO_ERROR;
        reason = "entry-array-read";
        goto out_entries;
    }
    result = validate_entries(entry_array.cpu_addr, &header,
                              whole_info.block_count, child_capacity,
                              &found, &reason);
    if (result != GPT_DISCOVERY_VALID) goto out_entries;

    for (; published < found; published++) {
        if (!volume_publish_gpt(whole_info.parent,
                                candidates[published].first_lba,
                                candidates[published].block_count,
                                &candidates[published].metadata,
                                &children[published])) {
            result = GPT_DISCOVERY_INTERNAL_ERROR;
            reason = "partition-publication";
            break;
        }
    }
    if (published != found) {
        if (!rollback_children(children, published))
            reason = "partition-rollback";
        published = 0;
        goto out_entries;
    }
    *child_count = found;
    reason = "ok";

out_entries:
    if (!dma_free_coherent(&entry_array)) {
        result = GPT_DISCOVERY_INTERNAL_ERROR;
        reason = "entry-buffer-release";
    }
out_sector:
    if (!dma_free_coherent(&sector)) {
        result = GPT_DISCOVERY_INTERNAL_ERROR;
        reason = "sector-buffer-release";
    }
out_volume:
    if (!volume_close(&whole)) {
        result = GPT_DISCOVERY_INTERNAL_ERROR;
        reason = "whole-volume-release";
    }
out_workspace:
    release_workspace();
out:
    if (result != GPT_DISCOVERY_VALID && published) {
        if (!rollback_children(children, published))
            reason = "partition-cleanup-rollback";
        published = 0;
        *child_count = 0;
    }
    if (report) *report = (struct gpt_discovery_report) {
        .result = result,
        .reason = reason,
        .partition_count = result == GPT_DISCOVERY_VALID ? found : 0,
    };
    return result;
}

static uint8_t test_pmbr[GPT_SECTOR_BYTES];
static uint8_t test_header[GPT_SECTOR_BYTES];
static uint8_t test_entries[128U * GPT_ENTRY_MIN_BYTES];

static void test_write_guid(uint8_t *destination, uint8_t seed) {
    for (size_t i = 0; i < 16U; i++) destination[i] = seed + (uint8_t)i;
}

static void test_write_entry(uint32_t index, uint64_t first, uint64_t last,
                             uint8_t unique_seed) {
    uint8_t *entry = test_entries + (size_t)index * GPT_ENTRY_MIN_BYTES;
    test_write_guid(entry, 0x10U);
    test_write_guid(entry + 16U, unique_seed);
    write_le64(entry + 32U, first);
    write_le64(entry + 40U, last);
    write_le16(entry + 56U, 'T');
}

static void test_refresh_header(uint64_t disk_blocks) {
    write_le32(test_header + 88U,
               crc32_ieee(test_entries, sizeof(test_entries)));
    write_le32(test_header + 16U, 0);
    write_le32(test_header + 16U,
               crc32_ieee(test_header, GPT_HEADER_MIN_BYTES));
    (void)disk_blocks;
}

static void test_build_valid(uint64_t disk_blocks) {
    memset(test_pmbr, 0, sizeof(test_pmbr));
    memset(test_header, 0, sizeof(test_header));
    memset(test_entries, 0, sizeof(test_entries));
    uint8_t *protective = test_pmbr + MBR_PARTITION_OFFSET;
    protective[4] = MBR_PROTECTIVE_TYPE;
    write_le32(protective + 8U, 1U);
    write_le32(protective + 12U, (uint32_t)(disk_blocks - 1U));
    test_pmbr[510] = 0x55U;
    test_pmbr[511] = 0xaaU;

    memcpy(test_header, "EFI PART", 8U);
    write_le32(test_header + 8U, 0x00010000U);
    write_le32(test_header + 12U, GPT_HEADER_MIN_BYTES);
    write_le64(test_header + 24U, 1U);
    write_le64(test_header + 32U, disk_blocks - 1U);
    write_le64(test_header + 40U, 34U);
    write_le64(test_header + 48U, disk_blocks - 34U);
    test_write_guid(test_header + 56U, 0xa0U);
    write_le64(test_header + 72U, 2U);
    write_le32(test_header + 80U, 128U);
    write_le32(test_header + 84U, GPT_ENTRY_MIN_BYTES);
    test_write_entry(0, 40U, 49U, 0x30U);
    test_write_entry(1, 60U, 69U, 0x50U);
    test_refresh_header(disk_blocks);
}

bool gpt_selftest(void) {
    const uint64_t disk_blocks = 256U;
    const char *reason = NULL;
    struct gpt_header_info header;
    size_t count = 0;
    bool ok = reserve_workspace();
    if (!ok) return false;

    test_build_valid(disk_blocks);
    /* A zero type GUID makes all remaining bytes irrelevant and unused. */
    memset(test_entries + 2U * GPT_ENTRY_MIN_BYTES, 0xa5,
           GPT_ENTRY_MIN_BYTES);
    memset(test_entries + 2U * GPT_ENTRY_MIN_BYTES, 0, 16U);
    test_refresh_header(disk_blocks);
    ok = validate_pmbr(test_pmbr, disk_blocks, &reason) ==
             GPT_DISCOVERY_VALID &&
         validate_header(test_header, disk_blocks, &header, &reason) ==
             GPT_DISCOVERY_VALID &&
         validate_entries(test_entries, &header, disk_blocks,
                          GPT_MAX_CANDIDATES, &count, &reason) ==
             GPT_DISCOVERY_VALID && count == 2U;

    test_build_valid(disk_blocks);
    test_pmbr[MBR_PARTITION_OFFSET + 4U] = 0x83U;
    ok = ok && validate_pmbr(test_pmbr, disk_blocks, &reason) !=
                   GPT_DISCOVERY_VALID;

    test_build_valid(disk_blocks);
    test_header[0] = 'X';
    test_refresh_header(disk_blocks);
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_MALFORMED;

    test_build_valid(disk_blocks);
    test_header[16] ^= 1U;
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_MALFORMED;

    test_build_valid(disk_blocks);
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_VALID;
    test_entries[0] ^= 1U;
    ok = ok && validate_entries(test_entries, &header, disk_blocks,
                                GPT_MAX_CANDIDATES, &count, &reason) ==
                   GPT_DISCOVERY_MALFORMED;

    test_build_valid(disk_blocks);
    write_le64(test_header + 72U, UINT64_MAX);
    test_refresh_header(disk_blocks);
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_MALFORMED;

    test_build_valid(disk_blocks);
    test_write_entry(0, 33U, 49U, 0x30U);
    test_refresh_header(disk_blocks);
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_VALID &&
         validate_entries(test_entries, &header, disk_blocks,
                          GPT_MAX_CANDIDATES, &count, &reason) ==
             GPT_DISCOVERY_MALFORMED;

    test_build_valid(disk_blocks);
    write_le64(test_header + 48U, disk_blocks);
    test_refresh_header(disk_blocks);
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_MALFORMED;

    test_build_valid(disk_blocks);
    test_write_entry(1, 45U, 69U, 0x50U);
    test_refresh_header(disk_blocks);
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_VALID &&
         validate_entries(test_entries, &header, disk_blocks,
                          GPT_MAX_CANDIDATES, &count, &reason) ==
             GPT_DISCOVERY_MALFORMED;

    test_build_valid(disk_blocks);
    memcpy(test_entries + GPT_ENTRY_MIN_BYTES + 16U,
           test_entries + 16U, 16U);
    test_refresh_header(disk_blocks);
    ok = ok && validate_header(test_header, disk_blocks, &header, &reason) ==
                   GPT_DISCOVERY_VALID &&
         validate_entries(test_entries, &header, disk_blocks,
                          GPT_MAX_CANDIDATES, &count, &reason) ==
             GPT_DISCOVERY_MALFORMED;

    test_build_valid(1024U);
    memset(test_entries, 0, sizeof(test_entries));
    for (uint32_t i = 0; i < GPT_MAX_CANDIDATES + 1U; i++)
        test_write_entry(i, 40U + i, 40U + i, (uint8_t)(i + 1U));
    test_refresh_header(1024U);
    ok = ok && validate_header(test_header, 1024U, &header, &reason) ==
                   GPT_DISCOVERY_VALID &&
         validate_entries(test_entries, &header, 1024U,
                          GPT_MAX_CANDIDATES, &count, &reason) ==
             GPT_DISCOVERY_UNSUPPORTED;

    release_workspace();
    return ok;
}
