#include <manson/vfs.h>
#include <manson/string.h>
#include <manson/log.h>
#include <manson/print.h>
#include <manson/volume.h>

#define CPIO_NEWC_HEADER_SIZE 110U
#define CPIO_TRAILER "TRAILER!!!"
#define VFS_MAX_FILES 64U
#define S_IFMT 0170000U
#define S_IFREG 0100000U

extern const uint8_t __initramfs_start[];
extern const uint8_t __initramfs_end[];

static struct vfs_file files[VFS_MAX_FILES];
static size_t file_count;
static bool initramfs_mounted;
static struct fat32_mount storage_mount;
static bool disk_mounted;

static bool add_overflow_size(size_t a, size_t b, size_t *out) {
    if (b > SIZE_MAX - a) return true;
    *out = a + b;
    return false;
}

static bool align4_size(size_t value, size_t *out) {
    if (value > SIZE_MAX - 3) return false;
    *out = (value + 3) & ~(size_t)3;
    return true;
}

static bool parse_hex8(const uint8_t *text, uint32_t *out) {
    uint32_t value = 0;
    for (size_t i = 0; i < 8; i++) {
        uint8_t c = text[i];
        uint32_t digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return false;
        value = (value << 4) | digit;
    }
    *out = value;
    return true;
}

static bool valid_path(const char *path, size_t length) {
    if (!length || path[0] == '/') return false;
    size_t component = 0;
    for (size_t i = 0; i <= length; i++) {
        /* newc names are length-delimited by namesize.  An earlier NUL would
         * make strcmp()-based lookup observe a shorter alias than the archive
         * entry that was actually validated.  Reject that ambiguity outright. */
        if (i < length && path[i] == '\0') return false;
        if (i == length || path[i] == '/') {
            if (component == 0) return false;
            size_t start = i - component;
            if (component == 1 && path[start] == '.') return false;
            if (component == 2 && path[start] == '.' && path[start + 1] == '.') return false;
            component = 0;
        } else {
            component++;
        }
    }
    return true;
}

bool vfs_path_selftest(void) {
    static const char valid[] = "bin/hello";
    static const char embedded_nul[] = { 'b', 'i', 'n', '/', 'h', 'i', '\0', 'x' };

    bool ok = valid_path(valid, sizeof(valid) - 1) &&
              !valid_path(embedded_nul, sizeof(embedded_nul));
    if (ok)
        kprintf("TEST-DIAG vfs.pathname interior_nul=rejected bounded_name=ok\n");
    return ok;
}

static bool duplicate_path(const char *path) {
    for (size_t i = 0; i < file_count; i++)
        if (!strcmp(files[i].path, path)) return true;
    return false;
}

bool vfs_init(void) {
    file_count = 0;
    initramfs_mounted = false;

    const uint8_t *archive = __initramfs_start;
    size_t archive_size = (size_t)(__initramfs_end - __initramfs_start);
    size_t offset = 0;
    bool trailer = false;

    while (offset < archive_size) {
        size_t header_end;
        if (add_overflow_size(offset, CPIO_NEWC_HEADER_SIZE, &header_end) ||
            header_end > archive_size)
            return false;
        const uint8_t *header = archive + offset;
        if (memcmp(header, "070701", 6) != 0) return false;

        uint32_t mode, file_size, name_size;
        if (!parse_hex8(header + 14, &mode) ||
            !parse_hex8(header + 54, &file_size) ||
            !parse_hex8(header + 94, &name_size) || name_size == 0)
            return false;

        size_t name_end;
        if (add_overflow_size(header_end, name_size, &name_end) || name_end > archive_size)
            return false;
        const char *name = (const char *)(archive + header_end);
        if (name[name_size - 1] != '\0') return false;
        size_t name_length = name_size - 1;

        size_t data_offset;
        if (!align4_size(name_end, &data_offset) || data_offset > archive_size)
            return false;
        size_t data_end;
        if (add_overflow_size(data_offset, file_size, &data_end) || data_end > archive_size)
            return false;
        size_t next_offset;
        if (!align4_size(data_end, &next_offset) || next_offset > archive_size)
            return false;

        if (!strcmp(name, CPIO_TRAILER)) {
            if (file_size != 0) return false;
            trailer = true;
            offset = next_offset;
            break;
        }

        if (!valid_path(name, name_length) || duplicate_path(name)) return false;
        if ((mode & S_IFMT) == S_IFREG) {
            if (file_count == VFS_MAX_FILES) return false;
            files[file_count++] = (struct vfs_file) {
                .path = name,
                .data = archive + data_offset,
                .size = file_size,
                .mode = mode,
            };
        }
        offset = next_offset;
    }

    if (!trailer) return false;
    while (offset < archive_size) {
        if (archive[offset++] != 0) return false;
    }
    initramfs_mounted = true;
    KINFO("vfs", "initramfs mounted files=%llu bytes=%llu",
          (unsigned long long)file_count, (unsigned long long)archive_size);
    return true;
}

bool vfs_lookup(const char *path, struct vfs_file *out) {
    if (!initramfs_mounted || !path || !out) return false;
    while (*path == '/') path++;
    if (!*path) return false;
    for (size_t i = 0; i < file_count; i++) {
        if (!strcmp(files[i].path, path)) {
            *out = files[i];
            return true;
        }
    }
    return false;
}

bool vfs_open_file(const char *path, struct vfs_open_file *file) {
    if (!path || !file || file->active) return false;
    while (*path == '/') path++;
    if (!*path) return false;

    static const char disk_prefix[] = "disk/";
    if (!strncmp(path, disk_prefix, sizeof(disk_prefix) - 1U)) {
        if (!disk_mounted) return false;
        const char *relative = path + sizeof(disk_prefix) - 1U;
        if (!*relative || *relative == '/') return false;
        struct fat32_file fat_file = {0};
        if (!fat32_lookup(&storage_mount, relative, &fat_file))
            return false;
        *file = (struct vfs_open_file) {
            .source.fat32 = fat_file,
            .size = fat_file.node.size,
            .type = VFS_OPEN_FAT32,
            .active = true,
        };
        fat_file = (struct fat32_file){0};
        return true;
    }

    struct vfs_file memory;
    if (!vfs_lookup(path, &memory)) return false;
    *file = (struct vfs_open_file) {
        .source.memory = memory.data,
        .size = memory.size,
        .type = VFS_OPEN_INITRAMFS,
        .active = true,
    };
    return true;
}

int64_t vfs_read_file(struct vfs_open_file *file, uint64_t offset,
                      void *buffer, size_t length) {
    if (!file || !file->active || (!buffer && length)) return -22;
    if (offset >= file->size || !length) return 0;
    uint64_t available = (uint64_t)file->size - offset;
    if ((uint64_t)length > available) length = (size_t)available;
    if (file->type == VFS_OPEN_INITRAMFS) {
        if (!file->source.memory) return -5;
        memcpy(buffer, file->source.memory + (size_t)offset, length);
        return (int64_t)length;
    }
    if (file->type == VFS_OPEN_FAT32)
        return fat32_read(&file->source.fat32, offset, buffer, length);
    return -5;
}

int64_t vfs_write_file(struct vfs_open_file *file, uint64_t offset,
                       const void *buffer, size_t length) {
    if (!file || !file->active || (!buffer && length)) return -22;
    if (!length) return 0;
    if (offset > file->size) return -27;
    if (file->type == VFS_OPEN_INITRAMFS) return -30;
    if (file->type == VFS_OPEN_FAT32) {
        int64_t wrote = fat32_write(&file->source.fat32, offset, buffer, length);
        if (wrote >= 0) file->size = file->source.fat32.node.size;
        return wrote;
    }
    return -5;
}

bool vfs_flush_file(struct vfs_open_file *file) {
    if (!file || !file->active) return false;
    if (file->type != VFS_OPEN_FAT32) return false;
    return fat32_flush(file->source.fat32.mount);
}

bool vfs_close_file(struct vfs_open_file *file) {
    if (!file || !file->active) return false;
    bool ok;
    if (file->type == VFS_OPEN_INITRAMFS) {
        ok = file->source.memory != NULL;
    } else if (file->type == VFS_OPEN_FAT32) {
        ok = fat32_close(&file->source.fat32);
    } else {
        ok = false;
    }
    if (ok) *file = (struct vfs_open_file){0};
    return ok;
}

enum vfs_storage_mount_result vfs_mount_storage(void) {
    if (!initramfs_mounted || disk_mounted || storage_mount.active)
        return VFS_STORAGE_ERROR;
    static struct volume_info volumes[VOLUME_REGISTRY_CAPACITY];
    size_t count = volume_snapshot(volumes, ARRAY_LEN(volumes));
    for (size_t i = 0; i < count; i++) {
        if (volumes[i].kind != VOLUME_GPT_PARTITION) continue;
        enum fat32_mount_result result = fat32_mount_volume(
            volumes[i].handle, &storage_mount);
        KINFO("fat32", "probe=volume%u:%llu result=%s",
              volumes[i].handle.index,
              (unsigned long long)volumes[i].handle.generation,
              fat32_mount_result_name(result));
        if (result == FAT32_MOUNT_READY) {
            disk_mounted = true;
            KINFO("fat32", "mounted volume=%u:%llu clusters=%u root=%u "
                  "sector=%u namespace=/disk",
                  volumes[i].handle.index,
                  (unsigned long long)volumes[i].handle.generation,
                  storage_mount.cluster_count, storage_mount.root_cluster,
                  FAT32_SECTOR_BYTES);
            return VFS_STORAGE_MOUNTED;
        }
        if (storage_mount.active || result == FAT32_MOUNT_IO_ERROR ||
            result == FAT32_MOUNT_INTERNAL_ERROR)
            return VFS_STORAGE_ERROR;
    }
    return VFS_STORAGE_NOT_FOUND;
}

bool vfs_unmount_storage(void) {
    if (!disk_mounted) return !storage_mount.active;
    if (!fat32_unmount(&storage_mount)) return false;
    disk_mounted = false;
    return true;
}

bool vfs_storage_mounted(void) {
    return disk_mounted && storage_mount.active;
}

static bool vfs_read_exact(const char *path, const uint8_t *expected,
                           size_t length) {
    static uint8_t buffer[700];
    if (!path || !expected || length > sizeof(buffer)) return false;
    struct vfs_open_file file = {0};
    if (!vfs_open_file(path, &file)) return false;
    bool ok = file.size == length &&
              vfs_read_file(&file, 0, buffer, sizeof(buffer)) ==
                  (int64_t)length &&
              memcmp(buffer, expected, length) == 0 &&
              vfs_read_file(&file, length, buffer, 1) == 0;
    return vfs_close_file(&file) && ok;
}

bool vfs_fat32_selftest(void) {
    static const uint8_t hello[] = "Hello from MansonOS FAT32!\n";
    static const uint8_t inner[] = "FAT32 subdirectory works.\n";
    static uint8_t chain[700];
    for (uint32_t i = 0; i < sizeof(chain); i++)
        chain[i] = (uint8_t)(7U + i * 13U);
    bool ok = vfs_storage_mounted() &&
              vfs_read_exact("/disk/HELLO.TXT", hello,
                             sizeof(hello) - 1U) &&
              vfs_read_exact("/disk/CHAIN.BIN", chain, sizeof(chain)) &&
              vfs_read_exact("/disk/DIR/INNER.TXT", inner,
                             sizeof(inner) - 1U);
    if (ok)
        kprintf("TEST-DIAG fat32.vfs namespace=/disk hello=ok "
                "chain=700 subdir=ok volume_pin=held\n");
    return ok;
}

size_t vfs_file_count(void) { return initramfs_mounted ? file_count : 0; }

const struct vfs_file *vfs_file_at(size_t index) {
    if (!initramfs_mounted || index >= file_count) return NULL;
    return &files[index];
}
