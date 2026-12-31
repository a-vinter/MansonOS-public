#ifndef MANSON_FAT32_H
#define MANSON_FAT32_H

#include <manson/volume.h>
#include <manson/dma.h>

#define FAT32_SECTOR_BYTES 512U
#define FAT32_SHORT_NAME_BYTES 11U
#define FAT32_MAX_PATH_COMPONENTS 16U
#define FAT32_MAX_WRITE_ALLOC_CLUSTERS 8U

enum fat32_mount_result {
    FAT32_MOUNT_READY = 0,
    FAT32_MOUNT_NOT_PRESENT,
    FAT32_MOUNT_UNSUPPORTED,
    FAT32_MOUNT_MALFORMED,
    FAT32_MOUNT_IO_ERROR,
    FAT32_MOUNT_INTERNAL_ERROR,
};

struct fat32_mount {
    struct volume_reference volume;
    struct dma_allocation sector;
    struct volume_handle volume_handle;
    uint64_t total_sectors;
    uint64_t fat_base_lba;
    uint64_t fat_lba;
    uint64_t fat_sectors;
    uint64_t data_lba;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint32_t sectors_per_cluster;
    _Atomic uint32_t open_files;
    uint8_t fat_count;
    uint8_t active_fat;
    bool fat_mirroring;
    uint8_t io_token;
    bool active;
    bool unmounting;
    bool io_inflight;
    bool failed;
};

struct fat32_node {
    uint64_t dirent_lba;
    uint32_t first_cluster;
    uint32_t size;
    uint16_t dirent_offset;
    uint8_t attributes;
};

struct fat32_file {
    /* Single-owner handle: transfer by move, never duplicate or close twice. */
    struct fat32_mount *mount;
    struct fat32_node node;
    /* Positional reads are common (ELF/WAD).  Keep a per-open chain cursor so
     * monotonically advancing reads do not restart at first_cluster.  The
     * complete chain is validated at open and every traversal remains bounded
     * by the file size; writes invalidate this cache before mutating metadata. */
    uint64_t read_cluster_index;
    uint32_t read_cluster;
    bool read_cursor_valid;
    bool active;
};

enum fat32_mount_result fat32_mount_volume(
    struct volume_handle volume, struct fat32_mount *mount);
bool fat32_unmount(struct fat32_mount *mount);
const char *fat32_mount_result_name(enum fat32_mount_result result);

bool fat32_lookup(struct fat32_mount *mount, const char *path,
                  struct fat32_file *file);
/* Concurrent submission is explicitly bounded: I/O returns -16 while the
 * single-owner backend/scratch path is busy, never spins behind a parked I/O. */
int64_t fat32_read(struct fat32_file *file, uint64_t offset,
                   void *buffer, size_t length);
/* Writes may overwrite existing bytes or append at EOF of a non-empty file.
 * Empty-file first-cluster allocation, holes, and growth beyond
 * FAT32_MAX_WRITE_ALLOC_CLUSTERS clusters fail with -27; a full FAT returns
 * -28, and a writable parent without explicit FLUSH returns -95 before
 * mutation. */
int64_t fat32_write(struct fat32_file *file, uint64_t offset,
                    const void *buffer, size_t length);
bool fat32_flush(struct fat32_mount *mount);
bool fat32_close(struct fat32_file *file);

bool fat32_selftest(void);
bool fat32_read_selftest(void);
bool fat32_write_selftest(void);

#endif
