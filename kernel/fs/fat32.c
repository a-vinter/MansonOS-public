#include <manson/fat32.h>
#include <manson/block.h>
#include <manson/spinlock.h>
#include <manson/string.h>
#include <manson/print.h>

#define FAT32_MIN_CLUSTERS 65525U
#define FAT32_MAX_CLUSTERS 0x0fffffeeU
#define FAT32_CLUSTER_FIRST 2U
#define FAT32_CLUSTER_BAD 0x0ffffff7U
#define FAT32_CLUSTER_EOC_MIN 0x0ffffff8U
#define FAT32_CLUSTER_EOC 0x0fffffffU
#define FAT32_CLUSTER_RESERVED_MIN 0x0ffffff0U
#define FAT32_IO_TIMEOUT_NS 1000000000ULL
#define FAT32_DIRECTORY_ENTRY_BYTES 32U
#define FAT32_ATTRIBUTE_READ_ONLY 0x01U
#define FAT32_ATTRIBUTE_VOLUME 0x08U
#define FAT32_ATTRIBUTE_DIRECTORY 0x10U
#define FAT32_ATTRIBUTE_LFN 0x0fU

#define BPB_BYTES_PER_SECTOR 11U
#define BPB_SECTORS_PER_CLUSTER 13U
#define BPB_RESERVED_SECTORS 14U
#define BPB_FAT_COUNT 16U
#define BPB_ROOT_ENTRY_COUNT 17U
#define BPB_TOTAL_SECTORS_16 19U
#define BPB_MEDIA 21U
#define BPB_FAT_SECTORS_16 22U
#define BPB_TOTAL_SECTORS_32 32U
#define BPB_FAT_SECTORS_32 36U
#define BPB_EXT_FLAGS 40U
#define BPB_FS_VERSION 42U
#define BPB_ROOT_CLUSTER 44U
#define BPB_FSINFO_SECTOR 48U
#define BPB_BACKUP_BOOT_SECTOR 50U

struct fat32_geometry {
    uint64_t total_sectors;
    uint64_t fat_base_lba;
    uint64_t fat_lba;
    uint64_t fat_sectors;
    uint64_t data_lba;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint32_t sectors_per_cluster;
    uint8_t fat_count;
    uint8_t active_fat;
    bool fat_mirroring;
};

static spinlock_t fat32_io_lock = SPINLOCK_INIT;

static uint16_t read_le16(const uint8_t *bytes) {
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8);
}

static uint32_t read_le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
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

static bool add_u64(uint64_t left, uint64_t right, uint64_t *result) {
    if (right > UINT64_MAX - left) return false;
    *result = left + right;
    return true;
}

static bool multiply_u64(uint64_t left, uint64_t right, uint64_t *result) {
    if (left && right > UINT64_MAX / left) return false;
    *result = left * right;
    return true;
}

static bool power_of_two_u32(uint32_t value) {
    return value && !(value & (value - 1U));
}

static enum fat32_mount_result parse_boot_sector(
        const uint8_t sector[FAT32_SECTOR_BYTES], uint64_t volume_blocks,
        struct fat32_geometry *geometry) {
    if (!sector || !geometry || !volume_blocks)
        return FAT32_MOUNT_INTERNAL_ERROR;
    if (sector[510] != 0x55 || sector[511] != 0xaa)
        return FAT32_MOUNT_NOT_PRESENT;

    uint32_t bytes_per_sector = read_le16(sector + BPB_BYTES_PER_SECTOR);
    if (bytes_per_sector != FAT32_SECTOR_BYTES)
        return FAT32_MOUNT_UNSUPPORTED;
    uint32_t sectors_per_cluster = sector[BPB_SECTORS_PER_CLUSTER];
    uint32_t reserved = read_le16(sector + BPB_RESERVED_SECTORS);
    uint32_t fat_count = sector[BPB_FAT_COUNT];
    uint32_t root_entries = read_le16(sector + BPB_ROOT_ENTRY_COUNT);
    uint32_t total16 = read_le16(sector + BPB_TOTAL_SECTORS_16);
    uint32_t fat16 = read_le16(sector + BPB_FAT_SECTORS_16);
    uint32_t total = read_le32(sector + BPB_TOTAL_SECTORS_32);
    uint32_t fat_sectors = read_le32(sector + BPB_FAT_SECTORS_32);
    uint32_t ext_flags = read_le16(sector + BPB_EXT_FLAGS);
    uint32_t fs_version = read_le16(sector + BPB_FS_VERSION);
    uint32_t root_cluster = read_le32(sector + BPB_ROOT_CLUSTER);
    uint32_t fsinfo = read_le16(sector + BPB_FSINFO_SECTOR);
    uint32_t backup_boot = read_le16(sector + BPB_BACKUP_BOOT_SECTOR);

    if (!power_of_two_u32(sectors_per_cluster) ||
        sectors_per_cluster > 128U || !reserved || !fat_count ||
        root_entries || total16 || fat16 || !total || !fat_sectors ||
        fs_version ||
        (sector[BPB_MEDIA] != 0xf0U && sector[BPB_MEDIA] < 0xf8U))
        return FAT32_MOUNT_MALFORMED;
    /* BPB_FSInfo uses 0xffff for "not present"; sector zero is the VBR and
     * cannot simultaneously be a valid FSInfo sector. */
    bool fsinfo_present = fsinfo != UINT16_MAX;
    bool backup_present = backup_boot != 0U && backup_boot != UINT16_MAX;
    if ((fsinfo_present && (fsinfo == 0U || fsinfo >= reserved)) ||
        (backup_present && backup_boot >= reserved) ||
        (fsinfo_present && backup_present && fsinfo == backup_boot))
        return FAT32_MOUNT_MALFORMED;
    if ((ext_flags & 0x0080U) && (ext_flags & 0x000fU) >= fat_count)
        return FAT32_MOUNT_MALFORMED;
    if (total > volume_blocks) return FAT32_MOUNT_MALFORMED;

    uint64_t all_fats;
    uint64_t data_lba;
    if (!multiply_u64(fat_count, fat_sectors, &all_fats) ||
        !add_u64(reserved, all_fats, &data_lba) || data_lba >= total)
        return FAT32_MOUNT_MALFORMED;
    uint64_t data_sectors = total - data_lba;
    uint64_t cluster_count64 = data_sectors / sectors_per_cluster;
    if (cluster_count64 < FAT32_MIN_CLUSTERS)
        return FAT32_MOUNT_UNSUPPORTED;
    if (cluster_count64 > FAT32_MAX_CLUSTERS)
        return FAT32_MOUNT_MALFORMED;
    uint32_t cluster_count = (uint32_t)cluster_count64;
    if ((root_cluster & 0xf0000000U) ||
        root_cluster < FAT32_CLUSTER_FIRST ||
        root_cluster > cluster_count + 1U)
        return FAT32_MOUNT_MALFORMED;

    uint64_t fat_bytes;
    if (!multiply_u64(fat_sectors, FAT32_SECTOR_BYTES, &fat_bytes) ||
        fat_bytes / sizeof(uint32_t) < (uint64_t)cluster_count + 2U)
        return FAT32_MOUNT_MALFORMED;

    bool fat_mirroring = (ext_flags & 0x0080U) == 0U;
    uint32_t active_fat = fat_mirroring ? 0U : ext_flags & 0x000fU;
    uint64_t active_offset;
    uint64_t fat_lba;
    if (!multiply_u64(active_fat, fat_sectors, &active_offset) ||
        !add_u64(reserved, active_offset, &fat_lba) ||
        fat_lba >= data_lba || fat_sectors > data_lba - fat_lba)
        return FAT32_MOUNT_MALFORMED;

    *geometry = (struct fat32_geometry) {
        .total_sectors = total,
        .fat_base_lba = reserved,
        .fat_lba = fat_lba,
        .fat_sectors = fat_sectors,
        .data_lba = data_lba,
        .cluster_count = cluster_count,
        .root_cluster = root_cluster,
        .sectors_per_cluster = sectors_per_cluster,
        .fat_count = (uint8_t)fat_count,
        .active_fat = (uint8_t)active_fat,
        .fat_mirroring = fat_mirroring,
    };
    return FAT32_MOUNT_READY;
}

static bool cluster_valid(const struct fat32_mount *mount, uint32_t cluster) {
    return mount && cluster >= FAT32_CLUSTER_FIRST &&
           cluster <= mount->cluster_count + 1U;
}

static bool cluster_lba(const struct fat32_mount *mount, uint32_t cluster,
                        uint64_t *lba) {
    if (!mount || !lba || !cluster_valid(mount, cluster)) return false;
    uint64_t offset;
    return multiply_u64(cluster - FAT32_CLUSTER_FIRST,
                        mount->sectors_per_cluster, &offset) &&
           add_u64(mount->data_lba, offset, lba) &&
           *lba < mount->total_sectors &&
           mount->sectors_per_cluster <= mount->total_sectors - *lba;
}

static bool read_sector_locked(struct fat32_mount *mount, uint64_t lba,
                               uint8_t **sector) {
    if (!mount || !mount->active || mount->failed || mount->io_inflight ||
        !mount->volume.active || !mount->volume.device ||
        !mount->sector.active || lba >= mount->total_sectors || !sector)
        return false;

    const struct block_request request = {
        .operation = BLOCK_READ,
        .lba = lba,
        .payload_device_address = mount->sector.device_addr,
        .payload_bytes = FAT32_SECTOR_BYTES,
        .token = &mount->io_token,
    };
    if (!block_device_add(mount->volume.device, &request)) {
        mount->failed = true;
        return false;
    }
    mount->io_inflight = true;
    if (!block_device_kick(mount->volume.device)) {
        mount->failed = true;
        return false;
    }

    struct block_completion completion = {0};
    enum block_completion_state state = block_device_wait(
        mount->volume.device, FAT32_IO_TIMEOUT_NS, &completion);
    if (state != BLOCK_COMPLETION_READY) {
        mount->failed = true;
        return false;
    }
    mount->io_inflight = false;
    if (completion.token != &mount->io_token ||
        completion.result != BLOCK_RESULT_OK ||
        completion.bytes != FAT32_SECTOR_BYTES) {
        mount->failed = true;
        return false;
    }
    dma_rmb();
    *sector = mount->sector.cpu_addr;
    return true;
}

static bool write_sector_locked(struct fat32_mount *mount, uint64_t lba) {
    if (!mount || !mount->active || mount->failed || mount->io_inflight ||
        !mount->volume.active || !mount->volume.device ||
        mount->volume.device->read_only || !mount->sector.active ||
        lba >= mount->total_sectors)
        return false;

    dma_wmb();
    const struct block_request request = {
        .operation = BLOCK_WRITE,
        .lba = lba,
        .payload_device_address = mount->sector.device_addr,
        .payload_bytes = FAT32_SECTOR_BYTES,
        .token = &mount->io_token,
    };
    if (!block_device_add(mount->volume.device, &request)) {
        mount->failed = true;
        return false;
    }
    mount->io_inflight = true;
    if (!block_device_kick(mount->volume.device)) {
        mount->failed = true;
        return false;
    }

    struct block_completion completion = {0};
    enum block_completion_state state = block_device_wait(
        mount->volume.device, FAT32_IO_TIMEOUT_NS, &completion);
    if (state != BLOCK_COMPLETION_READY) {
        mount->failed = true;
        return false;
    }
    mount->io_inflight = false;
    if (completion.token != &mount->io_token ||
        completion.result != BLOCK_RESULT_OK ||
        completion.bytes != FAT32_SECTOR_BYTES) {
        mount->failed = true;
        return false;
    }
    return true;
}

static bool flush_locked(struct fat32_mount *mount) {
    if (!mount || !mount->active || mount->failed || mount->io_inflight ||
        !mount->volume.active || !mount->volume.device ||
        !mount->volume.device->flush_supported)
        return false;

    const struct block_request request = {
        .operation = BLOCK_FLUSH,
        .token = &mount->io_token,
    };
    if (!block_device_add(mount->volume.device, &request)) {
        mount->failed = true;
        return false;
    }
    mount->io_inflight = true;
    if (!block_device_kick(mount->volume.device)) {
        mount->failed = true;
        return false;
    }

    struct block_completion completion = {0};
    enum block_completion_state state = block_device_wait(
        mount->volume.device, FAT32_IO_TIMEOUT_NS, &completion);
    if (state != BLOCK_COMPLETION_READY) {
        mount->failed = true;
        return false;
    }
    mount->io_inflight = false;
    if (completion.token != &mount->io_token ||
        completion.result != BLOCK_RESULT_OK || completion.bytes != 0U) {
        mount->failed = true;
        return false;
    }
    return true;
}

enum fat32_mount_result fat32_mount_volume(
        struct volume_handle volume, struct fat32_mount *mount) {
    if (!mount || mount->active || mount->volume.active ||
        mount->sector.active || !volume.generation)
        return FAT32_MOUNT_INTERNAL_ERROR;

    struct volume_info info;
    if (!volume_get_info(volume, &info)) return FAT32_MOUNT_INTERNAL_ERROR;
    if (info.logical_block_size != FAT32_SECTOR_BYTES)
        return FAT32_MOUNT_UNSUPPORTED;

    struct volume_reference reference = {0};
    if (!volume_open(volume, &reference)) return FAT32_MOUNT_INTERNAL_ERROR;
    struct dma_allocation sector = {0};
    if (!dma_alloc_coherent(FAT32_SECTOR_BYTES, FAT32_SECTOR_BYTES,
                            UINT32_MAX, &sector)) {
        (void)volume_close(&reference);
        return FAT32_MOUNT_INTERNAL_ERROR;
    }

    *mount = (struct fat32_mount) {
        .volume = reference,
        .sector = sector,
        .volume_handle = volume,
        .total_sectors = info.block_count,
        .active = true,
    };

    enum fat32_mount_result result = FAT32_MOUNT_IO_ERROR;
    if (spin_trylock(&fat32_io_lock)) {
        uint8_t *boot = NULL;
        if (read_sector_locked(mount, 0, &boot)) {
            struct fat32_geometry geometry;
            result = parse_boot_sector(boot, info.block_count, &geometry);
            if (result == FAT32_MOUNT_READY) {
                mount->total_sectors = geometry.total_sectors;
                mount->fat_base_lba = geometry.fat_base_lba;
                mount->fat_lba = geometry.fat_lba;
                mount->fat_sectors = geometry.fat_sectors;
                mount->data_lba = geometry.data_lba;
                mount->cluster_count = geometry.cluster_count;
                mount->root_cluster = geometry.root_cluster;
                mount->sectors_per_cluster = geometry.sectors_per_cluster;
                mount->fat_count = geometry.fat_count;
                mount->active_fat = geometry.active_fat;
                mount->fat_mirroring = geometry.fat_mirroring;
            }
        }
        spin_unlock(&fat32_io_lock);
    } else {
        result = FAT32_MOUNT_INTERNAL_ERROR;
    }
    if (result == FAT32_MOUNT_READY) return result;

    if (mount->io_inflight) return FAT32_MOUNT_IO_ERROR;
    bool dma_closed = dma_free_coherent(&mount->sector);
    bool volume_closed = volume_close(&mount->volume);
    if (!dma_closed || !volume_closed) return FAT32_MOUNT_INTERNAL_ERROR;
    *mount = (struct fat32_mount){0};
    return result;
}

bool fat32_unmount(struct fat32_mount *mount) {
    if (!mount) return false;
    if (!spin_trylock(&fat32_io_lock)) return false;
    bool ready = mount->active && !mount->unmounting &&
                 atomic_load_explicit(&mount->open_files,
                                      memory_order_acquire) == 0U &&
                 !mount->io_inflight && mount->volume.active &&
                 mount->sector.active;
    if (ready) mount->unmounting = true;
    spin_unlock(&fat32_io_lock);
    if (!ready)
        return false;
    if (!dma_free_coherent(&mount->sector)) {
        mount->unmounting = false;
        return false;
    }
    if (!volume_close(&mount->volume)) return false;
    *mount = (struct fat32_mount){0};
    return true;
}

const char *fat32_mount_result_name(enum fat32_mount_result result) {
    switch (result) {
        case FAT32_MOUNT_READY: return "ready";
        case FAT32_MOUNT_NOT_PRESENT: return "not-present";
        case FAT32_MOUNT_UNSUPPORTED: return "unsupported";
        case FAT32_MOUNT_MALFORMED: return "malformed";
        case FAT32_MOUNT_IO_ERROR: return "io-error";
        case FAT32_MOUNT_INTERNAL_ERROR: return "internal-error";
    }
    return "invalid";
}

enum fat32_chain_result {
    FAT32_CHAIN_NEXT = 0,
    FAT32_CHAIN_EOC,
    FAT32_CHAIN_INVALID,
    FAT32_CHAIN_IO_ERROR,
};

static enum fat32_chain_result classify_fat_entry(
        const struct fat32_mount *mount, uint32_t raw, uint32_t *next) {
    uint32_t value = raw & 0x0fffffffU;
    if (value >= FAT32_CLUSTER_EOC_MIN) return FAT32_CHAIN_EOC;
    if (value == 0U || value == 1U || value == FAT32_CLUSTER_BAD ||
        value >= FAT32_CLUSTER_RESERVED_MIN || !cluster_valid(mount, value))
        return FAT32_CHAIN_INVALID;
    if (next) *next = value;
    return FAT32_CHAIN_NEXT;
}

static enum fat32_chain_result next_cluster_locked(
        struct fat32_mount *mount, uint32_t cluster, uint32_t *next) {
    if (!cluster_valid(mount, cluster)) return FAT32_CHAIN_INVALID;
    uint64_t byte_offset = (uint64_t)cluster * sizeof(uint32_t);
    uint64_t sector_offset = byte_offset / FAT32_SECTOR_BYTES;
    if (sector_offset >= mount->fat_sectors)
        return FAT32_CHAIN_INVALID;
    uint64_t lba;
    if (!add_u64(mount->fat_lba, sector_offset, &lba))
        return FAT32_CHAIN_INVALID;
    uint8_t *sector = NULL;
    if (!read_sector_locked(mount, lba, &sector))
        return FAT32_CHAIN_IO_ERROR;
    size_t offset = (size_t)(byte_offset % FAT32_SECTOR_BYTES);
    return classify_fat_entry(mount, read_le32(sector + offset), next);
}

enum fat32_alloc_result {
    FAT32_ALLOC_FOUND = 0,
    FAT32_ALLOC_FULL,
    FAT32_ALLOC_CORRUPT,
    FAT32_ALLOC_IO_ERROR,
};

enum fat32_fat_update_result {
    FAT32_FAT_UPDATE_OK = 0,
    FAT32_FAT_UPDATE_MISMATCH,
    FAT32_FAT_UPDATE_IO_ERROR,
};

static bool fat_copy_entry_location(const struct fat32_mount *mount,
                                    uint8_t copy, uint32_t cluster,
                                    uint64_t *lba, size_t *offset) {
    if (!mount || !lba || !offset || !mount->fat_count ||
        copy >= mount->fat_count || !cluster_valid(mount, cluster))
        return false;

    uint64_t byte_offset = (uint64_t)cluster * sizeof(uint32_t);
    uint64_t sector_offset = byte_offset / FAT32_SECTOR_BYTES;
    if (sector_offset >= mount->fat_sectors) return false;

    uint64_t copy_offset;
    uint64_t base_lba;
    if (!multiply_u64(copy, mount->fat_sectors, &copy_offset) ||
        !add_u64(mount->fat_base_lba, copy_offset, &base_lba) ||
        !add_u64(base_lba, sector_offset, lba) ||
        *lba >= mount->data_lba)
        return false;
    *offset = (size_t)(byte_offset % FAT32_SECTOR_BYTES);
    return *offset <= FAT32_SECTOR_BYTES - sizeof(uint32_t);
}

static bool read_fat_entry_copy_locked(struct fat32_mount *mount, uint8_t copy,
                                       uint32_t cluster, uint32_t *raw) {
    uint64_t lba;
    size_t offset;
    if (!raw || !fat_copy_entry_location(mount, copy, cluster, &lba, &offset))
        return false;
    uint8_t *sector = NULL;
    if (!read_sector_locked(mount, lba, &sector)) return false;
    *raw = read_le32(sector + offset);
    return true;
}

static enum fat32_fat_update_result set_fat_entry_locked(
        struct fat32_mount *mount, uint32_t cluster, uint32_t expected,
        uint32_t value) {
    if (!mount || !mount->fat_count || expected > 0x0fffffffU ||
        value > 0x0fffffffU || !cluster_valid(mount, cluster))
        return FAT32_FAT_UPDATE_MISMATCH;

    uint8_t first = mount->fat_mirroring ? 0U : mount->active_fat;
    uint8_t copies = mount->fat_mirroring ? mount->fat_count : 1U;
    if (first >= mount->fat_count || copies > mount->fat_count - first)
        return FAT32_FAT_UPDATE_MISMATCH;

    /* Preflight every authoritative copy before mutating any of them.  The
     * global FAT32 I/O owner keeps the observed entries stable through the
     * write pass; a mirrored mismatch therefore fails closed before mutation. */
    for (uint8_t index = 0; index < copies; index++) {
        uint32_t raw;
        if (!read_fat_entry_copy_locked(mount, (uint8_t)(first + index),
                                        cluster, &raw))
            return FAT32_FAT_UPDATE_IO_ERROR;
        if ((raw & 0x0fffffffU) != expected)
            return FAT32_FAT_UPDATE_MISMATCH;
    }

    bool mutated = false;
    for (uint8_t index = 0; index < copies; index++) {
        uint8_t copy = (uint8_t)(first + index);
        uint64_t lba;
        size_t offset;
        if (!fat_copy_entry_location(mount, copy, cluster, &lba, &offset)) {
            if (mutated) mount->failed = true;
            return mutated ? FAT32_FAT_UPDATE_IO_ERROR :
                             FAT32_FAT_UPDATE_MISMATCH;
        }
        uint8_t *sector = NULL;
        if (!read_sector_locked(mount, lba, &sector))
            return FAT32_FAT_UPDATE_IO_ERROR;
        uint32_t raw = read_le32(sector + offset);
        if ((raw & 0x0fffffffU) != expected) {
            /* A mismatch after an earlier copy was written has already made
             * the authoritative mirror set divergent.  It is not a
             * recoverable compare failure: keep all future I/O fail-closed. */
            if (mutated) mount->failed = true;
            return mutated ? FAT32_FAT_UPDATE_IO_ERROR :
                             FAT32_FAT_UPDATE_MISMATCH;
        }
        write_le32(sector + offset, (raw & 0xf0000000U) | value);
        if (!write_sector_locked(mount, lba))
            return FAT32_FAT_UPDATE_IO_ERROR;
        mutated = true;
    }
    return FAT32_FAT_UPDATE_OK;
}

static enum fat32_alloc_result find_free_cluster_locked(
        struct fat32_mount *mount, uint32_t *cluster_out) {
    if (!mount || !cluster_out || !mount->fat_count ||
        mount->active_fat >= mount->fat_count)
        return FAT32_ALLOC_CORRUPT;

    uint32_t cluster = FAT32_CLUSTER_FIRST;
    uint32_t last = mount->cluster_count + 1U;
    while (cluster <= last) {
        uint64_t lba;
        size_t offset;
        if (!fat_copy_entry_location(mount, mount->active_fat, cluster,
                                     &lba, &offset))
            return FAT32_ALLOC_CORRUPT;
        uint8_t *sector = NULL;
        if (!read_sector_locked(mount, lba, &sector))
            return FAT32_ALLOC_IO_ERROR;

        size_t entry = offset / sizeof(uint32_t);
        for (; entry < FAT32_SECTOR_BYTES / sizeof(uint32_t) &&
               cluster <= last; entry++, cluster++) {
            uint32_t raw = read_le32(sector + entry * sizeof(uint32_t));
            if ((raw & 0x0fffffffU) != 0U) continue;

            if (mount->fat_mirroring) {
                for (uint8_t copy = 0; copy < mount->fat_count; copy++) {
                    if (copy == mount->active_fat) continue;
                    uint32_t mirror_raw;
                    if (!read_fat_entry_copy_locked(mount, copy, cluster,
                                                    &mirror_raw))
                        return FAT32_ALLOC_IO_ERROR;
                    if ((mirror_raw & 0x0fffffffU) != 0U)
                        return FAT32_ALLOC_CORRUPT;
                }
            }
            *cluster_out = cluster;
            return FAT32_ALLOC_FOUND;
        }
    }
    return FAT32_ALLOC_FULL;
}

struct fat32_cycle_guard {
    uint32_t slow;
    uint32_t fast;
    uint32_t steps;
    bool fast_finished;
};

static void cycle_guard_init(struct fat32_cycle_guard *guard,
                             uint32_t start) {
    *guard = (struct fat32_cycle_guard) {
        .slow = start,
        .fast = start,
    };
}

/* Advance a Floyd cursor once for each step taken by the caller. */
static bool cycle_guard_advance_locked(struct fat32_mount *mount,
                                       struct fat32_cycle_guard *guard) {
    if (++guard->steps > mount->cluster_count) return false;

    uint32_t next;
    enum fat32_chain_result slow_result =
        next_cluster_locked(mount, guard->slow, &next);
    if (slow_result == FAT32_CHAIN_NEXT) guard->slow = next;
    else if (slow_result == FAT32_CHAIN_EOC) return true;
    else return false;

    if (guard->fast_finished) return true;
    for (uint32_t step = 0; step < 2U; step++) {
        enum fat32_chain_result fast_result =
            next_cluster_locked(mount, guard->fast, &next);
        if (fast_result == FAT32_CHAIN_NEXT) {
            guard->fast = next;
        } else if (fast_result == FAT32_CHAIN_EOC) {
            guard->fast_finished = true;
            return true;
        } else {
            return false;
        }
    }
    return guard->slow != guard->fast;
}

enum fat32_extend_result {
    FAT32_EXTEND_OK = 0,
    FAT32_EXTEND_FULL,
    FAT32_EXTEND_CORRUPT,
    FAT32_EXTEND_IO_ERROR,
};

struct fat32_chain_extension {
    uint32_t old_tail;
    uint32_t old_eoc;
    uint32_t new_cluster;
    bool active;
};

struct fat32_chain_extent {
    uint32_t tail;
    uint32_t eoc;
    uint64_t clusters;
};

static enum fat32_extend_result file_chain_extent_locked(
        struct fat32_mount *mount, const struct fat32_node *node,
        struct fat32_chain_extent *extent) {
    if (!mount || !node || !extent || !node->size ||
        !cluster_valid(mount, node->first_cluster) || !mount->fat_count ||
        mount->active_fat >= mount->fat_count)
        return FAT32_EXTEND_CORRUPT;

    uint64_t cluster_bytes =
        (uint64_t)mount->sectors_per_cluster * FAT32_SECTOR_BYTES;
    if (!cluster_bytes) return FAT32_EXTEND_CORRUPT;
    uint64_t needed = ((uint64_t)node->size + cluster_bytes - 1U) /
                      cluster_bytes;
    if (!needed || needed > mount->cluster_count)
        return FAT32_EXTEND_CORRUPT;

    uint32_t cluster = node->first_cluster;
    uint64_t clusters = 1U;
    struct fat32_cycle_guard guard;
    cycle_guard_init(&guard, cluster);
    for (;;) {
        uint32_t raw;
        if (!read_fat_entry_copy_locked(mount, mount->active_fat,
                                        cluster, &raw))
            return mount->failed ? FAT32_EXTEND_IO_ERROR :
                                   FAT32_EXTEND_CORRUPT;
        uint32_t value = raw & 0x0fffffffU;
        if (mount->fat_mirroring) {
            for (uint8_t copy = 0; copy < mount->fat_count; copy++) {
                if (copy == mount->active_fat) continue;
                uint32_t mirror_raw;
                if (!read_fat_entry_copy_locked(mount, copy, cluster,
                                                &mirror_raw))
                    return mount->failed ? FAT32_EXTEND_IO_ERROR :
                                           FAT32_EXTEND_CORRUPT;
                if ((mirror_raw & 0x0fffffffU) != value)
                    return FAT32_EXTEND_CORRUPT;
            }
        }
        if (value >= FAT32_CLUSTER_EOC_MIN) {
            if (clusters < needed) return FAT32_EXTEND_CORRUPT;
            *extent = (struct fat32_chain_extent) {
                .tail = cluster,
                .eoc = value,
                .clusters = clusters,
            };
            return FAT32_EXTEND_OK;
        }

        uint32_t next;
        enum fat32_chain_result result = classify_fat_entry(
            mount, raw, &next);
        if (result != FAT32_CHAIN_NEXT ||
            !cycle_guard_advance_locked(mount, &guard))
            return mount->failed ? FAT32_EXTEND_IO_ERROR :
                                   FAT32_EXTEND_CORRUPT;
        if (++clusters > mount->cluster_count)
            return FAT32_EXTEND_CORRUPT;
        cluster = next;
    }
}

static enum fat32_extend_result file_tail_locked(
        struct fat32_mount *mount, const struct fat32_node *node,
        uint32_t *tail_out, uint32_t *eoc_out) {
    if (!tail_out || !eoc_out) return FAT32_EXTEND_CORRUPT;
    struct fat32_chain_extent extent;
    enum fat32_extend_result result =
        file_chain_extent_locked(mount, node, &extent);
    if (result != FAT32_EXTEND_OK) return result;
    *tail_out = extent.tail;
    *eoc_out = extent.eoc;
    return FAT32_EXTEND_OK;
}

static enum fat32_extend_result extend_file_chain_one_locked(
        struct fat32_mount *mount, const struct fat32_node *node,
        struct fat32_chain_extension *extension) {
    if (!extension) return FAT32_EXTEND_CORRUPT;
    *extension = (struct fat32_chain_extension){0};

    uint32_t tail, old_eoc;
    enum fat32_extend_result tail_result =
        file_tail_locked(mount, node, &tail, &old_eoc);
    if (tail_result != FAT32_EXTEND_OK) return tail_result;

    uint32_t free_cluster;
    enum fat32_alloc_result alloc =
        find_free_cluster_locked(mount, &free_cluster);
    if (alloc == FAT32_ALLOC_FULL) return FAT32_EXTEND_FULL;
    if (alloc == FAT32_ALLOC_IO_ERROR) return FAT32_EXTEND_IO_ERROR;
    if (alloc != FAT32_ALLOC_FOUND) return FAT32_EXTEND_CORRUPT;

    enum fat32_fat_update_result reserve = set_fat_entry_locked(
        mount, free_cluster, 0U, FAT32_CLUSTER_EOC);
    if (reserve == FAT32_FAT_UPDATE_IO_ERROR) return FAT32_EXTEND_IO_ERROR;
    if (reserve != FAT32_FAT_UPDATE_OK) return FAT32_EXTEND_CORRUPT;

    enum fat32_fat_update_result link = set_fat_entry_locked(
        mount, tail, old_eoc, free_cluster);
    if (link != FAT32_FAT_UPDATE_OK) {
        if (!mount->failed) {
            enum fat32_fat_update_result release = set_fat_entry_locked(
                mount, free_cluster, FAT32_CLUSTER_EOC, 0U);
            if (release != FAT32_FAT_UPDATE_OK) mount->failed = true;
        }
        if (link == FAT32_FAT_UPDATE_IO_ERROR || mount->failed)
            return FAT32_EXTEND_IO_ERROR;
        return FAT32_EXTEND_CORRUPT;
    }

    *extension = (struct fat32_chain_extension) {
        .old_tail = tail,
        .old_eoc = old_eoc,
        .new_cluster = free_cluster,
        .active = true,
    };
    return FAT32_EXTEND_OK;
}

static bool rollback_chain_extension_locked(
        struct fat32_mount *mount, struct fat32_chain_extension *extension) {
    if (!mount || !extension || !extension->active || mount->failed)
        return false;
    if (set_fat_entry_locked(mount, extension->old_tail,
                             extension->new_cluster, extension->old_eoc) !=
        FAT32_FAT_UPDATE_OK) {
        mount->failed = true;
        return false;
    }
    if (set_fat_entry_locked(mount, extension->new_cluster,
                             FAT32_CLUSTER_EOC, 0U) != FAT32_FAT_UPDATE_OK) {
        mount->failed = true;
        return false;
    }
    extension->active = false;
    return true;
}

static bool rollback_chain_extensions_locked(
        struct fat32_mount *mount, struct fat32_chain_extension *extensions,
        size_t count) {
    if (!mount || (!extensions && count)) return false;
    while (count) {
        struct fat32_chain_extension *extension = &extensions[count - 1U];
        if (extension->active &&
            !rollback_chain_extension_locked(mount, extension))
            return false;
        count--;
    }
    return true;
}

static bool valid_short_char(uint8_t value) {
    if (value < 0x21U || value > 0x7eU) return false;
    switch (value) {
        case '"': case '*': case '+': case ',': case '/': case ':':
        case ';': case '<': case '=': case '>': case '?': case '[':
        case '\\': case ']': case '|':
            return false;
        default:
            return true;
    }
}

static uint8_t short_upper(uint8_t value) {
    return value >= 'a' && value <= 'z' ? (uint8_t)(value - 'a' + 'A')
                                        : value;
}

static bool make_short_name(const char *component, size_t length,
                            uint8_t name[FAT32_SHORT_NAME_BYTES]) {
    if (!component || !length || length > 12U ||
        (length == 1U && component[0] == '.') ||
        (length == 2U && component[0] == '.' && component[1] == '.'))
        return false;
    memset(name, ' ', FAT32_SHORT_NAME_BYTES);
    size_t dot = length;
    for (size_t i = 0; i < length; i++) {
        if (component[i] == '.') {
            if (dot != length) return false;
            dot = i;
        } else if (!valid_short_char((uint8_t)component[i])) {
            return false;
        }
    }
    size_t base = dot;
    size_t extension = dot == length ? 0U : length - dot - 1U;
    if (!base || base > 8U || extension > 3U ||
        (dot != length && !extension))
        return false;
    for (size_t i = 0; i < base; i++)
        name[i] = short_upper((uint8_t)component[i]);
    for (size_t i = 0; i < extension; i++)
        name[8U + i] = short_upper((uint8_t)component[dot + 1U + i]);
    return true;
}

static bool node_from_entry(const struct fat32_mount *mount,
                            const uint8_t *entry, uint64_t dirent_lba,
                            uint16_t dirent_offset,
                            struct fat32_node *node) {
    uint32_t cluster = ((uint32_t)read_le16(entry + 20U) << 16) |
                       read_le16(entry + 26U);
    cluster &= 0x0fffffffU;
    uint32_t size = read_le32(entry + 28U);
    uint8_t attributes = entry[11];
    bool directory = (attributes & FAT32_ATTRIBUTE_DIRECTORY) != 0;
    if (directory) {
        if (!cluster_valid(mount, cluster)) return false;
    } else if ((size == 0U && cluster != 0U) ||
               (size != 0U && !cluster_valid(mount, cluster))) {
        return false;
    }
    if (dirent_offset > FAT32_SECTOR_BYTES - FAT32_DIRECTORY_ENTRY_BYTES ||
        (dirent_offset % FAT32_DIRECTORY_ENTRY_BYTES) != 0U)
        return false;
    *node = (struct fat32_node) {
        .dirent_lba = dirent_lba,
        .first_cluster = cluster,
        .size = size,
        .dirent_offset = dirent_offset,
        .attributes = attributes,
    };
    return true;
}

static bool directory_find_locked(struct fat32_mount *mount,
                                  uint32_t directory_cluster,
                                  const uint8_t name[FAT32_SHORT_NAME_BYTES],
                                  struct fat32_node *node) {
    if (!cluster_valid(mount, directory_cluster)) return false;
    uint32_t cluster = directory_cluster;
    struct fat32_cycle_guard guard;
    cycle_guard_init(&guard, cluster);

    for (;;) {
        uint64_t base_lba;
        if (!cluster_lba(mount, cluster, &base_lba)) return false;
        for (uint32_t sector_index = 0;
             sector_index < mount->sectors_per_cluster; sector_index++) {
            uint8_t *sector = NULL;
            if (!read_sector_locked(mount, base_lba + sector_index, &sector))
                return false;
            for (size_t offset = 0; offset < FAT32_SECTOR_BYTES;
                 offset += FAT32_DIRECTORY_ENTRY_BYTES) {
                const uint8_t *entry = sector + offset;
                if (entry[0] == 0U) return false;
                if (entry[0] == 0xe5U || entry[11] == FAT32_ATTRIBUTE_LFN ||
                    (entry[11] & FAT32_ATTRIBUTE_VOLUME))
                    continue;
                if (memcmp(entry, name, FAT32_SHORT_NAME_BYTES) == 0)
                    return node_from_entry(
                        mount, entry, base_lba + sector_index,
                        (uint16_t)offset, node);
            }
        }

        uint32_t next;
        if (next_cluster_locked(mount, cluster, &next) != FAT32_CHAIN_NEXT ||
            !cycle_guard_advance_locked(mount, &guard))
            return false;
        cluster = next;
    }
}

static bool validate_file_chain_locked(struct fat32_mount *mount,
                                       const struct fat32_node *node) {
    if (node->attributes & FAT32_ATTRIBUTE_DIRECTORY) return false;
    if (!node->size) return node->first_cluster == 0U;
    struct fat32_chain_extent extent;
    return file_chain_extent_locked(mount, node, &extent) ==
           FAT32_EXTEND_OK;
}

bool fat32_lookup(struct fat32_mount *mount, const char *path,
                  struct fat32_file *file) {
    if (!mount || !path || !file || file->active) return false;
    while (*path == '/') path++;
    if (!*path) return false;

    if (!spin_trylock(&fat32_io_lock)) return false;
    if (!mount->active || mount->unmounting || mount->failed ||
        atomic_load_explicit(&mount->open_files,
                             memory_order_relaxed) == UINT32_MAX) {
        spin_unlock(&fat32_io_lock);
        return false;
    }

    uint32_t directory = mount->root_cluster;
    uint32_t components = 0;
    struct fat32_node node = {0};
    bool ok = true;
    while (*path && ok) {
        if (++components > FAT32_MAX_PATH_COMPONENTS) {
            ok = false;
            break;
        }
        const char *start = path;
        while (*path && *path != '/') path++;
        size_t length = (size_t)(path - start);
        if (*path == '/') {
            path++;
            if (!*path || *path == '/') {
                ok = false;
                break;
            }
        }
        if (!length) {
            ok = false;
            break;
        }
        if (length == 1U && start[0] == '.') continue;
        if (length == 2U && start[0] == '.' && start[1] == '.') {
            ok = false;
            break;
        }
        uint8_t name[FAT32_SHORT_NAME_BYTES];
        ok = make_short_name(start, length, name) &&
             directory_find_locked(mount, directory, name, &node);
        if (!ok) break;
        if (*path) {
            if (!(node.attributes & FAT32_ATTRIBUTE_DIRECTORY)) {
                ok = false;
                break;
            }
            directory = node.first_cluster;
        }
    }
    if (ok)
        ok = components && !(node.attributes & FAT32_ATTRIBUTE_DIRECTORY) &&
             validate_file_chain_locked(mount, &node);
    if (ok) {
        atomic_fetch_add_explicit(&mount->open_files, 1U,
                                  memory_order_release);
        *file = (struct fat32_file) {
            .mount = mount,
            .node = node,
            .read_cluster_index = 0,
            .read_cluster = node.first_cluster,
            .read_cursor_valid = node.size != 0U,
            .active = true,
        };
    }
    spin_unlock(&fat32_io_lock);
    return ok;
}

int64_t fat32_read(struct fat32_file *file, uint64_t offset,
                   void *buffer, size_t length) {
    if (!file || !file->active || !file->mount || (!buffer && length))
        return -22;
    struct fat32_mount *mount = file->mount;
    if (offset >= file->node.size || !length) return 0;
    uint64_t available = (uint64_t)file->node.size - offset;
    size_t count = length;
    if ((uint64_t)count > available) count = (size_t)available;

    if (!spin_trylock(&fat32_io_lock)) return -16;
    if (!file->active || file->mount != mount ||
        !mount->active || mount->unmounting || mount->failed ||
        (file->node.size && !cluster_valid(mount, file->node.first_cluster))) {
        spin_unlock(&fat32_io_lock);
        return -5;
    }

    uint64_t cluster_bytes =
        (uint64_t)mount->sectors_per_cluster * FAT32_SECTOR_BYTES;
    uint64_t target_cluster_index = offset / cluster_bytes;
    uint64_t offset_in_cluster = offset % cluster_bytes;
    uint64_t cluster_index = 0;
    uint32_t cluster = file->node.first_cluster;
    if (file->read_cursor_valid &&
        file->read_cluster_index <= target_cluster_index &&
        cluster_valid(mount, file->read_cluster)) {
        cluster_index = file->read_cluster_index;
        cluster = file->read_cluster;
    }

    /* fat32_lookup() validates the complete chain before publishing a handle.
     * Reads therefore do not need to rerun Floyd cycle detection for every
     * positional access.  target_cluster_index is bounded by node.size, so a
     * corrupted post-open link still cannot create an unbounded traversal. */
    bool ok = true;
    while (cluster_index < target_cluster_index) {
        uint32_t next;
        if (next_cluster_locked(mount, cluster, &next) != FAT32_CHAIN_NEXT) {
            ok = false;
            break;
        }
        cluster = next;
        cluster_index++;
    }
    if (ok) {
        file->read_cluster_index = cluster_index;
        file->read_cluster = cluster;
        file->read_cursor_valid = true;
    }

    uint8_t *destination = buffer;
    size_t remaining = count;
    while (ok && remaining) {
        uint64_t base_lba;
        if (!cluster_lba(mount, cluster, &base_lba)) {
            ok = false;
            break;
        }
        uint32_t sector_index =
            (uint32_t)(offset_in_cluster / FAT32_SECTOR_BYTES);
        size_t byte_offset = (size_t)(offset_in_cluster % FAT32_SECTOR_BYTES);
        while (sector_index < mount->sectors_per_cluster && remaining) {
            uint8_t *sector = NULL;
            if (!read_sector_locked(mount, base_lba + sector_index, &sector)) {
                ok = false;
                break;
            }
            size_t chunk = FAT32_SECTOR_BYTES - byte_offset;
            if (chunk > remaining) chunk = remaining;
            memcpy(destination, sector + byte_offset, chunk);
            destination += chunk;
            remaining -= chunk;
            sector_index++;
            byte_offset = 0;
        }
        offset_in_cluster = 0;
        if (!remaining || !ok) break;
        uint32_t next;
        if (next_cluster_locked(mount, cluster, &next) != FAT32_CHAIN_NEXT) {
            ok = false;
            break;
        }
        cluster = next;
        cluster_index++;
        file->read_cluster_index = cluster_index;
        file->read_cluster = cluster;
        file->read_cursor_valid = true;
    }
    if (!ok) file->read_cursor_valid = false;
    spin_unlock(&fat32_io_lock);
    return ok ? (int64_t)count : -5;
}

static bool file_dirent_matches_locked(struct fat32_mount *mount,
                                      const struct fat32_node *node,
                                      uint8_t **sector_out) {
    if (!mount || !node || !sector_out ||
        node->dirent_lba >= mount->total_sectors ||
        node->dirent_offset > FAT32_SECTOR_BYTES - FAT32_DIRECTORY_ENTRY_BYTES ||
        (node->dirent_offset % FAT32_DIRECTORY_ENTRY_BYTES) != 0U)
        return false;

    uint8_t *sector = NULL;
    if (!read_sector_locked(mount, node->dirent_lba, &sector))
        return false;
    const uint8_t *entry = sector + node->dirent_offset;
    if (entry[0] == 0U || entry[0] == 0xe5U ||
        entry[11] == FAT32_ATTRIBUTE_LFN ||
        (entry[11] & FAT32_ATTRIBUTE_VOLUME))
        return false;

    uint32_t cluster = ((uint32_t)read_le16(entry + 20U) << 16) |
                       read_le16(entry + 26U);
    cluster &= 0x0fffffffU;
    if (cluster != node->first_cluster ||
        read_le32(entry + 28U) != node->size ||
        entry[11] != node->attributes)
        return false;

    *sector_out = sector;
    return true;
}

static bool update_file_size_locked(struct fat32_mount *mount,
                                    struct fat32_node *node,
                                    uint32_t new_size) {
    uint8_t *sector = NULL;
    if (!file_dirent_matches_locked(mount, node, &sector))
        return false;
    write_le32(sector + node->dirent_offset + 28U, new_size);
    if (!write_sector_locked(mount, node->dirent_lba))
        return false;
    node->size = new_size;
    return true;
}

int64_t fat32_write(struct fat32_file *file, uint64_t offset,
                    const void *buffer, size_t length) {
    if (!file || !file->active || !file->mount || (!buffer && length))
        return -22;
    if (!length) return 0;
    if (file->node.attributes & FAT32_ATTRIBUTE_READ_ONLY) return -30;
    if (offset > file->node.size) return -27;
    if ((uint64_t)length > UINT32_MAX - offset) return -27;
    uint64_t end = offset + (uint64_t)length;
    bool extending = end > file->node.size;
    if (extending && offset != file->node.size) return -27;

    struct fat32_mount *mount = file->mount;
    if (!spin_trylock(&fat32_io_lock)) return -16;
    if (!file->active || file->mount != mount ||
        !mount->active || mount->unmounting || mount->failed ||
        !mount->volume.device ||
        (file->node.size && !cluster_valid(mount, file->node.first_cluster))) {
        spin_unlock(&fat32_io_lock);
        return -5;
    }
    if (mount->volume.device->read_only) {
        spin_unlock(&fat32_io_lock);
        return -30;
    }
    if (!mount->volume.device->flush_supported) {
        /* This milestone has no FUA/write-through contract.  Letting data or
         * metadata mutate and only then discovering that durability cannot be
         * requested would make a reported syscall failure non-retryable. */
        spin_unlock(&fat32_io_lock);
        return -95;
    }

    /* A successful or partial write may change the chain/size observed by a
     * later positional read.  Drop the acceleration state before mutation; a
     * subsequent read will rebuild it from the validated first cluster. */
    file->read_cursor_valid = false;

    uint64_t cluster_bytes =
        (uint64_t)mount->sectors_per_cluster * FAT32_SECTOR_BYTES;
    struct fat32_chain_extension
        extensions[FAT32_MAX_WRITE_ALLOC_CLUSTERS] = {0};
    size_t extension_count = 0;
    if (extending) {
        if (!file->node.size || !cluster_bytes) {
            spin_unlock(&fat32_io_lock);
            return -27;
        }
        struct fat32_chain_extent extent;
        enum fat32_extend_result extent_result =
            file_chain_extent_locked(mount, &file->node, &extent);
        if (extent_result != FAT32_EXTEND_OK) {
            spin_unlock(&fat32_io_lock);
            return -5;
        }
        uint64_t allocated_clusters = extent.clusters;
        uint64_t needed_clusters = (end + cluster_bytes - 1U) / cluster_bytes;
        uint64_t additional = needed_clusters > allocated_clusters
            ? needed_clusters - allocated_clusters : 0U;
        if (additional > FAT32_MAX_WRITE_ALLOC_CLUSTERS) {
            spin_unlock(&fat32_io_lock);
            return -27;
        }
        uint8_t *unused = NULL;
        if (!file_dirent_matches_locked(mount, &file->node, &unused)) {
            spin_unlock(&fat32_io_lock);
            return -5;
        }
        while (extension_count < (size_t)additional) {
            enum fat32_extend_result result = extend_file_chain_one_locked(
                mount, &file->node, &extensions[extension_count]);
            if (result != FAT32_EXTEND_OK) {
                bool rolled_back = mount->failed ||
                    rollback_chain_extensions_locked(
                        mount, extensions, extension_count);
                spin_unlock(&fat32_io_lock);
                if (result == FAT32_EXTEND_FULL && rolled_back &&
                    !mount->failed)
                    return -28;
                return -5;
            }
            extension_count++;
        }
    }
    uint64_t skip_clusters = offset / cluster_bytes;
    uint64_t offset_in_cluster = offset % cluster_bytes;
    uint32_t cluster = file->node.first_cluster;
    struct fat32_cycle_guard guard;
    cycle_guard_init(&guard, cluster);
    bool ok = true;
    for (uint64_t skipped = 0; skipped < skip_clusters; skipped++) {
        uint32_t next;
        if (next_cluster_locked(mount, cluster, &next) != FAT32_CHAIN_NEXT ||
            !cycle_guard_advance_locked(mount, &guard)) {
            ok = false;
            break;
        }
        cluster = next;
    }

    const uint8_t *source = buffer;
    size_t remaining = length;
    size_t committed = 0;
    while (ok && remaining) {
        uint64_t base_lba;
        if (!cluster_lba(mount, cluster, &base_lba)) {
            ok = false;
            break;
        }
        uint32_t sector_index =
            (uint32_t)(offset_in_cluster / FAT32_SECTOR_BYTES);
        size_t byte_offset = (size_t)(offset_in_cluster % FAT32_SECTOR_BYTES);
        while (sector_index < mount->sectors_per_cluster && remaining) {
            size_t chunk = FAT32_SECTOR_BYTES - byte_offset;
            if (chunk > remaining) chunk = remaining;

            uint8_t *sector = mount->sector.cpu_addr;
            if (byte_offset || chunk != FAT32_SECTOR_BYTES) {
                if (!read_sector_locked(mount, base_lba + sector_index,
                                        &sector)) {
                    ok = false;
                    break;
                }
            }
            memcpy(sector + byte_offset, source, chunk);
            if (!write_sector_locked(mount, base_lba + sector_index)) {
                ok = false;
                break;
            }
            source += chunk;
            remaining -= chunk;
            committed += chunk;
            sector_index++;
            byte_offset = 0;
        }
        offset_in_cluster = 0;
        if (!remaining || !ok) break;
        uint32_t next;
        if (next_cluster_locked(mount, cluster, &next) != FAT32_CHAIN_NEXT ||
            !cycle_guard_advance_locked(mount, &guard)) {
            ok = false;
            break;
        }
        cluster = next;
    }
    if (ok && extending) {
        if (committed != length ||
            !update_file_size_locked(mount, &file->node, (uint32_t)end))
            ok = false;
    }
    if (!ok && extension_count && !mount->failed)
        (void)rollback_chain_extensions_locked(
            mount, extensions, extension_count);
    spin_unlock(&fat32_io_lock);
    if (ok) return (int64_t)committed;
    if (extending) return -5;
    return committed ? (int64_t)committed : -5;
}

bool fat32_flush(struct fat32_mount *mount) {
    if (!mount) return false;
    if (!spin_trylock(&fat32_io_lock)) return false;
    bool ok = mount->active && !mount->unmounting && !mount->failed &&
              mount->volume.active && mount->volume.device &&
              mount->volume.device->flush_supported && flush_locked(mount);
    spin_unlock(&fat32_io_lock);
    return ok;
}

bool fat32_close(struct fat32_file *file) {
    if (!file || !file->active || !file->mount) return false;
    struct fat32_mount *mount = file->mount;
    if (!mount->active) return false;

    uint32_t open = atomic_load_explicit(&mount->open_files,
                                         memory_order_acquire);
    do {
        if (!open) return false;
    } while (!atomic_compare_exchange_weak_explicit(
        &mount->open_files, &open, open - 1U,
        memory_order_acq_rel, memory_order_acquire));
    *file = (struct fat32_file){0};
    return true;
}

static void make_test_boot(uint8_t sector[FAT32_SECTOR_BYTES]) {
    memset(sector, 0, FAT32_SECTOR_BYTES);
    sector[0] = 0xeb;
    write_le16(sector + BPB_BYTES_PER_SECTOR, FAT32_SECTOR_BYTES);
    sector[BPB_SECTORS_PER_CLUSTER] = 1;
    write_le16(sector + BPB_RESERVED_SECTORS, 32);
    sector[BPB_FAT_COUNT] = 2;
    sector[BPB_MEDIA] = 0xf8;
    write_le32(sector + BPB_TOTAL_SECTORS_32, 70000);
    write_le32(sector + BPB_FAT_SECTORS_32, 544);
    write_le32(sector + BPB_ROOT_CLUSTER, 2);
    write_le16(sector + BPB_FSINFO_SECTOR, 1);
    write_le16(sector + BPB_BACKUP_BOOT_SECTOR, 6);
    sector[510] = 0x55;
    sector[511] = 0xaa;
}

struct fat32_test_backend {
    struct block_request request;
    uint8_t *stored_sectors;
    uint8_t *stored_fats;
    uint32_t reads;
    uint32_t fat_reads;
    uint32_t flushes;
    uint32_t fat_writes;
    uint8_t stored_mask;
    uint8_t fat_stored_mask;
    bool pending;
    bool kicked;
    bool cycle;
    bool inject_post_write_mirror_mismatch;
    bool fail_flush;
};

static void test_directory_entry(uint8_t *entry, const char name[11],
                                 uint8_t attributes, uint32_t cluster,
                                 uint32_t size) {
    memcpy(entry, name, FAT32_SHORT_NAME_BYTES);
    entry[11] = attributes;
    write_le16(entry + 20U, (uint16_t)(cluster >> 16));
    write_le16(entry + 26U, (uint16_t)cluster);
    write_le32(entry + 28U, size);
}

static uint8_t test_chain_byte(uint32_t offset) {
    return (uint8_t)(7U + offset * 13U);
}

static int test_data_slot(uint64_t lba) {
    if (lba >= 1120U && lba <= 1123U) return (int)(lba - 1120U);
    if (lba >= 1128U && lba <= 1131U) return 4 + (int)(lba - 1128U);
    return -1;
}

static int test_fat_slot(uint64_t lba) {
    if (lba == 32U) return 0;
    if (lba == 576U) return 1;
    return -1;
}

static bool test_generate_sector(struct fat32_test_backend *backend,
                                 uint64_t lba, uint8_t *sector) {
    static const char hello[] = "Hello from FAT32!\n";
    static const char inner[] = "Inner file\n";
    int slot = test_data_slot(lba);
    if (slot >= 0 && backend->stored_sectors &&
        (backend->stored_mask & (uint8_t)(1U << slot))) {
        memcpy(sector, backend->stored_sectors +
               (size_t)slot * FAT32_SECTOR_BYTES, FAT32_SECTOR_BYTES);
        return true;
    }
    int fat_slot = test_fat_slot(lba);
    if (fat_slot >= 0 && backend->stored_fats &&
        (backend->fat_stored_mask & (uint8_t)(1U << fat_slot))) {
        memcpy(sector, backend->stored_fats +
               (size_t)fat_slot * FAT32_SECTOR_BYTES, FAT32_SECTOR_BYTES);
        if (fat_slot == 1 && backend->inject_post_write_mirror_mismatch &&
            backend->fat_writes)
            write_le32(sector + 10U * sizeof(uint32_t), 9U);
        return true;
    }
    memset(sector, 0, FAT32_SECTOR_BYTES);
    if (fat_slot >= 0) {
        write_le32(sector + 0U * 4U, 0x0ffffff8U);
        write_le32(sector + 1U * 4U, 0x0fffffffU);
        write_le32(sector + 2U * 4U, 0x0fffffffU);
        write_le32(sector + 3U * 4U, 0x0fffffffU);
        write_le32(sector + 4U * 4U, 5U);
        write_le32(sector + 5U * 4U, 0x0fffffffU);
        write_le32(sector + 6U * 4U, 0x0fffffffU);
        write_le32(sector + 7U * 4U, 0x0fffffffU);
        write_le32(sector + 8U * 4U, backend->cycle ? 9U : 0x0fffffffU);
        write_le32(sector + 9U * 4U, backend->cycle ? 8U : 0x0fffffffU);
        write_le32(sector + 10U * 4U, 0xa0000000U);
        if (fat_slot == 1 && backend->inject_post_write_mirror_mismatch &&
            backend->fat_writes)
            write_le32(sector + 10U * sizeof(uint32_t), 9U);
        return true;
    }
    if (lba == 1120U) {
        uint8_t *entry = sector;
        test_directory_entry(entry, "GHOST   TXT", 0x20U, 3U, 1U);
        entry[0] = 0xe5U;
        entry += FAT32_DIRECTORY_ENTRY_BYTES;
        test_directory_entry(entry, "GHOST   TXT", FAT32_ATTRIBUTE_LFN,
                             3U, 1U);
        entry += FAT32_DIRECTORY_ENTRY_BYTES;
        test_directory_entry(entry, "GHOST   TXT", FAT32_ATTRIBUTE_VOLUME,
                             0U, 0U);
        entry += FAT32_DIRECTORY_ENTRY_BYTES;
        test_directory_entry(entry, "HELLO   TXT", 0x20U, 3U,
                             sizeof(hello) - 1U);
        entry += FAT32_DIRECTORY_ENTRY_BYTES;
        test_directory_entry(entry, "CHAIN   BIN", 0x20U, 4U, 700U);
        entry += FAT32_DIRECTORY_ENTRY_BYTES;
        test_directory_entry(entry, "DIR        ", FAT32_ATTRIBUTE_DIRECTORY,
                             6U, 0U);
        entry += FAT32_DIRECTORY_ENTRY_BYTES;
        test_directory_entry(entry, "LOOP    BIN", 0x20U, 8U, 1024U);
        entry += FAT32_DIRECTORY_ENTRY_BYTES;
        uint64_t impossible = ((uint64_t)68880U + 1U) * FAT32_SECTOR_BYTES;
        test_directory_entry(entry, "HUGE    BIN", 0x20U, 8U,
                             (uint32_t)impossible);
        return true;
    }
    if (lba == 1121U) {
        memcpy(sector, hello, sizeof(hello) - 1U);
        return true;
    }
    if (lba == 1122U || lba == 1123U) {
        uint32_t base = lba == 1122U ? 0U : FAT32_SECTOR_BYTES;
        for (uint32_t i = 0; i < FAT32_SECTOR_BYTES; i++)
            sector[i] = test_chain_byte(base + i);
        return true;
    }
    if (lba == 1124U) {
        test_directory_entry(sector, ".          ",
                             FAT32_ATTRIBUTE_DIRECTORY, 6U, 0U);
        test_directory_entry(sector + FAT32_DIRECTORY_ENTRY_BYTES,
                             "..         ", FAT32_ATTRIBUTE_DIRECTORY,
                             2U, 0U);
        test_directory_entry(sector + 2U * FAT32_DIRECTORY_ENTRY_BYTES,
                             "INNER   TXT", 0x20U, 7U,
                             sizeof(inner) - 1U);
        return true;
    }
    if (lba == 1125U) {
        memcpy(sector, inner, sizeof(inner) - 1U);
        return true;
    }
    /* Fresh allocator test clusters model ordinary readable disk sectors.
     * Partial writes must be able to RMW an unwritten cluster before it has a
     * stored-sector shadow in the fake backend. */
    if (slot >= 4) return true;
    return false;
}

static bool fat32_test_add(void *context,
                           const struct block_request *request) {
    struct fat32_test_backend *backend = context;
    if (!backend || !request || backend->pending) return false;
    switch (request->operation) {
        case BLOCK_READ:
            if (request->payload_bytes != FAT32_SECTOR_BYTES) return false;
            break;
        case BLOCK_WRITE:
            if (request->payload_bytes != FAT32_SECTOR_BYTES) return false;
            if (test_data_slot(request->lba) >= 0) {
                if (!backend->stored_sectors) return false;
            } else if (test_fat_slot(request->lba) >= 0) {
                if (!backend->stored_fats) return false;
            } else {
                return false;
            }
            break;
        case BLOCK_FLUSH:
            if (request->payload_bytes != 0U) return false;
            break;
        default:
            return false;
    }
    backend->request = *request;
    backend->pending = true;
    return true;
}

static bool fat32_test_kick(void *context) {
    struct fat32_test_backend *backend = context;
    if (!backend->pending || backend->kicked) return false;
    backend->kicked = true;
    return true;
}

static enum block_completion_state fat32_test_poll(
        void *context, struct block_completion *completion) {
    struct fat32_test_backend *backend = context;
    if (!backend->pending || !backend->kicked)
        return BLOCK_COMPLETION_EMPTY;

    enum block_result result = BLOCK_RESULT_OK;
    uint64_t bytes = backend->request.payload_bytes;
    if (backend->request.operation == BLOCK_READ) {
        uint8_t *destination = (uint8_t *)(uintptr_t)
            backend->request.payload_device_address;
        backend->reads++;
        if (test_fat_slot(backend->request.lba) >= 0) backend->fat_reads++;
        if (!test_generate_sector(backend, backend->request.lba, destination)) {
            result = BLOCK_RESULT_IOERR;
            bytes = 0;
        }
    } else if (backend->request.operation == BLOCK_WRITE) {
        int slot = test_data_slot(backend->request.lba);
        int fat_slot = test_fat_slot(backend->request.lba);
        const uint8_t *source = (const uint8_t *)(uintptr_t)
            backend->request.payload_device_address;
        if (slot >= 0 && backend->stored_sectors) {
            memcpy(backend->stored_sectors +
                   (size_t)slot * FAT32_SECTOR_BYTES,
                   source, FAT32_SECTOR_BYTES);
            backend->stored_mask |= (uint8_t)(1U << slot);
        } else if (fat_slot >= 0 && backend->stored_fats) {
            memcpy(backend->stored_fats +
                   (size_t)fat_slot * FAT32_SECTOR_BYTES,
                   source, FAT32_SECTOR_BYTES);
            backend->fat_stored_mask |= (uint8_t)(1U << fat_slot);
            backend->fat_writes++;
        } else {
            result = BLOCK_RESULT_IOERR;
            bytes = 0;
        }
    } else if (backend->request.operation == BLOCK_FLUSH) {
        backend->flushes++;
        bytes = 0;
        if (backend->fail_flush) result = BLOCK_RESULT_IOERR;
    }

    *completion = (struct block_completion) {
        .token = backend->request.token,
        .result = result,
        .bytes = bytes,
    };
    backend->pending = false;
    backend->kicked = false;
    return BLOCK_COMPLETION_READY;
}

static enum block_completion_state fat32_test_wait(
        void *context, uint64_t timeout_ns,
        struct block_completion *completion) {
    if (!timeout_ns) return BLOCK_COMPLETION_ERROR;
    return fat32_test_poll(context, completion);
}

static const struct block_device_ops fat32_test_operations = {
    .add = fat32_test_add,
    .kick = fat32_test_kick,
    .poll = fat32_test_poll,
    .wait = fat32_test_wait,
};

static bool fat32_directory_selftest(void) {
    static uint8_t io_sector[FAT32_SECTOR_BYTES];
    static uint8_t output[700];
    struct fat32_test_backend backend = {0};
    struct block_device device = {0};
    if (!block_device_init(&device, &fat32_test_operations, &backend, 70000U,
                           FAT32_SECTOR_BYTES, false, true))
        return false;
    struct fat32_mount mount = {
        .volume = {
            .device = &device,
            .active = true,
        },
        .sector = {
            .cpu_addr = io_sector,
            .device_addr = (uintptr_t)io_sector,
            .length = sizeof(io_sector),
            .active = true,
        },
        .total_sectors = 70000U,
        .fat_base_lba = 32U,
        .fat_lba = 32U,
        .fat_sectors = 544U,
        .data_lba = 1120U,
        .cluster_count = 68880U,
        .root_cluster = 2U,
        .sectors_per_cluster = 1U,
        .fat_count = 2U,
        .active_fat = 0U,
        .fat_mirroring = true,
        .active = true,
    };

    struct fat32_file hello = {0};
    static const char hello_expected[] = "Hello from FAT32!\n";
    bool hello_open = fat32_lookup(&mount, "hello.txt", &hello);
    bool busy_is_bounded = false;
    if (hello_open) {
        spin_lock(&fat32_io_lock);
        busy_is_bounded = fat32_read(&hello, 0, output, 1) == -16;
        spin_unlock(&fat32_io_lock);
    }
    bool hello_ok = hello_open && busy_is_bounded &&
        fat32_read(&hello, 0, output, sizeof(output)) ==
            (int64_t)(sizeof(hello_expected) - 1U) &&
        memcmp(output, hello_expected, sizeof(hello_expected) - 1U) == 0 &&
        fat32_read(&hello, sizeof(hello_expected) - 1U,
                   output, sizeof(output)) == 0;
    bool close_while_io_owned = false;
    if (hello_ok) {
        spin_lock(&fat32_io_lock);
        close_while_io_owned = fat32_close(&hello);
        spin_unlock(&fat32_io_lock);
    }
    hello_ok = hello_ok && close_while_io_owned;

    struct fat32_file chain = {0};
    bool chain_ok = fat32_lookup(&mount, "/CHAIN.BIN", &chain);
    uint32_t cursor_fat_before = backend.fat_reads;
    if (chain_ok)
        chain_ok = fat32_read(&chain, 0U, output, 1U) == 1 &&
                   output[0] == test_chain_byte(0U);
    uint32_t cursor_fat_at_start = backend.fat_reads;
    if (chain_ok)
        chain_ok = fat32_read(&chain, FAT32_SECTOR_BYTES, output, 1U) == 1 &&
                   output[0] == test_chain_byte(FAT32_SECTOR_BYTES);
    uint32_t cursor_fat_at_next = backend.fat_reads;
    if (chain_ok)
        chain_ok = fat32_read(&chain, FAT32_SECTOR_BYTES + 1U,
                              output, 1U) == 1 &&
                   output[0] == test_chain_byte(FAT32_SECTOR_BYTES + 1U);
    uint32_t cursor_fat_same_cluster = backend.fat_reads;
    if (chain_ok)
        chain_ok = fat32_read(&chain, 0U, output, 1U) == 1 &&
                   output[0] == test_chain_byte(0U);
    uint32_t cursor_fat_after_backseek = backend.fat_reads;
    bool cursor_ok = chain_ok &&
        cursor_fat_at_start == cursor_fat_before &&
        cursor_fat_at_next == cursor_fat_at_start + 1U &&
        cursor_fat_same_cluster == cursor_fat_at_next &&
        cursor_fat_after_backseek == cursor_fat_same_cluster;

    if (chain_ok)
        chain_ok = fat32_read(&chain, 0, output, sizeof(output)) ==
                   (int64_t)sizeof(output);
    for (uint32_t i = 0; i < sizeof(output) && chain_ok; i++)
        if (output[i] != test_chain_byte(i)) chain_ok = false;
    if (chain_ok)
        chain_ok = fat32_read(&chain, 500U, output, 40U) == 40;
    for (uint32_t i = 0; i < 40U && chain_ok; i++)
        if (output[i] != test_chain_byte(500U + i)) chain_ok = false;
    chain_ok = chain_ok && cursor_ok && fat32_close(&chain);

    struct fat32_file inner = {0};
    static const char inner_expected[] = "Inner file\n";
    bool inner_ok = fat32_lookup(&mount, "DIR/./INNER.TXT", &inner) &&
        fat32_read(&inner, 0, output, sizeof(output)) ==
            (int64_t)(sizeof(inner_expected) - 1U) &&
        memcmp(output, inner_expected, sizeof(inner_expected) - 1U) == 0 &&
        fat32_close(&inner);

    struct fat32_file rejected = {0};
    bool ignored = !fat32_lookup(&mount, "GHOST.TXT", &rejected) &&
                   !fat32_lookup(&mount, "DIR//INNER.TXT", &rejected) &&
                   !fat32_lookup(&mount, "DIR/../INNER.TXT", &rejected) &&
                   !fat32_lookup(&mount, "HUGE.BIN", &rejected);
    backend.cycle = true;
    bool cycle = !fat32_lookup(&mount, "LOOP.BIN", &rejected);

    uint32_t next = 0;
    bool values = classify_fat_entry(&mount, 3U, &next) ==
                      FAT32_CHAIN_NEXT && next == 3U &&
                  classify_fat_entry(&mount, 0U, &next) ==
                      FAT32_CHAIN_INVALID &&
                  classify_fat_entry(&mount, FAT32_CLUSTER_BAD, &next) ==
                      FAT32_CHAIN_INVALID &&
                  classify_fat_entry(&mount, FAT32_CLUSTER_RESERVED_MIN,
                                     &next) == FAT32_CHAIN_INVALID &&
                  classify_fat_entry(&mount, FAT32_CLUSTER_EOC_MIN, &next) ==
                      FAT32_CHAIN_EOC;
    return hello_ok && chain_ok && inner_ok && ignored && cycle && values &&
           mount.open_files == 0U && !mount.failed;
}

bool fat32_selftest(void) {
    static uint8_t boot[FAT32_SECTOR_BYTES];
    struct fat32_geometry geometry;
    make_test_boot(boot);
    bool valid = parse_boot_sector(boot, 70000, &geometry) ==
                     FAT32_MOUNT_READY &&
                 geometry.fat_base_lba == 32U && geometry.fat_lba == 32U &&
                 geometry.fat_sectors == 544U && geometry.data_lba == 1120U &&
                 geometry.cluster_count == 68880U &&
                 geometry.root_cluster == 2U && geometry.fat_count == 2U &&
                 geometry.active_fat == 0U && geometry.fat_mirroring;

    make_test_boot(boot);
    write_le16(boot + BPB_EXT_FLAGS, 0x0081U);
    bool active_fat = parse_boot_sector(boot, 70000, &geometry) ==
                          FAT32_MOUNT_READY &&
                      geometry.active_fat == 1U &&
                      geometry.fat_lba == 576U &&
                      !geometry.fat_mirroring;

    boot[510] = 0;
    bool signature = parse_boot_sector(boot, 70000, &geometry) ==
                     FAT32_MOUNT_NOT_PRESENT;
    make_test_boot(boot);
    write_le16(boot + BPB_BYTES_PER_SECTOR, 4096);
    bool sector_size = parse_boot_sector(boot, 70000, &geometry) ==
                       FAT32_MOUNT_UNSUPPORTED;
    make_test_boot(boot);
    boot[BPB_SECTORS_PER_CLUSTER] = 3;
    bool cluster_size = parse_boot_sector(boot, 70000, &geometry) ==
                        FAT32_MOUNT_MALFORMED;
    make_test_boot(boot);
    write_le32(boot + BPB_TOTAL_SECTORS_32, 70001);
    bool capacity = parse_boot_sector(boot, 70000, &geometry) ==
                    FAT32_MOUNT_MALFORMED;
    make_test_boot(boot);
    write_le32(boot + BPB_FAT_SECTORS_32, 40000);
    bool regions = parse_boot_sector(boot, 70000, &geometry) ==
                   FAT32_MOUNT_MALFORMED;
    make_test_boot(boot);
    write_le32(boot + BPB_ROOT_CLUSTER, 68882);
    bool root = parse_boot_sector(boot, 70000, &geometry) ==
                FAT32_MOUNT_MALFORMED;
    make_test_boot(boot);
    write_le16(boot + BPB_FSINFO_SECTOR, 0);
    bool fsinfo = parse_boot_sector(boot, 70000, &geometry) ==
                  FAT32_MOUNT_MALFORMED;
    make_test_boot(boot);
    if (parse_boot_sector(boot, 70000, &geometry) != FAT32_MOUNT_READY)
        return false;
    struct fat32_mount mount = {
        .total_sectors = geometry.total_sectors,
        .data_lba = geometry.data_lba,
        .cluster_count = geometry.cluster_count,
        .sectors_per_cluster = geometry.sectors_per_cluster,
    };
    uint64_t first_lba = 0, last_lba = 0;
    bool mapping = cluster_lba(&mount, 2, &first_lba) &&
                   cluster_lba(&mount, mount.cluster_count + 1U, &last_lba) &&
                   first_lba == geometry.data_lba &&
                   last_lba < geometry.total_sectors &&
                   !cluster_lba(&mount, 1, &first_lba) &&
                   !cluster_lba(&mount, mount.cluster_count + 2U, &last_lba);
    bool arithmetic = !add_u64(UINT64_MAX, 1, &first_lba) &&
                      !multiply_u64(UINT64_MAX, 2, &first_lba);

    if (valid && active_fat && signature && sector_size && cluster_size &&
        capacity && regions && root && fsinfo && mapping && arithmetic) {
        kprintf("TEST-DIAG fat32.parser bpb=validated sector=512 "
                "clusters=%u bounds=ok\n",
                geometry.cluster_count);
        return true;
    }
    return false;
}

bool fat32_read_selftest(void) {
    bool ok = fat32_directory_selftest();
    if (ok)
        kprintf("TEST-DIAG fat32.read directory=ok short83=ok "
                "multicluster=ok cursor=amortized subdir=ok cycle=bounded\n");
    return ok;
}

static bool fat32_tail_slack_selftest(void) {
    static uint8_t io_sector[FAT32_SECTOR_BYTES];
    static uint8_t stored[5U * FAT32_SECTOR_BYTES];
    static uint8_t stored_fats[2U * FAT32_SECTOR_BYTES];
    static uint8_t grow[225];
    memset(stored, 0, sizeof(stored));
    memset(stored_fats, 0, sizeof(stored_fats));
    for (uint32_t i = 0; i < sizeof(grow); i++)
        grow[i] = (uint8_t)(0x90U + i);

    struct fat32_test_backend backend = {
        .stored_sectors = stored,
        .stored_fats = stored_fats,
    };
    if (!test_generate_sector(&backend, 32U, stored_fats) ||
        !test_generate_sector(&backend, 576U,
                              stored_fats + FAT32_SECTOR_BYTES) ||
        !test_generate_sector(&backend, 1120U, stored))
        return false;

    /* Simulate the safe side of an interrupted extension: the FAT chain was
     * already linked to cluster 10, but the directory size is still 800.  The
     * file must remain readable and the next append must reuse that tail rather
     * than allocating another cluster. */
    for (uint8_t copy = 0; copy < 2U; copy++) {
        uint8_t *fat = stored_fats + (size_t)copy * FAT32_SECTOR_BYTES;
        write_le32(fat + 5U * sizeof(uint32_t), 10U);
        write_le32(fat + 10U * sizeof(uint32_t), 0xafffffffU);
    }
    write_le32(stored + 4U * FAT32_DIRECTORY_ENTRY_BYTES + 28U, 800U);
    backend.fat_stored_mask = 0x03U;
    backend.stored_mask = 0x01U;

    struct block_device device = {0};
    if (!block_device_init(&device, &fat32_test_operations, &backend, 70000U,
                           FAT32_SECTOR_BYTES, false, true))
        return false;
    struct fat32_mount mount = {
        .volume = {
            .device = &device,
            .active = true,
        },
        .sector = {
            .cpu_addr = io_sector,
            .device_addr = (uintptr_t)io_sector,
            .length = sizeof(io_sector),
            .active = true,
        },
        .total_sectors = 70000U,
        .fat_base_lba = 32U,
        .fat_lba = 32U,
        .fat_sectors = 544U,
        .data_lba = 1120U,
        .cluster_count = 68880U,
        .root_cluster = 2U,
        .sectors_per_cluster = 1U,
        .fat_count = 2U,
        .active_fat = 0U,
        .fat_mirroring = true,
        .active = true,
    };

    struct fat32_file file = {0};
    if (!fat32_lookup(&mount, "/CHAIN.BIN", &file) ||
        file.node.size != 800U)
        return false;
    uint32_t fat_writes_before = backend.fat_writes;
    bool wrote = fat32_write(&file, 800U, grow, sizeof(grow)) ==
                     (int64_t)sizeof(grow) &&
                 file.node.size == 1025U &&
                 backend.fat_writes == fat_writes_before;
    bool closed = fat32_close(&file);

    struct fat32_file reopened = {0};
    bool persisted = closed && fat32_lookup(&mount, "/CHAIN.BIN", &reopened) &&
                     reopened.node.size == 1025U;
    uint32_t tail0 = read_le32(stored_fats + 5U * sizeof(uint32_t));
    uint32_t tail1 = read_le32(stored_fats + FAT32_SECTOR_BYTES +
                               5U * sizeof(uint32_t));
    uint32_t new0 = read_le32(stored_fats + 10U * sizeof(uint32_t));
    uint32_t new1 = read_le32(stored_fats + FAT32_SECTOR_BYTES +
                              10U * sizeof(uint32_t));
    bool chain_unchanged = (tail0 & 0x0fffffffU) == 10U &&
                           (tail1 & 0x0fffffffU) == 10U &&
                           (new0 & 0x0fffffffU) >= FAT32_CLUSTER_EOC_MIN &&
                           (new1 & 0x0fffffffU) >= FAT32_CLUSTER_EOC_MIN;
    bool final_close = persisted && fat32_close(&reopened);
    return wrote && persisted && chain_unchanged && final_close &&
           !mount.failed && mount.open_files == 0U;
}

static bool fat32_failure_selftest(void) {
    static uint8_t mirror_io[FAT32_SECTOR_BYTES];
    static uint8_t mirror_fats[2U * FAT32_SECTOR_BYTES];
    memset(mirror_fats, 0, sizeof(mirror_fats));

    struct fat32_test_backend mirror_backend = {
        .stored_fats = mirror_fats,
        .inject_post_write_mirror_mismatch = true,
    };
    struct block_device mirror_device = {0};
    if (!block_device_init(&mirror_device, &fat32_test_operations,
                           &mirror_backend, 70000U, FAT32_SECTOR_BYTES,
                           false, true))
        return false;
    struct fat32_mount mirror_mount = {
        .volume = { .device = &mirror_device, .active = true },
        .sector = {
            .cpu_addr = mirror_io,
            .device_addr = (uintptr_t)mirror_io,
            .length = sizeof(mirror_io),
            .active = true,
        },
        .total_sectors = 70000U,
        .fat_base_lba = 32U,
        .fat_lba = 32U,
        .fat_sectors = 544U,
        .data_lba = 1120U,
        .cluster_count = 68880U,
        .root_cluster = 2U,
        .sectors_per_cluster = 1U,
        .fat_count = 2U,
        .active_fat = 0U,
        .fat_mirroring = true,
        .active = true,
    };

    spin_lock(&fat32_io_lock);
    enum fat32_fat_update_result partial = set_fat_entry_locked(
        &mirror_mount, 10U, 0U, FAT32_CLUSTER_EOC);
    spin_unlock(&fat32_io_lock);
    uint32_t first = read_le32(mirror_fats + 10U * sizeof(uint32_t));
    bool mirror_fail_closed = partial == FAT32_FAT_UPDATE_IO_ERROR &&
        mirror_mount.failed && mirror_backend.fat_writes == 1U &&
        mirror_backend.fat_stored_mask == 0x01U &&
        (first & 0x0fffffffU) == FAT32_CLUSTER_EOC;

    static uint8_t capability_io[FAT32_SECTOR_BYTES];
    struct fat32_test_backend capability_backend = {0};
    struct block_device capability_device = {0};
    if (!block_device_init(&capability_device, &fat32_test_operations,
                           &capability_backend, 70000U, FAT32_SECTOR_BYTES,
                           false, false))
        return false;
    struct fat32_mount capability_mount = {
        .volume = { .device = &capability_device, .active = true },
        .sector = {
            .cpu_addr = capability_io,
            .device_addr = (uintptr_t)capability_io,
            .length = sizeof(capability_io),
            .active = true,
        },
        .total_sectors = 70000U,
        .fat_base_lba = 32U,
        .fat_lba = 32U,
        .fat_sectors = 544U,
        .data_lba = 1120U,
        .cluster_count = 68880U,
        .root_cluster = 2U,
        .sectors_per_cluster = 1U,
        .fat_count = 2U,
        .active_fat = 0U,
        .fat_mirroring = true,
        .active = true,
    };
    struct fat32_file file = {0};
    uint8_t value = 0x5aU;
    bool no_flush = fat32_lookup(&capability_mount, "/CHAIN.BIN", &file) &&
        fat32_write(&file, 0U, &value, sizeof(value)) == -95 &&
        !capability_mount.failed;

    capability_device.flush_supported = true;
    capability_backend.fail_flush = true;
    bool flush_fail_closed = !fat32_flush(&capability_mount) &&
        capability_mount.failed && !capability_mount.io_inflight &&
        capability_backend.flushes == 1U;
    bool closed = fat32_close(&file);
    return mirror_fail_closed && no_flush && flush_fail_closed && closed &&
           capability_mount.open_files == 0U;
}

bool fat32_write_selftest(void) {
    bool tail_slack = fat32_tail_slack_selftest();
    bool failures = fat32_failure_selftest();
    static uint8_t io_sector[FAT32_SECTOR_BYTES];
    static uint8_t stored[8U * FAT32_SECTOR_BYTES];
    static uint8_t stored_fats[2U * FAT32_SECTOR_BYTES];
    static uint8_t before[700];
    static uint8_t after[2049];
    static uint8_t pattern[40];
    static uint8_t append[100];
    static uint8_t grow[225];
    static uint8_t multi[1024];
    memset(stored, 0, sizeof(stored));
    memset(stored_fats, 0, sizeof(stored_fats));
    memset(before, 0, sizeof(before));
    memset(after, 0, sizeof(after));
    for (uint32_t i = 0; i < sizeof(pattern); i++)
        pattern[i] = (uint8_t)(0xa0U + i);
    for (uint32_t i = 0; i < sizeof(append); i++)
        append[i] = (uint8_t)(0x40U + i);
    for (uint32_t i = 0; i < sizeof(grow); i++)
        grow[i] = (uint8_t)(0xd0U + i);
    for (uint32_t i = 0; i < sizeof(multi); i++)
        multi[i] = (uint8_t)(0x31U + i * 7U);

    struct fat32_test_backend backend = {
        .stored_sectors = stored,
        .stored_fats = stored_fats,
    };
    struct block_device device = {0};
    if (!block_device_init(&device, &fat32_test_operations, &backend, 70000U,
                           FAT32_SECTOR_BYTES, false, true))
        return false;
    struct fat32_mount mount = {
        .volume = {
            .device = &device,
            .active = true,
        },
        .sector = {
            .cpu_addr = io_sector,
            .device_addr = (uintptr_t)io_sector,
            .length = sizeof(io_sector),
            .active = true,
        },
        .total_sectors = 70000U,
        .fat_base_lba = 32U,
        .fat_lba = 32U,
        .fat_sectors = 544U,
        .data_lba = 1120U,
        .cluster_count = 68880U,
        .root_cluster = 2U,
        .sectors_per_cluster = 1U,
        .fat_count = 2U,
        .active_fat = 0U,
        .fat_mirroring = true,
        .active = true,
    };

    uint32_t free_cluster = 0;
    uint32_t fat0 = 0, fat1 = 0;
    spin_lock(&fat32_io_lock);
    enum fat32_alloc_result found =
        find_free_cluster_locked(&mount, &free_cluster);
    enum fat32_fat_update_result reserved =
        found == FAT32_ALLOC_FOUND && free_cluster == 10U
            ? set_fat_entry_locked(&mount, free_cluster, 0U, 0x0fffffffU)
            : FAT32_FAT_UPDATE_MISMATCH;
    bool mirrored = reserved == FAT32_FAT_UPDATE_OK &&
        read_fat_entry_copy_locked(&mount, 0U, free_cluster, &fat0) &&
        read_fat_entry_copy_locked(&mount, 1U, free_cluster, &fat1) &&
        fat0 == 0xafffffffU && fat1 == 0xafffffffU;
    enum fat32_fat_update_result released = mirrored
        ? set_fat_entry_locked(&mount, free_cluster, 0x0fffffffU, 0U)
        : FAT32_FAT_UPDATE_MISMATCH;
    bool high_bits_preserved = released == FAT32_FAT_UPDATE_OK &&
        read_fat_entry_copy_locked(&mount, 0U, free_cluster, &fat0) &&
        read_fat_entry_copy_locked(&mount, 1U, free_cluster, &fat1) &&
        fat0 == 0xa0000000U && fat1 == 0xa0000000U;

    struct fat32_mount full_mount = mount;
    full_mount.cluster_count = 8U;
    uint32_t unused_cluster = 0;
    bool full = find_free_cluster_locked(&full_mount, &unused_cluster) ==
                FAT32_ALLOC_FULL;

    /* Mirrored FATs are authoritative as a set.  A disagreement on a free
     * candidate is corruption, not permission to allocate from one copy. */
    memcpy(stored_fats + FAT32_SECTOR_BYTES, stored_fats,
           FAT32_SECTOR_BYTES);
    struct fat32_node chain_node = {
        .first_cluster = 4U,
        .size = 700U,
    };
    uint8_t *mirror = stored_fats + FAT32_SECTOR_BYTES;
    uint32_t saved_link = read_le32(mirror + 4U * sizeof(uint32_t));
    write_le32(mirror + 4U * sizeof(uint32_t), FAT32_CLUSTER_EOC);
    struct fat32_chain_extent mismatched_extent;
    bool chain_mismatch = file_chain_extent_locked(
        &mount, &chain_node, &mismatched_extent) == FAT32_EXTEND_CORRUPT;
    write_le32(mirror + 4U * sizeof(uint32_t), saved_link);
    write_le32(stored_fats + FAT32_SECTOR_BYTES + 10U * 4U, 0x0fffffffU);
    backend.fat_stored_mask = 0x03U;
    bool mirror_mismatch = find_free_cluster_locked(&mount, &unused_cluster) ==
                           FAT32_ALLOC_CORRUPT;
    write_le32(stored_fats + FAT32_SECTOR_BYTES + 10U * 4U, 0xa0000000U);
    spin_unlock(&fat32_io_lock);

    bool allocator = found == FAT32_ALLOC_FOUND && free_cluster == 10U &&
                     mirrored && high_bits_preserved && full &&
                     mirror_mismatch && chain_mismatch &&
                     backend.fat_writes == 4U &&
                     !mount.failed;

    struct fat32_file chain = {0};
    if (!allocator || !fat32_lookup(&mount, "/CHAIN.BIN", &chain)) return false;
    if (fat32_read(&chain, 0, before, sizeof(before)) !=
        (int64_t)sizeof(before))
        return false;

    spin_lock(&fat32_io_lock);
    bool busy = fat32_write(&chain, 0, pattern, 1U) == -16;
    spin_unlock(&fat32_io_lock);

    bool overwrite = fat32_write(&chain, 500U, pattern, sizeof(pattern)) ==
                     (int64_t)sizeof(pattern);
    bool append_ok = fat32_write(&chain, 700U, append, sizeof(append)) ==
                     (int64_t)sizeof(append) && chain.node.size == 800U;
    bool allocation_extend =
        fat32_write(&chain, 800U, grow, sizeof(grow)) ==
            (int64_t)sizeof(grow) && chain.node.size == 1025U;
    bool non_eof_extend =
        fat32_write(&chain, 1020U, append, 20U) == -27;
    bool multi_extend =
        fat32_write(&chain, 1025U, multi, sizeof(multi)) ==
            (int64_t)sizeof(multi) && chain.node.size == 2049U;
    bool allocation_bound =
        fat32_write(&chain, 2049U, pattern, 4608U) == -27;
    bool hole = fat32_write(&chain, 2050U, pattern, 1U) == -27;
    bool overflow = fat32_write(
        &chain, 0U, pattern, (size_t)UINT32_MAX + 1U) == -27;
    bool zero_length = fat32_write(&chain, 0U, NULL, 0U) == 0;

    uint32_t tail0 = 0, tail1 = 0, new0 = 0, new1 = 0;
    spin_lock(&fat32_io_lock);
    uint32_t link11_0 = 0, link11_1 = 0, tail12_0 = 0, tail12_1 = 0;
    bool linked = allocation_extend && multi_extend &&
        read_fat_entry_copy_locked(&mount, 0U, 5U, &tail0) &&
        read_fat_entry_copy_locked(&mount, 1U, 5U, &tail1) &&
        read_fat_entry_copy_locked(&mount, 0U, 10U, &new0) &&
        read_fat_entry_copy_locked(&mount, 1U, 10U, &new1) &&
        read_fat_entry_copy_locked(&mount, 0U, 11U, &link11_0) &&
        read_fat_entry_copy_locked(&mount, 1U, 11U, &link11_1) &&
        read_fat_entry_copy_locked(&mount, 0U, 12U, &tail12_0) &&
        read_fat_entry_copy_locked(&mount, 1U, 12U, &tail12_1) &&
        (tail0 & 0x0fffffffU) == 10U &&
        (tail1 & 0x0fffffffU) == 10U &&
        (new0 & 0x0fffffffU) == 11U &&
        (new1 & 0x0fffffffU) == 11U &&
        (link11_0 & 0x0fffffffU) == 12U &&
        (link11_1 & 0x0fffffffU) == 12U &&
        (tail12_0 & 0x0fffffffU) == FAT32_CLUSTER_EOC &&
        (tail12_1 & 0x0fffffffU) == FAT32_CLUSTER_EOC;
    spin_unlock(&fat32_io_lock);

    bool flushed = fat32_flush(&mount) && backend.flushes == 1U;
    bool reread = fat32_read(&chain, 0, after, sizeof(after)) ==
                  (int64_t)sizeof(after);

    bool contents = reread;
    for (uint32_t i = 0; i < sizeof(after) && contents; i++) {
        uint8_t expected;
        if (i >= 1025U)
            expected = multi[i - 1025U];
        else if (i >= 500U && i < 540U)
            expected = pattern[i - 500U];
        else if (i >= 800U)
            expected = grow[i - 800U];
        else if (i >= 700U)
            expected = append[i - 700U];
        else
            expected = before[i];
        if (after[i] != expected) contents = false;
    }

    bool closed_after_append = fat32_close(&chain);
    struct fat32_file reopened = {0};
    bool persisted_size = closed_after_append &&
        fat32_lookup(&mount, "/CHAIN.BIN", &reopened) &&
        reopened.node.size == 2049U;

    reopened.node.attributes |= FAT32_ATTRIBUTE_READ_ONLY;
    bool attribute_read_only = fat32_write(&reopened, 0, pattern, 1U) == -30;
    reopened.node.attributes &= (uint8_t)~FAT32_ATTRIBUTE_READ_ONLY;
    device.read_only = true;
    bool device_read_only = fat32_write(&reopened, 0, pattern, 1U) == -30;
    device.read_only = false;

    bool closed = fat32_close(&reopened);
    bool ok = tail_slack && failures && busy && overwrite && append_ok &&
              allocation_extend && multi_extend && allocation_bound && linked &&
              non_eof_extend && hole && overflow && zero_length && flushed &&
              contents && persisted_size &&
              attribute_read_only && device_read_only && closed &&
              backend.fat_writes == 16U && backend.stored_mask == 0x7dU &&
              mount.open_files == 0U && !mount.failed;
    if (ok) {
        kprintf("TEST-DIAG fat32.alloc free=10 mirrored=2 "
                "highbits=preserved full=bounded mismatch=rejected "
                "link=5->10\n");
        kprintf("TEST-DIAG fat32.recovery tail_slack=accepted "
                "reuse=10 no_realloc=ok\n");
        kprintf("TEST-DIAG fat32.failure mirror_partial=fail-closed "
                "noflush=rejected flush_error=fail-closed holes=rejected "
                "overflow=rejected\n");
        kprintf("TEST-DIAG fat32.write inplace=ok cross_cluster=ok "
                "tail_append=ok dirent_size=2049 allocation_extend=multi_cluster "
                "clusters=2 max_alloc=8 rmw=preserved flush=1 ro=rejected\n");
    }
    return ok;
}
