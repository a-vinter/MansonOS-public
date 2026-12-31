#ifndef MANSON_VOLUME_H
#define MANSON_VOLUME_H

#include <manson/block_registry.h>

#define VOLUME_REGISTRY_CAPACITY 64U
#define VOLUME_GPT_NAME_UNITS 36U

enum volume_kind {
    VOLUME_WHOLE_DISK = 0,
    VOLUME_GPT_PARTITION,
};

struct volume_guid {
    uint8_t bytes[16];
};

struct volume_gpt_metadata {
    struct volume_guid type_guid;
    struct volume_guid unique_guid;
    uint64_t attributes;
    uint16_t name[VOLUME_GPT_NAME_UNITS];
};

struct volume_handle {
    uint32_t index;
    uint64_t generation;
};

/*
 * A reference pins the fixed registry slot and its block adapter.  Once open,
 * I/O calls device directly: no volume-registry lookup or lock is on the I/O
 * path.  This lifetime pin does not make the parent's single-owner submission
 * contract concurrent; queue ownership remains a storage-client policy.
 */
struct volume_reference {
    struct block_device *device;
    struct volume_handle handle;
    bool active;
};

struct volume_info {
    struct volume_handle handle;
    enum volume_kind kind;
    struct block_handle parent;
    uint64_t first_lba;
    uint64_t block_count;
    uint32_t logical_block_size;
    bool read_only;
    bool flush_supported;
    struct volume_gpt_metadata gpt;
};

bool volume_publish_whole(struct block_handle parent,
                          struct volume_handle *handle);
bool volume_publish_gpt(struct block_handle parent, uint64_t first_lba,
                        uint64_t block_count,
                        const struct volume_gpt_metadata *metadata,
                        struct volume_handle *handle);
bool volume_open(struct volume_handle handle,
                 struct volume_reference *reference);
bool volume_close(struct volume_reference *reference);

/*
 * begin hides the adapter; drained proves all client references are gone;
 * finish deactivates it, releases the lifetime parent pin, and frees the slot.
 */
bool volume_unpublish_begin(struct volume_handle handle);
bool volume_unpublish_drained(struct volume_handle handle);
bool volume_unpublish_finish(struct volume_handle handle);

bool volume_get_info(struct volume_handle handle, struct volume_info *info);
size_t volume_snapshot(struct volume_info *entries, size_t capacity);
size_t volume_live_count(void);
const char *volume_kind_name(enum volume_kind kind);
void volume_print_all(void);
bool volume_registry_selftest(void);

#endif
