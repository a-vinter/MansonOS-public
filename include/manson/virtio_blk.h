#ifndef MANSON_VIRTIO_BLK_H
#define MANSON_VIRTIO_BLK_H

#include <manson/types.h>
#include <manson/block.h>
#include <manson/virtio_pci.h>

#define VIRTIO_BLK_SECTOR_BYTES 512U
#define VIRTIO_BLK_REQUEST_COUNT 2U

enum virtio_blk_operation {
    VIRTIO_BLK_READ = 0,
    VIRTIO_BLK_WRITE,
    VIRTIO_BLK_FLUSH,
};

enum virtio_blk_result {
    VIRTIO_BLK_RESULT_OK = 0,
    VIRTIO_BLK_RESULT_IOERR,
    VIRTIO_BLK_RESULT_UNSUPPORTED,
    VIRTIO_BLK_RESULT_TRANSPORT,
};

enum virtio_blk_completion_state {
    VIRTIO_BLK_COMPLETION_ERROR = -1,
    VIRTIO_BLK_COMPLETION_EMPTY = 0,
    VIRTIO_BLK_COMPLETION_READY = 1,
};

struct virtio_blk_completion {
    void *token;
    enum virtio_blk_result result;
    uint32_t bytes;
};

struct virtio_blk_request_slot {
    void *caller_token;
    uint32_t payload_bytes;
    enum virtio_blk_operation operation;
    bool active;
};

struct virtio_blk_device {
    struct block_device block;
    struct virtio_pci_transport transport;
    struct virtio_pci_queue queue;
    struct dma_allocation request_memory;
    struct virtio_blk_request_slot requests[VIRTIO_BLK_REQUEST_COUNT];
    uint64_t capacity_sectors;
    uint8_t free_requests;
    bool flush_supported;
    bool read_only;
    bool active;
};

bool virtio_blk_pci_device_supported(const struct pci_device *device);
bool virtio_blk_open(const struct pci_device *pci_device,
                     struct virtio_blk_device *device);
bool virtio_blk_close(struct virtio_blk_device *device);
struct block_device *virtio_blk_block_device(struct virtio_blk_device *device);
bool virtio_blk_add_read(struct virtio_blk_device *device, uint64_t sector,
                         uint64_t payload_device_address,
                         uint32_t payload_bytes, void *token);
bool virtio_blk_add_write(struct virtio_blk_device *device, uint64_t sector,
                          uint64_t payload_device_address,
                          uint32_t payload_bytes, void *token);
bool virtio_blk_add_flush(struct virtio_blk_device *device, void *token);
bool virtio_blk_kick(struct virtio_blk_device *device);
enum virtio_blk_completion_state virtio_blk_poll(
    struct virtio_blk_device *device, struct virtio_blk_completion *completion);
enum virtio_blk_completion_state virtio_blk_wait(
    struct virtio_blk_device *device, uint64_t timeout_ns,
    struct virtio_blk_completion *completion);
bool virtio_blk_selftest(void);
bool virtio_blk_block_selftest(void);

#endif
