#ifndef MANSON_VFS_H
#define MANSON_VFS_H

#include <manson/types.h>
#include <manson/fat32.h>

struct vfs_file {
    const char *path;
    const uint8_t *data;
    size_t size;
    uint32_t mode;
};

enum vfs_open_source {
    VFS_OPEN_NONE = 0,
    VFS_OPEN_INITRAMFS,
    VFS_OPEN_FAT32,
};

struct vfs_open_file {
    /* Single-owner open handle; callers must move rather than duplicate it. */
    union {
        const uint8_t *memory;
        struct fat32_file fat32;
    } source;
    size_t size;
    enum vfs_open_source type;
    bool active;
};

enum vfs_storage_mount_result {
    VFS_STORAGE_MOUNTED = 0,
    VFS_STORAGE_NOT_FOUND,
    VFS_STORAGE_ERROR,
};

bool vfs_init(void);
bool vfs_path_selftest(void);
bool vfs_lookup(const char *path, struct vfs_file *out);
bool vfs_open_file(const char *path, struct vfs_open_file *file);
int64_t vfs_read_file(struct vfs_open_file *file, uint64_t offset,
                      void *buffer, size_t length);
int64_t vfs_write_file(struct vfs_open_file *file, uint64_t offset,
                       const void *buffer, size_t length);
bool vfs_flush_file(struct vfs_open_file *file);
bool vfs_close_file(struct vfs_open_file *file);
enum vfs_storage_mount_result vfs_mount_storage(void);
bool vfs_unmount_storage(void);
bool vfs_storage_mounted(void);
bool vfs_fat32_selftest(void);
size_t vfs_file_count(void);
const struct vfs_file *vfs_file_at(size_t index);

#endif
