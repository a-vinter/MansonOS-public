#ifndef MANSON_BLOCK_REGISTRY_H
#define MANSON_BLOCK_REGISTRY_H

#include <manson/block.h>

#define BLOCK_REGISTRY_CAPACITY 16U
#define BLOCK_TOPOLOGY_NO_TARGET UINT32_MAX

enum block_backend_type {
    BLOCK_BACKEND_TEST = 0,
    BLOCK_BACKEND_VIRTIO,
    BLOCK_BACKEND_AHCI,
};

enum block_topology_type {
    BLOCK_TOPOLOGY_NONE = 0,
    BLOCK_TOPOLOGY_PCI,
};

/*
 * Hardware-independent identity for control-plane enumeration.  A PCI
 * function may optionally expose a backend-defined target (for example an
 * HBA port).  The registry never interprets target and the I/O path never
 * consults this structure.
 */
struct block_topology {
    enum block_topology_type type;
    uint32_t target;
    uint16_t segment;
    uint8_t bus;
    uint8_t device;
    uint8_t function;
};

struct block_identity {
    enum block_backend_type backend;
    struct block_topology topology;
};

struct block_handle {
    uint32_t index;
    uint64_t generation;
};

/*
 * An open reference pins the backend object's storage and lifetime.  Once
 * acquired, I/O goes directly through device; registry locking and lookup do
 * not appear on add/kick/poll/wait paths.  References must not be copied.
 */
struct block_reference {
    struct block_device *device;
    struct block_handle handle;
    bool active;
};

struct block_publication_info {
    struct block_handle handle;
    struct block_identity identity;
    uint64_t capacity_blocks;
    uint32_t logical_block_size;
    bool read_only;
    bool flush_supported;
};

bool block_registry_publish(struct block_device *device,
                            const struct block_identity *identity,
                            struct block_handle *handle);
bool block_registry_open(struct block_handle handle,
                         struct block_reference *reference);
bool block_registry_close(struct block_reference *reference);

/*
 * Teardown is deliberately split:
 *
 *   begin:  LIVE -> DYING, hiding the device and rejecting new opens
 *   drain:  wait until every previously opened reference has closed
 *   backend close/reset: deactivate and quiesce DMA while object storage lives
 *   finish: release the registry slot, then the owner may free object storage
 */
bool block_registry_unpublish_begin(struct block_handle handle);
bool block_registry_unpublish_drained(struct block_handle handle);
bool block_registry_unpublish_finish(struct block_handle handle);

/* Returns the number of entries copied, never a value larger than capacity. */
size_t block_registry_snapshot(struct block_publication_info *entries,
                               size_t capacity);
size_t block_registry_live_count(void);
const char *block_backend_name(enum block_backend_type backend);
bool block_registry_selftest(void);

#endif
