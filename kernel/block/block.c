#include <manson/block.h>

static bool request_valid(const struct block_device *device,
                          const struct block_request *request) {
    if (!request || !request->token) return false;

    if (request->operation == BLOCK_FLUSH)
        return device->flush_supported && !request->lba &&
               !request->payload_device_address && !request->payload_bytes;

    if (request->operation != BLOCK_READ &&
        request->operation != BLOCK_WRITE)
        return false;
    if (request->operation == BLOCK_WRITE && device->read_only)
        return false;
    if (!request->payload_bytes ||
        request->payload_bytes % device->logical_block_size ||
        request->payload_device_address >
            UINT64_MAX - (request->payload_bytes - 1U))
        return false;

    uint64_t blocks = request->payload_bytes / device->logical_block_size;
    return blocks <= device->capacity_blocks &&
           request->lba <= device->capacity_blocks - blocks;
}

bool block_device_init(struct block_device *device,
                       const struct block_device_ops *ops,
                       void *driver_context, uint64_t capacity_blocks,
                       uint32_t logical_block_size, bool read_only,
                       bool flush_supported) {
    if (!device || device->active || !ops || !driver_context ||
        !capacity_blocks || !logical_block_size || !ops->add || !ops->kick ||
        !ops->poll || !ops->wait)
        return false;

    *device = (struct block_device) {
        .ops = ops,
        .driver_context = driver_context,
        .capacity_blocks = capacity_blocks,
        .logical_block_size = logical_block_size,
        .read_only = read_only,
        .flush_supported = flush_supported,
        .active = true,
    };
    return true;
}

bool block_device_deactivate(struct block_device *device) {
    if (!device) return false;
    if (!device->active) return true;
    device->active = false;
    device->ops = NULL;
    device->driver_context = NULL;
    return true;
}

bool block_device_add(struct block_device *device,
                      const struct block_request *request) {
    return device && device->active && request_valid(device, request) &&
           device->ops->add(device->driver_context, request);
}

bool block_device_kick(struct block_device *device) {
    return device && device->active &&
           device->ops->kick(device->driver_context);
}

static bool completion_valid(enum block_completion_state state,
                             const struct block_completion *completion) {
    return state != BLOCK_COMPLETION_READY ||
           (completion->token &&
            (uint32_t)completion->result <= BLOCK_RESULT_TRANSPORT);
}

enum block_completion_state block_device_poll(
    struct block_device *device, struct block_completion *completion) {
    if (!device || !device->active || !completion)
        return BLOCK_COMPLETION_ERROR;
    enum block_completion_state state = device->ops->poll(
        device->driver_context, completion);
    if ((state != BLOCK_COMPLETION_ERROR &&
         state != BLOCK_COMPLETION_EMPTY &&
         state != BLOCK_COMPLETION_READY) ||
        !completion_valid(state, completion))
        return BLOCK_COMPLETION_ERROR;
    return state;
}

enum block_completion_state block_device_wait(
    struct block_device *device, uint64_t timeout_ns,
    struct block_completion *completion) {
    if (!device || !device->active || !completion || !timeout_ns)
        return BLOCK_COMPLETION_ERROR;
    enum block_completion_state state = device->ops->wait(
        device->driver_context, timeout_ns, completion);
    if ((state != BLOCK_COMPLETION_ERROR &&
         state != BLOCK_COMPLETION_EMPTY &&
         state != BLOCK_COMPLETION_READY) ||
        !completion_valid(state, completion))
        return BLOCK_COMPLETION_ERROR;
    return state;
}

#define BLOCK_TEST_DEPTH 2U

struct block_test_backend {
    struct block_request requests[BLOCK_TEST_DEPTH];
    enum block_result results[BLOCK_TEST_DEPTH];
    uint32_t added;
    uint32_t completed;
    uint32_t kicks;
};

static bool test_add(void *context, const struct block_request *request) {
    struct block_test_backend *backend = context;
    if (backend->added == BLOCK_TEST_DEPTH) return false;
    uint32_t index = backend->added++;
    backend->requests[index] = *request;
    backend->results[index] = request->operation == BLOCK_READ
        ? BLOCK_RESULT_OK : request->operation == BLOCK_WRITE
            ? BLOCK_RESULT_IOERR : BLOCK_RESULT_UNSUPPORTED;
    return true;
}

static bool test_kick(void *context) {
    struct block_test_backend *backend = context;
    backend->kicks++;
    return true;
}

static enum block_completion_state test_poll(
    void *context, struct block_completion *completion) {
    struct block_test_backend *backend = context;
    if (backend->completed == backend->added)
        return BLOCK_COMPLETION_EMPTY;
    uint32_t index = backend->added - ++backend->completed;
    const struct block_request *request = &backend->requests[index];
    *completion = (struct block_completion) {
        .token = request->token,
        .result = backend->results[index],
        .bytes = backend->results[index] == BLOCK_RESULT_OK
            ? request->payload_bytes : 0,
    };
    return BLOCK_COMPLETION_READY;
}

static enum block_completion_state test_wait(
    void *context, uint64_t timeout_ns, struct block_completion *completion) {
    if (!timeout_ns) return BLOCK_COMPLETION_ERROR;
    return test_poll(context, completion);
}

bool block_selftest(void) {
    static const struct block_device_ops test_ops = {
        .add = test_add,
        .kick = test_kick,
        .poll = test_poll,
        .wait = test_wait,
    };
    struct block_test_backend backend = {0};
    struct block_device device = {0};
    uint8_t read_token = 1, write_token = 2, extra_token = 3;

    bool initialized = block_device_init(
        &device, &test_ops, &backend, 32, 512, false, true);
    struct block_completion completion;
    bool empty = initialized &&
        block_device_poll(&device, &completion) == BLOCK_COMPLETION_EMPTY;

    const struct block_request invalid[] = {
        { .operation = BLOCK_READ, .lba = 0,
          .payload_device_address = 0x1000, .payload_bytes = 511,
          .token = &extra_token },
        { .operation = BLOCK_READ, .lba = 32,
          .payload_device_address = 0x1000, .payload_bytes = 512,
          .token = &extra_token },
        { .operation = BLOCK_READ, .lba = 0,
          .payload_device_address = UINT64_MAX, .payload_bytes = 512,
          .token = &extra_token },
        { .operation = BLOCK_FLUSH, .lba = 1, .token = &extra_token },
    };
    bool rejected = empty;
    for (size_t i = 0; i < ARRAY_LEN(invalid) && rejected; i++)
        rejected = !block_device_add(&device, &invalid[i]);

    const struct block_request read = {
        .operation = BLOCK_READ,
        .lba = 0,
        .payload_device_address = 0x1000,
        .payload_bytes = 512,
        .token = &read_token,
    };
    const struct block_request write = {
        .operation = BLOCK_WRITE,
        .lba = 1,
        .payload_device_address = 0x2000,
        .payload_bytes = 1024,
        .token = &write_token,
    };
    bool batched = rejected && block_device_add(&device, &read) &&
                   block_device_add(&device, &write) && backend.kicks == 0 &&
                   !block_device_add(&device, &read) &&
                   block_device_kick(&device) && backend.kicks == 1;

    bool write_seen = batched &&
        block_device_wait(&device, 1, &completion) ==
            BLOCK_COMPLETION_READY &&
        completion.token == &write_token &&
        completion.result == BLOCK_RESULT_IOERR && completion.bytes == 0;
    bool read_seen = write_seen &&
        block_device_poll(&device, &completion) == BLOCK_COMPLETION_READY &&
        completion.token == &read_token &&
        completion.result == BLOCK_RESULT_OK && completion.bytes == 512;

    const struct block_request flush = {
        .operation = BLOCK_FLUSH,
        .token = &extra_token,
    };
    backend = (struct block_test_backend){0};
    bool unsupported_seen = read_seen && block_device_add(&device, &flush) &&
        block_device_kick(&device) &&
        block_device_wait(&device, 1, &completion) == BLOCK_COMPLETION_READY &&
        completion.token == &extra_token &&
        completion.result == BLOCK_RESULT_UNSUPPORTED && completion.bytes == 0;

    backend = (struct block_test_backend){0};
    bool transport_seen = unsupported_seen && block_device_add(&device, &read);
    if (transport_seen) backend.results[0] = BLOCK_RESULT_TRANSPORT;
    transport_seen = transport_seen && block_device_kick(&device) &&
        block_device_poll(&device, &completion) == BLOCK_COMPLETION_READY &&
        completion.token == &read_token &&
        completion.result == BLOCK_RESULT_TRANSPORT && completion.bytes == 0;

    struct block_device read_only = {0}, no_flush = {0};
    bool capability_rejection = transport_seen &&
        block_device_init(&read_only, &test_ops, &backend, 32, 512, true, true) &&
        !block_device_add(&read_only, &write) &&
        block_device_deactivate(&read_only) &&
        block_device_init(&no_flush, &test_ops, &backend, 32, 512, false, false);
    capability_rejection = capability_rejection &&
        !block_device_add(&no_flush, &flush) &&
        block_device_deactivate(&no_flush);

    bool deactivated = capability_rejection &&
        block_device_deactivate(&device) &&
        !block_device_add(&device, &read) &&
        block_device_poll(&device, &completion) == BLOCK_COMPLETION_ERROR;
    return deactivated;
}
