#include <manson/virtio_rng.h>
#include <manson/virtio_pci.h>
#include <manson/pci.h>
#include <manson/dma.h>
#include <manson/print.h>

#define VIRTIO_DEVICE_RNG 4U
#define RNG_REQUEST_BYTES 64U
#define RNG_SEGMENT_BYTES (RNG_REQUEST_BYTES / 2U)
#define RNG_BATCH_REQUESTS 4U
#define RNG_TOTAL_BYTES (RNG_REQUEST_BYTES * RNG_BATCH_REQUESTS)
#define RNG_TIMEOUT_NS 1000000000ULL

struct rng_request_state {
    bool completed;
};

static uint8_t *rng_request_bytes(struct dma_allocation *data, uint32_t request) {
    return (uint8_t *)data->cpu_addr + request * RNG_REQUEST_BYTES;
}

static void rng_fill(struct dma_allocation *data, uint32_t request,
                     uint8_t value) {
    uint8_t *bytes = rng_request_bytes(data, request);
    for (uint32_t i = 0; i < RNG_REQUEST_BYTES; i++) bytes[i] = value;
}

static bool rng_zeroed(struct dma_allocation *data, uint32_t request,
                       uint32_t used) {
    const uint8_t *bytes = rng_request_bytes(data, request);
    for (uint32_t i = 0; i < used; i++)
        if (bytes[i] != 0) return false;
    return true;
}

static void rng_buffers(const struct dma_allocation *data, uint32_t request,
                        struct virtio_pci_queue_buffer buffers[2]) {
    uint64_t base = data->device_addr + (uint64_t)request * RNG_REQUEST_BYTES;
    buffers[0] = (struct virtio_pci_queue_buffer) {
        .device_address = base,
        .length = RNG_SEGMENT_BYTES,
        .flags = VIRTQ_DESC_F_WRITE,
    };
    buffers[1] = (struct virtio_pci_queue_buffer) {
        .device_address = base + RNG_SEGMENT_BYTES,
        .length = RNG_REQUEST_BYTES - RNG_SEGMENT_BYTES,
        .flags = VIRTQ_DESC_F_WRITE,
    };
}

static bool rng_accept_completion(
    struct rng_request_state requests[RNG_BATCH_REQUESTS],
    struct dma_allocation *data, void *token, uint32_t used) {
    for (uint32_t i = 0; i < RNG_BATCH_REQUESTS; i++) {
        if (token != &requests[i]) continue;
        if (requests[i].completed || used <= RNG_SEGMENT_BYTES ||
            used > RNG_REQUEST_BYTES || !rng_zeroed(data, i, used))
            return false;
        requests[i].completed = true;
        return true;
    }
    return false;
}

bool virtio_rng_selftest(void) {
    const struct pci_device *device = NULL;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *candidate = pci_device_at(i);
        if (candidate && candidate->vendor == 0x1af4 &&
            candidate->device_id == 0x1040U + VIRTIO_DEVICE_RNG) {
            device = candidate;
            break;
        }
    }
    if (!device) return false;

    static struct virtio_pci_transport transport;
    static struct virtio_pci_queue queue;
    struct dma_allocation data = {0};
    struct rng_request_state requests[RNG_BATCH_REQUESTS] = {0};

    bool opened = virtio_pci_open(device, VIRTIO_DEVICE_RNG, &transport);
    bool queued = opened && virtio_pci_queue_create(&transport, 0, 8, 0, &queue);
    bool allocated = queued && dma_alloc_coherent(
        RNG_TOTAL_BYTES, PAGE_SIZE, UINT64_MAX, &data);
    if (allocated) {
        for (uint32_t i = 0; i < RNG_BATCH_REQUESTS; i++)
            rng_fill(&data, i, (uint8_t)(0xa0U + i));
    }
    bool started = allocated && virtio_pci_start(&transport);

    bool added = started && queue.size == RNG_BATCH_REQUESTS * 2U;
    for (uint32_t i = 0; added && i < RNG_BATCH_REQUESTS; i++) {
        struct virtio_pci_queue_buffer buffers[2];
        rng_buffers(&data, i, buffers);
        added = virtio_pci_queue_add_chain(
            &queue, buffers, ARRAY_LEN(buffers), &requests[i]);
    }
    bool batch_ready = added &&
        queue.outstanding == RNG_BATCH_REQUESTS &&
        queue.descriptor_free_count == 0 && queue.kick_pending;
    bool kicked = batch_ready && virtio_pci_queue_kick(&queue) &&
                  !queue.kick_pending;

    /*
     * Consume one wake token before touching the used ring. This makes irq=1
     * a real device-generated MSI-X witness rather than a hard-coded claim.
     */
    bool irq_seen = kicked &&
        completion_wait_timeout(&queue.completion, RNG_TIMEOUT_NS) ==
            COMPLETION_OK;

    bool batch_completed = irq_seen;
    uint32_t used_last = 0;
    for (uint32_t i = 0; batch_completed && i < RNG_BATCH_REQUESTS; i++) {
        void *token = NULL;
        uint32_t used = 0;
        batch_completed = virtio_pci_queue_wait(
            &queue, RNG_TIMEOUT_NS, &token, &used) &&
            rng_accept_completion(requests, &data, token, used);
        if (batch_completed) used_last = used;
    }
    bool batch_released = batch_completed && queue.outstanding == 0 &&
                          queue.descriptor_free_count == queue.size;
    for (uint32_t i = 0; batch_released && i < RNG_BATCH_REQUESTS; i++)
        batch_released = requests[i].completed;

    struct virtio_pci_queue_buffer recycle_buffers[2] = {0};
    if (batch_released) {
        rng_fill(&data, 0, 0x5aU);
        requests[0].completed = false;
        rng_buffers(&data, 0, recycle_buffers);
    }
    bool recycled = batch_released && virtio_pci_queue_submit_chain(
        &queue, recycle_buffers, ARRAY_LEN(recycle_buffers), &requests[0]);
    void *recycle_token = NULL;
    uint32_t recycle_used = 0;
    recycled = recycled && virtio_pci_queue_wait(
        &queue, RNG_TIMEOUT_NS, &recycle_token, &recycle_used) &&
        recycle_token == &requests[0] &&
        rng_accept_completion(requests, &data, recycle_token, recycle_used) &&
        queue.outstanding == 0 && queue.descriptor_free_count == queue.size;
    if (recycled) used_last = recycle_used;

    bool reset = opened && virtio_pci_reset(&transport);
    bool data_freed = !allocated || (reset && dma_free_coherent(&data));
    bool queue_freed = !queued || (reset && virtio_pci_queue_destroy(&queue));
    bool closed = !opened || (queue_freed && virtio_pci_close(&transport));
    bool ok = opened && queued && allocated && started && batch_ready && kicked &&
              irq_seen && batch_completed && batch_released && recycled &&
              reset && data_freed && queue_freed && closed;
    if (ok)
        kprintf("TEST-DIAG driver.virtio_rng bytes=%u requests=5 "
                "peak_outstanding=4 batch=4 recycle=ok irq=1 reset=ok\n",
                used_last);
    return ok;
}
