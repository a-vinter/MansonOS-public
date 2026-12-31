#include <manson/virtio_blk.h>
#include <manson/virtio_pci.h>
#include <manson/pci.h>
#include <manson/dma.h>
#include <manson/completion.h>
#include <manson/string.h>
#include <manson/print.h>

#define VIRTIO_DEVICE_BLOCK 2U
#define VIRTIO_BLK_F_RO 5U
#define VIRTIO_BLK_F_FLUSH 9U
#define VIRTIO_BLK_T_IN 0U
#define VIRTIO_BLK_T_OUT 1U
#define VIRTIO_BLK_T_FLUSH 4U
#define VIRTIO_BLK_S_OK 0U
#define VIRTIO_BLK_S_IOERR 1U
#define VIRTIO_BLK_S_UNSUPP 2U
#define VIRTIO_BLK_S_PENDING 0xffU

#define BLK_QUEUE_SIZE 8U
#define BLK_SCRATCH_LBA 42U
#define BLK_SCRATCH_SEED 0x3dU
#define BLK_HEADER_BYTES 16U
#define BLK_TIMEOUT_NS 1000000000ULL

struct virtio_blk_req_header {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

static_assert(sizeof(struct virtio_blk_req_header) == BLK_HEADER_BYTES);

struct virtio_blk_dma_request {
    struct virtio_blk_req_header header;
    uint8_t status;
    uint8_t reserved[CACHE_LINE - BLK_HEADER_BYTES - 1U];
};

static_assert(sizeof(struct virtio_blk_dma_request) == CACHE_LINE);

static uint8_t request_mask(void) {
    return (uint8_t)(BIT(VIRTIO_BLK_REQUEST_COUNT) - 1U);
}

static struct virtio_blk_dma_request *request_dma(
    struct virtio_blk_device *device, uint32_t index) {
    struct virtio_blk_dma_request *requests = device->request_memory.cpu_addr;
    return &requests[index];
}

static uint64_t request_device_address(
    const struct virtio_blk_device *device, uint32_t index) {
    return device->request_memory.device_addr +
           (uint64_t)index * sizeof(struct virtio_blk_dma_request);
}

static bool block_add(void *context, const struct block_request *request) {
    struct virtio_blk_device *device = context;
    if (request->payload_bytes > UINT32_MAX) return false;
    if (request->operation == BLOCK_READ)
        return virtio_blk_add_read(
            device, request->lba, request->payload_device_address,
            (uint32_t)request->payload_bytes, request->token);
    if (request->operation == BLOCK_WRITE)
        return virtio_blk_add_write(
            device, request->lba, request->payload_device_address,
            (uint32_t)request->payload_bytes, request->token);
    if (request->operation == BLOCK_FLUSH)
        return virtio_blk_add_flush(device, request->token);
    return false;
}

static bool block_kick(void *context) {
    return virtio_blk_kick(context);
}

static enum block_result block_result_from_virtio(
    enum virtio_blk_result result) {
    if (result == VIRTIO_BLK_RESULT_OK) return BLOCK_RESULT_OK;
    if (result == VIRTIO_BLK_RESULT_IOERR) return BLOCK_RESULT_IOERR;
    if (result == VIRTIO_BLK_RESULT_UNSUPPORTED)
        return BLOCK_RESULT_UNSUPPORTED;
    return BLOCK_RESULT_TRANSPORT;
}

static enum block_completion_state block_completion_from_virtio(
    enum virtio_blk_completion_state state,
    const struct virtio_blk_completion *source,
    struct block_completion *completion) {
    if (state == VIRTIO_BLK_COMPLETION_ERROR)
        return BLOCK_COMPLETION_ERROR;
    if (state == VIRTIO_BLK_COMPLETION_EMPTY)
        return BLOCK_COMPLETION_EMPTY;
    *completion = (struct block_completion) {
        .token = source->token,
        .result = block_result_from_virtio(source->result),
        .bytes = source->bytes,
    };
    return BLOCK_COMPLETION_READY;
}

static enum block_completion_state block_poll(
    void *context, struct block_completion *completion) {
    struct virtio_blk_completion source;
    enum virtio_blk_completion_state state = virtio_blk_poll(context, &source);
    return block_completion_from_virtio(state, &source, completion);
}

static enum block_completion_state block_wait(
    void *context, uint64_t timeout_ns, struct block_completion *completion) {
    struct virtio_blk_completion source;
    enum virtio_blk_completion_state state = virtio_blk_wait(
        context, timeout_ns, &source);
    return block_completion_from_virtio(state, &source, completion);
}

static const struct block_device_ops block_ops = {
    .add = block_add,
    .kick = block_kick,
    .poll = block_poll,
    .wait = block_wait,
};

bool virtio_blk_pci_device_supported(const struct pci_device *device) {
    return device && device->vendor == 0x1af4 &&
           device->device_id == 0x1040U + VIRTIO_DEVICE_BLOCK;
}

bool virtio_blk_open(const struct pci_device *pci_device,
                     struct virtio_blk_device *device) {
    if (!pci_device || !device || device->active || device->block.active ||
        device->transport.active || device->queue.active ||
        device->request_memory.active)
        return false;

    device->capacity_sectors = 0;
    device->flush_supported = false;
    device->read_only = false;
    device->free_requests = 0;

    if (!virtio_pci_open_features(
            pci_device, VIRTIO_DEVICE_BLOCK, 0,
            BIT(VIRTIO_BLK_F_RO) | BIT(VIRTIO_BLK_F_FLUSH),
            &device->transport))
        return false;

    device->flush_supported = virtio_pci_feature_negotiated(
        &device->transport, VIRTIO_BLK_F_FLUSH);
    device->read_only = virtio_pci_feature_negotiated(
        &device->transport, VIRTIO_BLK_F_RO);

    uint64_t capacity = 0;
    if (!virtio_pci_device_config_read(
            &device->transport, 0, &capacity, sizeof(capacity)) ||
        !capacity)
        goto fail;

    if (!virtio_pci_queue_create(
            &device->transport, 0, BLK_QUEUE_SIZE, 0, &device->queue))
        goto fail;

    if (!dma_alloc_coherent(
            sizeof(struct virtio_blk_dma_request) * VIRTIO_BLK_REQUEST_COUNT,
            CACHE_LINE, UINT64_MAX, &device->request_memory))
        goto fail;

    if (!virtio_pci_start(&device->transport))
        goto fail;

    device->capacity_sectors = capacity;
    device->free_requests = request_mask();
    for (uint32_t i = 0; i < VIRTIO_BLK_REQUEST_COUNT; i++)
        device->requests[i] = (struct virtio_blk_request_slot){0};
    device->active = true;
    if (!block_device_init(
            &device->block, &block_ops, device, capacity,
            VIRTIO_BLK_SECTOR_BYTES, device->read_only,
            device->flush_supported)) {
        device->active = false;
        goto fail;
    }
    return true;

fail:
    if (device->queue.active &&
        !virtio_pci_queue_destroy(&device->queue))
        panic("virtio-blk open rollback queue destroy failed");
    if (device->request_memory.active &&
        !dma_free_coherent(&device->request_memory))
        panic("virtio-blk open rollback request DMA release failed");
    if (device->transport.active &&
        !virtio_pci_close(&device->transport))
        panic("virtio-blk open rollback transport close failed");
    device->capacity_sectors = 0;
    device->flush_supported = false;
    device->read_only = false;
    device->free_requests = 0;
    return false;
}

bool virtio_blk_close(struct virtio_blk_device *device) {
    if (!device || !device->active)
        return false;

    if (device->block.active &&
        !block_device_deactivate(&device->block))
        return false;

    /*
     * Reset first: caller-owned request buffers are allowed to disappear only
     * after the device can no longer DMA through this queue.  Each resource
     * test also makes close retryable after a later teardown stage failed:
     * storage publication keeps the owner object alive while its slot is
     * DYING, so a retry must continue rather than reject an already released
     * queue or DMA allocation.
     */
    if (device->transport.active &&
        !virtio_pci_reset(&device->transport))
        return false;
    if (device->queue.active &&
        !virtio_pci_queue_destroy(&device->queue))
        return false;
    if (device->request_memory.active &&
        !dma_free_coherent(&device->request_memory))
        panic("virtio-blk lost request DMA allocation during close");
    if (device->transport.active &&
        !virtio_pci_close(&device->transport))
        return false;

    device->capacity_sectors = 0;
    device->flush_supported = false;
    device->read_only = false;
    device->free_requests = 0;
    for (uint32_t i = 0; i < VIRTIO_BLK_REQUEST_COUNT; i++)
        device->requests[i] = (struct virtio_blk_request_slot){0};
    device->active = false;
    return true;
}

struct block_device *virtio_blk_block_device(struct virtio_blk_device *device) {
    return device && device->active && device->block.active
        ? &device->block : NULL;
}

static struct virtio_blk_request_slot *request_acquire(
    struct virtio_blk_device *device, uint32_t *index_out) {
    for (uint32_t i = 0; i < VIRTIO_BLK_REQUEST_COUNT; i++) {
        uint8_t bit = (uint8_t)BIT(i);
        if (!(device->free_requests & bit)) continue;
        device->free_requests &= (uint8_t)~bit;
        struct virtio_blk_request_slot *request = &device->requests[i];
        if (request->active) panic("virtio-blk request free-list corruption");
        request->active = true;
        *index_out = i;
        return request;
    }
    return NULL;
}

static void request_release(struct virtio_blk_device *device,
                            struct virtio_blk_request_slot *request,
                            uint32_t index) {
    if (!request->active || index >= VIRTIO_BLK_REQUEST_COUNT ||
        device->free_requests & BIT(index))
        panic("virtio-blk duplicate request release");
    *request = (struct virtio_blk_request_slot){0};
    device->free_requests |= (uint8_t)BIT(index);
}

static bool request_range_valid(const struct virtio_blk_device *device,
                                uint64_t sector, uint32_t payload_bytes) {
    if (!payload_bytes || payload_bytes % VIRTIO_BLK_SECTOR_BYTES)
        return false;
    uint64_t sectors = payload_bytes / VIRTIO_BLK_SECTOR_BYTES;
    return sectors <= device->capacity_sectors &&
           sector <= device->capacity_sectors - sectors;
}

static bool request_add(struct virtio_blk_device *device,
                        enum virtio_blk_operation operation, uint64_t sector,
                        uint64_t payload_device_address,
                        uint32_t payload_bytes, void *token) {
    if (!device || !device->active || !token ||
        (operation != VIRTIO_BLK_FLUSH &&
         (!request_range_valid(device, sector, payload_bytes) ||
          payload_device_address > UINT64_MAX - (payload_bytes - 1U))) ||
        (operation == VIRTIO_BLK_WRITE && device->read_only) ||
        (operation == VIRTIO_BLK_FLUSH &&
         (!device->flush_supported || sector || payload_device_address ||
          payload_bytes)))
        return false;

    uint32_t index;
    struct virtio_blk_request_slot *request = request_acquire(device, &index);
    if (!request) return false;

    struct virtio_blk_dma_request *dma = request_dma(device, index);
    dma->header = (struct virtio_blk_req_header) {
        .type = operation == VIRTIO_BLK_READ ? VIRTIO_BLK_T_IN :
                operation == VIRTIO_BLK_WRITE ? VIRTIO_BLK_T_OUT :
                                                VIRTIO_BLK_T_FLUSH,
        .reserved = 0,
        .sector = operation == VIRTIO_BLK_FLUSH ? 0 : sector,
    };
    dma->status = VIRTIO_BLK_S_PENDING;
    request->caller_token = token;
    request->payload_bytes = payload_bytes;
    request->operation = operation;

    uint64_t base = request_device_address(device, index);
    const struct virtio_pci_queue_buffer buffers[3] = {
        {
            .device_address = base,
            .length = BLK_HEADER_BYTES,
            .flags = 0,
        },
        {
            .device_address = payload_device_address,
            .length = payload_bytes,
            .flags = operation == VIRTIO_BLK_READ ? VIRTQ_DESC_F_WRITE : 0,
        },
        {
            .device_address = base +
                offsetof(struct virtio_blk_dma_request, status),
            .length = 1,
            .flags = VIRTQ_DESC_F_WRITE,
        },
    };

    bool added;
    if (operation == VIRTIO_BLK_FLUSH) {
        const struct virtio_pci_queue_buffer flush_buffers[2] = {
            buffers[0], buffers[2],
        };
        added = virtio_pci_queue_add_chain(
            &device->queue, flush_buffers, ARRAY_LEN(flush_buffers), request);
    } else {
        added = virtio_pci_queue_add_chain(
            &device->queue, buffers, ARRAY_LEN(buffers), request);
    }
    if (!added) request_release(device, request, index);
    return added;
}

bool virtio_blk_add_read(struct virtio_blk_device *device, uint64_t sector,
                         uint64_t payload_device_address,
                         uint32_t payload_bytes, void *token) {
    return request_add(device, VIRTIO_BLK_READ, sector,
                       payload_device_address, payload_bytes, token);
}

bool virtio_blk_add_write(struct virtio_blk_device *device, uint64_t sector,
                          uint64_t payload_device_address,
                          uint32_t payload_bytes, void *token) {
    return request_add(device, VIRTIO_BLK_WRITE, sector,
                       payload_device_address, payload_bytes, token);
}

bool virtio_blk_add_flush(struct virtio_blk_device *device, void *token) {
    return request_add(device, VIRTIO_BLK_FLUSH, 0, 0, 0, token);
}

bool virtio_blk_kick(struct virtio_blk_device *device) {
    return device && device->active && virtio_pci_queue_kick(&device->queue);
}

static bool request_from_token(struct virtio_blk_device *device, void *token,
                               struct virtio_blk_request_slot **request_out,
                               uint32_t *index_out) {
    uintptr_t base = (uintptr_t)&device->requests[0];
    uintptr_t address = (uintptr_t)token;
    size_t bytes = sizeof(device->requests);
    if (address < base || address >= base + bytes ||
        (address - base) % sizeof(device->requests[0]))
        return false;
    uint32_t index = (uint32_t)((address - base) /
                                sizeof(device->requests[0]));
    struct virtio_blk_request_slot *request = &device->requests[index];
    if (!request->active) return false;
    *request_out = request;
    *index_out = index;
    return true;
}

static enum virtio_blk_completion_state finish_completion(
    struct virtio_blk_device *device, void *token, uint32_t used_length,
    struct virtio_blk_completion *completion) {
    struct virtio_blk_request_slot *request;
    uint32_t index;
    if (!request_from_token(device, token, &request, &index)) {
        device->transport.failed = true;
        return VIRTIO_BLK_COMPLETION_ERROR;
    }

    struct virtio_blk_dma_request *dma = request_dma(device, index);
    uint32_t expected = request->operation == VIRTIO_BLK_READ
        ? request->payload_bytes + 1U : 1U;
    enum virtio_blk_result result;
    if (used_length != expected) {
        result = VIRTIO_BLK_RESULT_TRANSPORT;
        device->transport.failed = true;
    } else if (dma->status == VIRTIO_BLK_S_OK) {
        result = VIRTIO_BLK_RESULT_OK;
    } else if (dma->status == VIRTIO_BLK_S_IOERR) {
        result = VIRTIO_BLK_RESULT_IOERR;
    } else if (dma->status == VIRTIO_BLK_S_UNSUPP) {
        result = VIRTIO_BLK_RESULT_UNSUPPORTED;
    } else {
        result = VIRTIO_BLK_RESULT_TRANSPORT;
        device->transport.failed = true;
    }

    *completion = (struct virtio_blk_completion) {
        .token = request->caller_token,
        .result = result,
        .bytes = result == VIRTIO_BLK_RESULT_OK ? request->payload_bytes : 0,
    };
    request_release(device, request, index);
    return VIRTIO_BLK_COMPLETION_READY;
}

enum virtio_blk_completion_state virtio_blk_poll(
    struct virtio_blk_device *device, struct virtio_blk_completion *completion) {
    if (!device || !device->active || !completion)
        return VIRTIO_BLK_COMPLETION_ERROR;
    void *token = NULL;
    uint32_t used_length = 0;
    if (!virtio_pci_queue_poll(&device->queue, &token, &used_length))
        return device->transport.failed ? VIRTIO_BLK_COMPLETION_ERROR
                                        : VIRTIO_BLK_COMPLETION_EMPTY;
    return finish_completion(device, token, used_length, completion);
}

enum virtio_blk_completion_state virtio_blk_wait(
    struct virtio_blk_device *device, uint64_t timeout_ns,
    struct virtio_blk_completion *completion) {
    if (!device || !device->active || !completion || !timeout_ns)
        return VIRTIO_BLK_COMPLETION_ERROR;
    void *token = NULL;
    uint32_t used_length = 0;
    if (!virtio_pci_queue_wait(
            &device->queue, timeout_ns, &token, &used_length))
        return device->transport.failed ? VIRTIO_BLK_COMPLETION_ERROR
                                        : VIRTIO_BLK_COMPLETION_EMPTY;
    return finish_completion(device, token, used_length, completion);
}

static uint8_t *payload_cpu(struct dma_allocation *io, uint32_t index) {
    return (uint8_t *)io->cpu_addr +
           (size_t)index * VIRTIO_BLK_SECTOR_BYTES;
}

static const uint8_t *payload_cpu_const(const struct dma_allocation *io,
                                        uint32_t index) {
    return (const uint8_t *)io->cpu_addr +
           (size_t)index * VIRTIO_BLK_SECTOR_BYTES;
}

static uint64_t payload_device(const struct dma_allocation *io,
                               uint32_t index) {
    return io->device_addr + (uint64_t)index * VIRTIO_BLK_SECTOR_BYTES;
}

static bool pattern_matches(const struct dma_allocation *io, uint32_t index,
                            uint8_t seed) {
    const uint8_t *data = payload_cpu_const(io, index);
    for (uint32_t offset = 0; offset < VIRTIO_BLK_SECTOR_BYTES; offset++)
        if (data[offset] != (uint8_t)(seed + offset * 37U))
            return false;
    return true;
}

static const struct pci_device *find_virtio_block_device(void) {
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *candidate = pci_device_at(i);
        if (virtio_blk_pci_device_supported(candidate))
            return candidate;
    }
    return NULL;
}

bool virtio_blk_selftest(void) {
    static const uint64_t sectors[VIRTIO_BLK_REQUEST_COUNT] = { 40U, 41U };
    static const uint8_t seeds[VIRTIO_BLK_REQUEST_COUNT] = { 0x11U, 0xa7U };

    const struct pci_device *pci_device = find_virtio_block_device();
    if (!pci_device) return false;

    static struct virtio_blk_device block;
    struct dma_allocation io = {0};
    uint8_t request_ids[VIRTIO_BLK_REQUEST_COUNT] = {0, 1};

    bool opened = virtio_blk_open(pci_device, &block);
    uint64_t capacity = opened ? block.capacity_sectors : 0;
    bool flush_supported = opened && block.flush_supported;
    struct virtio_blk_completion empty_completion;
    bool initially_empty = opened &&
        virtio_blk_poll(&block, &empty_completion) ==
            VIRTIO_BLK_COMPLETION_EMPTY;
    bool configured = initially_empty && capacity > BLK_SCRATCH_LBA;
    bool allocated = configured &&
        dma_alloc_coherent(
            VIRTIO_BLK_REQUEST_COUNT * VIRTIO_BLK_SECTOR_BYTES,
            PAGE_SIZE, UINT64_MAX, &io);

    bool was_read_only = block.read_only;
    if (allocated) block.read_only = true;
    bool read_only_rejected = allocated && !virtio_blk_add_write(
        &block, BLK_SCRATCH_LBA, payload_device(&io, 0),
        VIRTIO_BLK_SECTOR_BYTES, &request_ids[0]);
    if (allocated) block.read_only = was_read_only;

    bool rejected = read_only_rejected &&
        !virtio_blk_add_read(&block, capacity, payload_device(&io, 0),
                             VIRTIO_BLK_SECTOR_BYTES, &request_ids[0]) &&
        !virtio_blk_add_read(&block, 0, UINT64_MAX,
                             VIRTIO_BLK_SECTOR_BYTES, &request_ids[0]) &&
        !virtio_blk_add_read(&block, 0, payload_device(&io, 0),
                             VIRTIO_BLK_SECTOR_BYTES - 1U, &request_ids[0]);

    bool submitted = rejected;
    for (uint32_t i = 0; i < VIRTIO_BLK_REQUEST_COUNT && submitted; i++) {
        memset(payload_cpu(&io, i), i ? 0x5aU : 0xa5U,
               VIRTIO_BLK_SECTOR_BYTES);
        submitted = virtio_blk_add_read(
            &block, sectors[i], payload_device(&io, i),
            VIRTIO_BLK_SECTOR_BYTES, &request_ids[i]);
    }

    bool bounded = submitted && !virtio_blk_add_read(
        &block, sectors[0], payload_device(&io, 0),
        VIRTIO_BLK_SECTOR_BYTES, &request_ids[0]);
    bool kicked = bounded && virtio_blk_kick(&block);
    bool irq_seen = kicked &&
        completion_wait_timeout(&block.queue.completion, BLK_TIMEOUT_NS) ==
            COMPLETION_OK;

    uint8_t seen = 0;
    bool completed = irq_seen;
    for (uint32_t i = 0; i < VIRTIO_BLK_REQUEST_COUNT && completed; i++) {
        struct virtio_blk_completion completion;
        completed = virtio_blk_wait(&block, BLK_TIMEOUT_NS, &completion) ==
                    VIRTIO_BLK_COMPLETION_READY;
        if (!completed) break;

        uint32_t request;
        if (completion.token == &request_ids[0]) request = 0;
        else if (completion.token == &request_ids[1]) request = 1;
        else {
            completed = false;
            break;
        }

        uint8_t bit = (uint8_t)BIT(request);
        if ((seen & bit) || completion.result != VIRTIO_BLK_RESULT_OK ||
            completion.bytes != VIRTIO_BLK_SECTOR_BYTES) {
            completed = false;
            break;
        }
        seen |= bit;
    }
    completed = completed &&
        seen == request_mask() && block.free_requests == request_mask() &&
        block.queue.outstanding == 0 &&
        block.queue.descriptor_free_count == block.queue.size;

    bool witnesses = completed &&
        pattern_matches(&io, 0, seeds[0]) &&
        pattern_matches(&io, 1, seeds[1]);

    /*
     * Only mutate the deterministic integration fixture. Normal run images
     * remain read-only from the selftest's point of view.
     */
    bool writeback = false;
    if (witnesses) {
        uint8_t write_token = 0;
        for (uint32_t offset = 0; offset < VIRTIO_BLK_SECTOR_BYTES; offset++)
            payload_cpu(&io, 0)[offset] =
                (uint8_t)(BLK_SCRATCH_SEED + offset * 37U);
        bool write_submitted = virtio_blk_add_write(
            &block, BLK_SCRATCH_LBA, payload_device(&io, 0),
            VIRTIO_BLK_SECTOR_BYTES, &write_token) &&
            virtio_blk_kick(&block);
        struct virtio_blk_completion completion;
        bool write_completed = write_submitted &&
            virtio_blk_wait(&block, BLK_TIMEOUT_NS, &completion) ==
                VIRTIO_BLK_COMPLETION_READY &&
            completion.token == &write_token &&
            completion.result == VIRTIO_BLK_RESULT_OK &&
            completion.bytes == VIRTIO_BLK_SECTOR_BYTES;

        bool flushed = write_completed;
        uint8_t flush_token = 0;
        if (write_completed && flush_supported) {
            bool flush_submitted = virtio_blk_add_flush(
                &block, &flush_token) && virtio_blk_kick(&block);
            flushed = flush_submitted &&
                virtio_blk_wait(&block, BLK_TIMEOUT_NS, &completion) ==
                    VIRTIO_BLK_COMPLETION_READY &&
                completion.token == &flush_token &&
                completion.result == VIRTIO_BLK_RESULT_OK &&
                completion.bytes == 0;
        }

        uint8_t read_token = 0;
        if (flushed)
            memset(payload_cpu(&io, 0), 0xc3U, VIRTIO_BLK_SECTOR_BYTES);
        bool read_submitted = flushed &&
            virtio_blk_add_read(
                &block, BLK_SCRATCH_LBA, payload_device(&io, 0),
                VIRTIO_BLK_SECTOR_BYTES, &read_token) &&
            virtio_blk_kick(&block);
        bool read_completed = read_submitted &&
            virtio_blk_wait(&block, BLK_TIMEOUT_NS, &completion) ==
                VIRTIO_BLK_COMPLETION_READY &&
            completion.token == &read_token &&
            completion.result == VIRTIO_BLK_RESULT_OK &&
            completion.bytes == VIRTIO_BLK_SECTOR_BYTES;

        writeback = read_completed &&
            pattern_matches(&io, 0, BLK_SCRATCH_SEED) &&
            block.free_requests == request_mask() &&
            block.queue.outstanding == 0 &&
            block.queue.descriptor_free_count == block.queue.size;
    }

    /*
     * Device teardown performs the reset/queue ownership barrier before the
     * caller-owned request DMA allocation is released.
     */
    bool closed = !opened || virtio_blk_close(&block);
    bool io_freed = !allocated || (closed && dma_free_coherent(&io));
    bool ok = opened && initially_empty && configured && allocated &&
              read_only_rejected && rejected && submitted && bounded &&
              kicked && irq_seen && completed &&
              (!witnesses || writeback) && closed && io_freed;

    if (ok)
        kprintf("TEST-DIAG driver.virtio_blk capacity=%llu reads=%u writes=%u "
                "flush=%u witnesses=%s readback=%s irq=1 reset=ok\n",
                (unsigned long long)capacity, witnesses ? 3U : 2U,
                witnesses ? 1U : 0U, flush_supported ? 1U : 0U,
                witnesses ? "ok" : "other",
                witnesses ? "ok" : "skipped");
    return ok;
}

static bool block_request_complete(struct block_device *device,
                                   const struct block_request *request,
                                   uint64_t expected_bytes) {
    struct block_completion completion;
    return block_device_add(device, request) && block_device_kick(device) &&
           block_device_wait(device, BLK_TIMEOUT_NS, &completion) ==
               BLOCK_COMPLETION_READY &&
           completion.token == request->token &&
           completion.result == BLOCK_RESULT_OK &&
           completion.bytes == expected_bytes;
}

bool virtio_blk_block_selftest(void) {
    const struct pci_device *pci_device = find_virtio_block_device();
    if (!pci_device) return false;

    static struct virtio_blk_device block;
    struct dma_allocation payload = {0};
    bool opened = virtio_blk_open(pci_device, &block);
    struct block_device *device = opened
        ? virtio_blk_block_device(&block) : NULL;
    uint64_t capacity = device ? device->capacity_blocks : 0;
    uint32_t sector_size = device ? device->logical_block_size : 0;
    bool properties = device &&
        capacity == block.capacity_sectors && capacity > BLK_SCRATCH_LBA &&
        sector_size == VIRTIO_BLK_SECTOR_BYTES &&
        !device->read_only && device->flush_supported;
    bool allocated = properties && dma_alloc_coherent(
        VIRTIO_BLK_SECTOR_BYTES, PAGE_SIZE, UINT64_MAX, &payload);

    uint8_t read_token = 1;
    if (allocated)
        memset(payload.cpu_addr, 0xa5U, VIRTIO_BLK_SECTOR_BYTES);
    const struct block_request read_witness = {
        .operation = BLOCK_READ,
        .lba = 40,
        .payload_device_address = payload.device_addr,
        .payload_bytes = VIRTIO_BLK_SECTOR_BYTES,
        .token = &read_token,
    };
    bool read = allocated && block_request_complete(
        device, &read_witness, VIRTIO_BLK_SECTOR_BYTES);
    bool witness = read && pattern_matches(&payload, 0, 0x11U);

    uint8_t write_token = 2;
    if (witness) {
        uint8_t *bytes = payload.cpu_addr;
        for (uint32_t offset = 0; offset < VIRTIO_BLK_SECTOR_BYTES; offset++)
            bytes[offset] = (uint8_t)(0x6dU + offset * 37U);
    }
    const struct block_request write = {
        .operation = BLOCK_WRITE,
        .lba = BLK_SCRATCH_LBA,
        .payload_device_address = payload.device_addr,
        .payload_bytes = VIRTIO_BLK_SECTOR_BYTES,
        .token = &write_token,
    };
    bool written = witness && block_request_complete(
        device, &write, VIRTIO_BLK_SECTOR_BYTES);

    uint8_t flush_token = 3;
    const struct block_request flush = {
        .operation = BLOCK_FLUSH,
        .token = &flush_token,
    };
    bool flushed = written && block_request_complete(device, &flush, 0);

    uint8_t readback_token = 4;
    if (flushed)
        memset(payload.cpu_addr, 0xc3U, VIRTIO_BLK_SECTOR_BYTES);
    const struct block_request readback = {
        .operation = BLOCK_READ,
        .lba = BLK_SCRATCH_LBA,
        .payload_device_address = payload.device_addr,
        .payload_bytes = VIRTIO_BLK_SECTOR_BYTES,
        .token = &readback_token,
    };
    bool read_back = flushed && block_request_complete(
        device, &readback, VIRTIO_BLK_SECTOR_BYTES) &&
        pattern_matches(&payload, 0, 0x6dU);

    bool closed = !opened || virtio_blk_close(&block);
    bool detached = closed && !virtio_blk_block_device(&block);
    bool freed = !allocated || (detached && dma_free_coherent(&payload));
    bool ok = opened && properties && allocated && read && witness && written &&
              flushed && read_back && closed && detached && freed;
    if (ok)
        kprintf("TEST-DIAG block.virtio capacity=%llu sector=%u "
                "read=ok write=ok flush=ok readback=ok\n",
                (unsigned long long)capacity, sector_size);
    return ok;
}
