#ifndef MANSON_BLOCK_H
#define MANSON_BLOCK_H

#include <manson/types.h>

enum block_operation {
    BLOCK_READ = 0,
    BLOCK_WRITE,
    BLOCK_FLUSH,
};

enum block_result {
    BLOCK_RESULT_OK = 0,
    BLOCK_RESULT_IOERR,
    BLOCK_RESULT_UNSUPPORTED,
    BLOCK_RESULT_TRANSPORT,
};

enum block_completion_state {
    BLOCK_COMPLETION_ERROR = -1,
    BLOCK_COMPLETION_EMPTY = 0,
    BLOCK_COMPLETION_READY = 1,
};

struct block_request {
    enum block_operation operation;
    uint64_t lba;
    uint64_t payload_device_address;
    uint64_t payload_bytes;
    void *token;
};

struct block_completion {
    void *token;
    enum block_result result;
    uint64_t bytes;
};

struct block_device_ops {
    bool (*add)(void *context, const struct block_request *request);
    bool (*kick)(void *context);
    enum block_completion_state (*poll)(
        void *context, struct block_completion *completion);
    enum block_completion_state (*wait)(
        void *context, uint64_t timeout_ns,
        struct block_completion *completion);
};

/*
 * The hardware driver owns this object and its private request state.  The
 * core neither allocates nor copies payloads and performs no implicit kick.
 * Queue selection, queue depth and completion identity remain driver policy.
 *
 * Submission and lifecycle are single-owner until a driver advertises a
 * stronger contract.  A caller owns each payload until its completion is
 * returned, or until the driver has successfully reset/closed the device.
 * The request descriptor itself is borrowed only for the duration of add();
 * a driver must copy any fields it needs before returning.
 */
struct block_device {
    const struct block_device_ops *ops;
    void *driver_context;
    uint64_t capacity_blocks;
    uint32_t logical_block_size;
    bool read_only;
    bool flush_supported;
    bool active;
};

bool block_device_init(struct block_device *device,
                       const struct block_device_ops *ops,
                       void *driver_context, uint64_t capacity_blocks,
                       uint32_t logical_block_size, bool read_only,
                       bool flush_supported);
bool block_device_deactivate(struct block_device *device);
bool block_device_add(struct block_device *device,
                      const struct block_request *request);
bool block_device_kick(struct block_device *device);
enum block_completion_state block_device_poll(
    struct block_device *device, struct block_completion *completion);
enum block_completion_state block_device_wait(
    struct block_device *device, uint64_t timeout_ns,
    struct block_completion *completion);
bool block_selftest(void);

#endif
