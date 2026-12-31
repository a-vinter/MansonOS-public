#include <manson/virtio_pci.h>
#include <manson/string.h>
#include <manson/time.h>
#include <manson/cpu.h>

#define VIRTIO_PCI_VENDOR_CAP 0x09U
#define VIRTIO_PCI_CAP_COMMON 1U
#define VIRTIO_PCI_CAP_NOTIFY 2U
#define VIRTIO_PCI_CAP_ISR 3U
#define VIRTIO_PCI_CAP_DEVICE 4U
#define VIRTIO_PCI_MODERN_DEVICE_BASE 0x1040U

#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_CONFIG_NO_VECTOR UINT16_MAX
#define VIRTIO_RESET_TIMEOUT_NS 100000000ULL

#define COMMON_DEVICE_FEATURE_SELECT 0U
#define COMMON_DEVICE_FEATURE 4U
#define COMMON_DRIVER_FEATURE_SELECT 8U
#define COMMON_DRIVER_FEATURE 12U
#define COMMON_NUM_QUEUES 18U
#define COMMON_DEVICE_STATUS 20U
#define COMMON_CONFIG_GENERATION 21U
#define COMMON_QUEUE_SELECT 22U
#define COMMON_QUEUE_SIZE 24U
#define COMMON_QUEUE_MSIX_VECTOR 26U
#define COMMON_QUEUE_ENABLE 28U
#define COMMON_QUEUE_NOTIFY_OFF 30U
#define COMMON_QUEUE_DESC 32U
#define COMMON_QUEUE_DRIVER 40U
#define COMMON_QUEUE_DEVICE 48U
#define COMMON_MIN_LENGTH 56U

struct virtio_cap_record {
    uint8_t bar;
    uint8_t type;
    uint32_t offset;
    uint32_t length;
    uint32_t notify_multiplier;
    bool present;
};

static_assert(sizeof(struct virtq_descriptor) == 16);
static_assert(sizeof(struct virtq_used_element) == 8);

static volatile void *common_ptr(struct virtio_pci_transport *transport,
                                 size_t offset, size_t width) {
    return mmio_region_ptr(&transport->common, offset, width);
}

static bool status_write(struct virtio_pci_transport *transport, uint8_t status) {
    volatile void *address = common_ptr(transport, COMMON_DEVICE_STATUS, 1);
    if (!address) return false;
    mmio_write8(address, status);
    return mmio_read8(address) == status;
}

static bool status_add(struct virtio_pci_transport *transport, uint8_t bits) {
    volatile void *address = common_ptr(transport, COMMON_DEVICE_STATUS, 1);
    if (!address) return false;
    uint8_t status = mmio_read8(address);
    if (status & VIRTIO_STATUS_FAILED) return false;
    status |= bits;
    mmio_write8(address, status);
    return (mmio_read8(address) & bits) == bits;
}

static bool reset_device(struct virtio_pci_transport *transport) {
    volatile void *address = common_ptr(transport, COMMON_DEVICE_STATUS, 1);
    if (!address) return false;
    mmio_write8(address, 0);
    uint64_t deadline = monotonic_ns() + VIRTIO_RESET_TIMEOUT_NS;
    while (mmio_read8(address) != 0) {
        if (monotonic_ns() >= deadline) return false;
        cpu_pause();
    }
    transport->started = false;
    return true;
}

static bool read_vendor_capability(const struct pci_device *device,
                                   uint8_t capability_offset,
                                   struct virtio_cap_record *record) {
    uint8_t length, type;
    if (!record ||
        !pci_config_read8(device, capability_offset + 2U, &length) ||
        !pci_config_read8(device, capability_offset + 3U, &type) ||
        length < 4U || (uint16_t)capability_offset + length > 256U)
        return false;

    /*
     * Only capabilities consumed as fixed BAR-backed regions are validated
     * here. DEVICE_CFG is optional and mapped when present, PCI_CFG is a
     * driver-programmed access window, and reserved cfg_type values must be
     * ignored rather than rejected.
     */
    *record = (struct virtio_cap_record) {
        .type = type,
        .present = true,
    };

    if (type != VIRTIO_PCI_CAP_COMMON &&
        type != VIRTIO_PCI_CAP_NOTIFY &&
        type != VIRTIO_PCI_CAP_ISR &&
        type != VIRTIO_PCI_CAP_DEVICE)
        return true;

    uint8_t bar;
    uint32_t offset, region_length;
    if (length < 16U ||
        !pci_config_read8(device, capability_offset + 4U, &bar) ||
        !pci_config_read32(device, capability_offset + 8U, &offset) ||
        !pci_config_read32(device, capability_offset + 12U, &region_length) ||
        bar >= ARRAY_LEN(device->bars) || !region_length)
        return false;

    uint32_t multiplier = 0;
    if (type == VIRTIO_PCI_CAP_NOTIFY) {
        if (length < 20U ||
            !pci_config_read32(device, capability_offset + 16U, &multiplier) ||
            !multiplier)
            return false;
    }

    record->bar = bar;
    record->offset = offset;
    record->length = region_length;
    record->notify_multiplier = multiplier;
    return true;
}

static bool map_capability(struct pci_device_claim *claim,
                           const struct virtio_cap_record *capability,
                           struct pci_bar bars[6], bool probed[6],
                           struct mmio_region *region) {
    uint8_t index = capability->bar;
    if (!probed[index]) {
        if (!pci_bar_probe(claim, index, &bars[index])) return false;
        probed[index] = true;
    }
    const struct pci_bar *bar = &bars[index];
    if ((bar->kind != PCI_BAR_MMIO32 && bar->kind != PCI_BAR_MMIO64) ||
        !bar->base || capability->offset > bar->size ||
        capability->length > bar->size - capability->offset ||
        bar->base > UINT64_MAX - capability->offset)
        return false;
    return mmio_map(bar->base + capability->offset, capability->length, region);
}

static bool negotiate_features(struct virtio_pci_transport *transport,
                               uint64_t required_features,
                               uint64_t optional_features) {
    volatile void *feature_select = common_ptr(
        transport, COMMON_DEVICE_FEATURE_SELECT, 4);
    volatile void *device_feature = common_ptr(
        transport, COMMON_DEVICE_FEATURE, 4);
    volatile void *driver_select = common_ptr(
        transport, COMMON_DRIVER_FEATURE_SELECT, 4);
    volatile void *driver_feature = common_ptr(
        transport, COMMON_DRIVER_FEATURE, 4);
    if (!feature_select || !device_feature || !driver_select || !driver_feature)
        return false;

    mmio_write32(feature_select, 0);
    uint64_t offered = mmio_read32(device_feature);
    mmio_write32(feature_select, 1);
    offered |= (uint64_t)mmio_read32(device_feature) << 32;

    uint64_t mandatory = required_features | BIT(VIRTIO_F_VERSION_1);
    if ((offered & mandatory) != mandatory) return false;
    uint64_t accepted = mandatory | (optional_features & offered);

    mmio_write32(driver_select, 0);
    mmio_write32(driver_feature, (uint32_t)accepted);
    mmio_write32(driver_select, 1);
    mmio_write32(driver_feature, (uint32_t)(accepted >> 32));

    if (!status_add(transport, VIRTIO_STATUS_FEATURES_OK)) return false;
    volatile void *status = common_ptr(transport, COMMON_DEVICE_STATUS, 1);
    if (!status || !(mmio_read8(status) & VIRTIO_STATUS_FEATURES_OK))
        return false;

    transport->device_features = offered;
    transport->negotiated_features = accepted;
    return true;
}

bool virtio_pci_open_features(
    const struct pci_device *device, uint16_t device_type,
    uint64_t required_features, uint64_t optional_features,
    struct virtio_pci_transport *transport) {
    if (!device || !transport || transport->active || device->vendor != 0x1af4 ||
        device->device_id != VIRTIO_PCI_MODERN_DEVICE_BASE + device_type)
        return false;

    struct pci_device_claim claim = {0};
    if (!pci_device_claim_acquire(device, &claim)) return false;
    struct virtio_cap_record common = {0}, notify = {0}, isr = {0},
                             device_config = {0};
    struct pci_cap_iterator iterator;
    if (!pci_capabilities_begin(device, &iterator)) goto fail_claim;
    for (;;) {
        struct pci_capability capability;
        enum pci_cap_result result = pci_capability_next(
            device, &iterator, &capability);
        if (result == PCI_CAP_END) break;
        if (result == PCI_CAP_INVALID) goto fail_claim;
        if (capability.id != VIRTIO_PCI_VENDOR_CAP) continue;
        struct virtio_cap_record record;
        if (!read_vendor_capability(device, capability.offset, &record))
            goto fail_claim;
        struct virtio_cap_record *target = NULL;
        if (record.type == VIRTIO_PCI_CAP_COMMON) target = &common;
        else if (record.type == VIRTIO_PCI_CAP_NOTIFY) target = &notify;
        else if (record.type == VIRTIO_PCI_CAP_ISR) target = &isr;
        else if (record.type == VIRTIO_PCI_CAP_DEVICE) {
            /* Capability order expresses preference; keep the first one. */
            if (!device_config.present) device_config = record;
            continue;
        }
        else continue;
        if (target->present) goto fail_claim;
        *target = record;
    }
    if (!common.present || common.length < COMMON_MIN_LENGTH || !notify.present ||
        notify.length < sizeof(uint16_t) || !isr.present || isr.length < 1U)
        goto fail_claim;

    struct pci_bar bars[6] = {0};
    bool probed[6] = {0};
    struct mmio_region common_map = {0}, notify_map = {0}, isr_map = {0},
                       device_config_map = {0};
    if (!map_capability(&claim, &common, bars, probed, &common_map) ||
        !map_capability(&claim, &notify, bars, probed, &notify_map) ||
        !map_capability(&claim, &isr, bars, probed, &isr_map) ||
        (device_config.present &&
         !map_capability(&claim, &device_config, bars, probed,
                         &device_config_map)))
        goto fail_maps;

    uint16_t original_command;
    if (!pci_config_read16(device, 0x04, &original_command))
        goto fail_maps;
    if (!pci_command_update(device, PCI_COMMAND_MEMORY, 0, NULL)) {
        if (!pci_config_write16(device, 0x04, original_command))
            panic("virtio failed to restore command after enable failure");
        goto fail_maps;
    }

    uint32_t generation = transport->msix.generation;
    memset(transport, 0, sizeof(*transport));
    transport->device = device;
    transport->claim = claim;
    transport->common = common_map;
    transport->notify = notify_map;
    transport->isr = isr_map;
    transport->device_config = device_config_map;
    transport->notify_multiplier = notify.notify_multiplier;
    transport->original_command = original_command;
    transport->msix.generation = generation;
    transport->active = true;

    if (!reset_device(transport))
        panic("virtio device did not acknowledge reset during ownership transfer");
    if (!pci_msix_open(&transport->claim, &transport->msix) ||
        !status_write(transport, VIRTIO_STATUS_ACKNOWLEDGE) ||
        !status_add(transport, VIRTIO_STATUS_DRIVER) ||
        !negotiate_features(transport, required_features, optional_features))
        goto fail_active;
    return true;

fail_active:
    if (!reset_device(transport)) panic("virtio open rollback reset failed");
    if (transport->msix.active && !pci_msix_close(&transport->msix))
        panic("virtio open rollback MSI-X close failed");
    if (!pci_config_write16(device, 0x04, original_command) ||
        (transport->device_config.active &&
         !mmio_unmap(&transport->device_config)) ||
        !mmio_unmap(&transport->isr) || !mmio_unmap(&transport->notify) ||
        !mmio_unmap(&transport->common))
        panic("virtio open rollback failed");
    transport->active = false;
    if (!pci_device_claim_release(&transport->claim))
        panic("virtio open rollback lost PCI claim");
    return false;

fail_maps:
    if (device_config_map.active) mmio_unmap(&device_config_map);
    if (isr_map.active) mmio_unmap(&isr_map);
    if (notify_map.active) mmio_unmap(&notify_map);
    if (common_map.active) mmio_unmap(&common_map);
fail_claim:
    pci_device_claim_release(&claim);
    return false;
}

bool virtio_pci_open(const struct pci_device *device, uint16_t device_type,
                     struct virtio_pci_transport *transport) {
    return virtio_pci_open_features(device, device_type, 0, 0, transport);
}

bool virtio_pci_feature_negotiated(const struct virtio_pci_transport *transport,
                                   uint32_t feature) {
    return transport && transport->active && feature < 64U &&
           (transport->negotiated_features & BIT(feature)) != 0;
}

bool virtio_pci_device_config_read(struct virtio_pci_transport *transport,
                                   size_t offset, void *buffer,
                                   size_t length) {
    if (!transport || !transport->active || transport->failed || !buffer ||
        !length || !transport->device_config.active)
        return false;

    volatile void *generation = common_ptr(
        transport, COMMON_CONFIG_GENERATION, sizeof(uint8_t));
    volatile uint8_t *config = mmio_region_ptr(
        &transport->device_config, offset, length);
    if (!generation || !config) return false;

    /*
     * Device configuration fields wider than 32 bits are not guaranteed to be
     * atomic. Copy through byte MMIO accesses and retry the entire snapshot if
     * config_generation changes while it is being read.
     */
    uint8_t *destination = buffer;
    for (;;) {
        uint8_t before = mmio_read8(generation);
        for (size_t i = 0; i < length; i++)
            destination[i] = mmio_read8(config + i);
        uint8_t after = mmio_read8(generation);
        if (before == after) return true;
    }
}

static uint16_t floor_power_of_two(uint16_t value) {
    uint16_t result = 1;
    while (result <= value / 2U) result <<= 1;
    return result;
}

static void queue_interrupt(void *context) {
    struct virtio_pci_queue *queue = context;
    /*
     * A queue interrupt is a hint that used-ring progress exists, not one
     * completion token per request.  The MSI-X source for a queue is pinned
     * to one LAPIC, so producers are serialized; keep at most one pending
     * wake and let the waiter re-check used.idx before sleeping again.
     */
    if (atomic_load_explicit(&queue->completion.tokens,
                             memory_order_relaxed) == 0)
        (void)completion_complete(&queue->completion);
}

bool virtio_pci_queue_create(struct virtio_pci_transport *transport,
                             uint16_t queue_index, uint16_t maximum_size,
                             uint16_t msix_entry,
                             struct virtio_pci_queue *queue) {
    if (!transport || !transport->active || transport->started ||
        transport->failed || transport->active_queues || !queue ||
        queue->active || !maximum_size)
        return false;
    volatile void *num_queues_address = common_ptr(transport, COMMON_NUM_QUEUES, 2);
    volatile void *select = common_ptr(transport, COMMON_QUEUE_SELECT, 2);
    volatile void *size_address = common_ptr(transport, COMMON_QUEUE_SIZE, 2);
    if (!num_queues_address || !select || !size_address ||
        queue_index >= mmio_read16(num_queues_address))
        return false;
    mmio_write16(select, queue_index);
    uint16_t device_size = mmio_read16(size_address);
    if (!device_size) return false;
    uint16_t size = floor_power_of_two(
        device_size < maximum_size ? device_size : maximum_size);

    size_t descriptor_bytes = (size_t)size * sizeof(struct virtq_descriptor);
    size_t available_offset = descriptor_bytes;
    size_t available_bytes = 4U + (size_t)size * sizeof(uint16_t);
    size_t used_offset = ALIGN_UP(available_offset + available_bytes, 4U);
    size_t used_bytes = 4U + (size_t)size * sizeof(struct virtq_used_element);
    /*
     * CPU-only request tokens share the allocation but start on their own
     * cache line so device writes to the used ring do not false-share them.
     * Only the descriptor/avail/used addresses below are exposed to the device.
     */
    size_t token_offset = ALIGN_UP(used_offset + used_bytes, CACHE_LINE);
    size_t token_bytes = (size_t)size * sizeof(void *);
    size_t total = token_offset + token_bytes;
    struct dma_allocation memory = {0};
    if (!dma_alloc_coherent(total, PAGE_SIZE, UINT64_MAX, &memory)) return false;

    memset(queue, 0, sizeof(*queue));
    queue->transport = transport;
    queue->ring_memory = memory;
    queue->descriptors = memory.cpu_addr;
    queue->available = (volatile uint8_t *)memory.cpu_addr + available_offset;
    queue->used = (volatile uint8_t *)memory.cpu_addr + used_offset;
    queue->request_tokens = (void **)((uint8_t *)memory.cpu_addr + token_offset);
    queue->index = queue_index;
    queue->size = size;
    queue->descriptor_free_head = 0;
    queue->descriptor_free_count = size;
    for (uint16_t descriptor = 0; descriptor < size; descriptor++)
        queue->descriptors[descriptor].next =
            descriptor + 1U < size ? descriptor + 1U : UINT16_MAX;
    completion_init(&queue->completion);

    if (!pci_msix_vector_enable(&transport->msix, msix_entry, cpu_id(),
                                queue_interrupt, queue, &queue->interrupt))
        goto fail_memory;
    volatile void *queue_vector = common_ptr(
        transport, COMMON_QUEUE_MSIX_VECTOR, 2);
    if (!queue_vector) goto fail_vector;
    mmio_write16(queue_vector, msix_entry);
    if (mmio_read16(queue_vector) != msix_entry) goto fail_vector;

    uint64_t base = memory.device_addr;
    volatile void *queue_desc = common_ptr(transport, COMMON_QUEUE_DESC, 8);
    volatile void *queue_driver = common_ptr(transport, COMMON_QUEUE_DRIVER, 8);
    volatile void *queue_device = common_ptr(transport, COMMON_QUEUE_DEVICE, 8);
    if (!queue_desc || !queue_driver || !queue_device) goto fail_vector;
    mmio_write16(size_address, size);
    mmio_write64(queue_desc, base);
    mmio_write64(queue_driver, base + available_offset);
    mmio_write64(queue_device, base + used_offset);
    volatile void *notify_offset_address = common_ptr(
        transport, COMMON_QUEUE_NOTIFY_OFF, 2);
    volatile void *enable = common_ptr(transport, COMMON_QUEUE_ENABLE, 2);
    if (!notify_offset_address || !enable) goto fail_vector;
    uint64_t notify_offset = (uint64_t)mmio_read16(notify_offset_address) *
                             transport->notify_multiplier;
    if (notify_offset > transport->notify.length ||
        sizeof(uint16_t) > transport->notify.length - notify_offset ||
        ((uintptr_t)transport->notify.base + notify_offset) %
            _Alignof(uint16_t))
        goto fail_vector;
    queue->notify_register = transport->notify.base + notify_offset;
    mmio_write16(enable, 1);
    if (mmio_read16(enable) != 1) goto fail_vector;
    queue->active = true;
    transport->active_queues++;
    return true;

fail_vector:
    if (!reset_device(transport))
        panic("virtio queue rollback reset failed");
    transport->failed = true;
    if (queue->interrupt.active &&
        !pci_msix_vector_disable(&queue->interrupt))
        panic("virtio queue rollback IRQ detach failed");
fail_memory:
    if (!dma_free_coherent(&queue->ring_memory))
        panic("virtio queue rollback DMA release failed");
    memset(queue, 0, sizeof(*queue));
    return false;
}

bool virtio_pci_start(struct virtio_pci_transport *transport) {
    if (!transport || !transport->active || transport->started ||
        transport->failed || !transport->active_queues)
        return false;
    if (!pci_command_update(transport->device,
                            PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER, 0, NULL))
        return false;
    if (!status_add(transport, VIRTIO_STATUS_DRIVER_OK)) {
        transport->failed = true;
        return false;
    }
    transport->started = true;
    return true;
}

enum queue_consume_result {
    QUEUE_CONSUME_ERROR = -1,
    QUEUE_CONSUME_EMPTY = 0,
    QUEUE_CONSUME_USED = 1,
};

static bool queue_release_chain(struct virtio_pci_queue *queue, uint16_t head) {
    if (head >= queue->size || !queue->request_tokens[head]) return false;

    uint16_t descriptor = head;
    uint16_t count = 0;
    for (;;) {
        if (descriptor >= queue->size || count == queue->size) return false;
        if (count && queue->request_tokens[descriptor]) return false;
        const volatile struct virtq_descriptor *entry =
            &queue->descriptors[descriptor];
        count++;
        if (!(entry->flags & VIRTQ_DESC_F_NEXT)) break;
        descriptor = entry->next;
    }
    if ((uint32_t)queue->descriptor_free_count + count > queue->size)
        return false;

    queue->request_tokens[head] = NULL;
    descriptor = head;
    for (uint16_t i = 0; i < count; i++) {
        volatile struct virtq_descriptor *entry =
            &queue->descriptors[descriptor];
        bool has_next = entry->flags & VIRTQ_DESC_F_NEXT;
        uint16_t next = entry->next;
        entry->address = 0;
        entry->length = 0;
        entry->flags = 0;
        entry->next = queue->descriptor_free_head;
        queue->descriptor_free_head = descriptor;
        queue->descriptor_free_count++;
        if (!has_next) break;
        descriptor = next;
    }
    return true;
}

bool virtio_pci_queue_add_chain(
    struct virtio_pci_queue *queue,
    const struct virtio_pci_queue_buffer *buffers, uint16_t count, void *token) {
    if (!queue || !queue->active || !queue->transport ||
        !queue->transport->started || queue->transport->failed || !buffers ||
        !count || count > queue->size || !token ||
        queue->descriptor_free_count < count || queue->outstanding >= queue->size)
        return false;

    bool writable_seen = false;
    for (uint16_t i = 0; i < count; i++) {
        const struct virtio_pci_queue_buffer *buffer = &buffers[i];
        if (!buffer->length || (buffer->flags & ~VIRTQ_DESC_F_WRITE) ||
            buffer->device_address > UINT64_MAX - (buffer->length - 1U))
            return false;
        if (buffer->flags & VIRTQ_DESC_F_WRITE) {
            writable_seen = true;
        } else if (writable_seen) {
            return false;
        }
    }

    uint16_t head = queue->descriptor_free_head;
    uint16_t previous = UINT16_MAX;
    for (uint16_t i = 0; i < count; i++) {
        uint16_t descriptor = queue->descriptor_free_head;
        if (descriptor == UINT16_MAX || descriptor >= queue->size ||
            queue->request_tokens[descriptor])
            panic("virtio descriptor free list corruption");
        volatile struct virtq_descriptor *entry =
            &queue->descriptors[descriptor];
        queue->descriptor_free_head = entry->next;
        queue->descriptor_free_count--;

        entry->address = buffers[i].device_address;
        entry->length = buffers[i].length;
        entry->flags = buffers[i].flags;
        entry->next = 0;
        if (previous != UINT16_MAX) {
            queue->descriptors[previous].flags |= VIRTQ_DESC_F_NEXT;
            queue->descriptors[previous].next = descriptor;
        }
        previous = descriptor;
    }

    queue->request_tokens[head] = token;
    volatile uint16_t *ring = (volatile uint16_t *)(queue->available + 4U);
    ring[queue->available_index & (queue->size - 1U)] = head;
    queue->outstanding++;
    dma_wmb();
    queue->available_index++;
    *(volatile uint16_t *)(queue->available + 2U) = queue->available_index;
    queue->kick_pending = true;
    return true;
}

bool virtio_pci_queue_kick(struct virtio_pci_queue *queue) {
    if (!queue || !queue->active || !queue->transport ||
        !queue->transport->started || queue->transport->failed)
        return false;
    if (!queue->kick_pending) return true;

    /*
     * add_chain() has already published avail.idx.  One barrier and one MMIO
     * doorbell can cover any number of heads added since the previous kick.
     */
    dma_wmb();
    mmio_write16(queue->notify_register, queue->index);
    queue->kick_pending = false;
    return true;
}

bool virtio_pci_queue_submit_chain(
    struct virtio_pci_queue *queue,
    const struct virtio_pci_queue_buffer *buffers, uint16_t count, void *token) {
    return virtio_pci_queue_add_chain(queue, buffers, count, token) &&
           virtio_pci_queue_kick(queue);
}

bool virtio_pci_queue_submit(struct virtio_pci_queue *queue,
                             uint64_t device_address, uint32_t length,
                             uint16_t flags, void *token) {
    const struct virtio_pci_queue_buffer buffer = {
        .device_address = device_address,
        .length = length,
        .flags = flags,
    };
    return virtio_pci_queue_submit_chain(queue, &buffer, 1, token);
}

static enum queue_consume_result queue_consume_used(
    struct virtio_pci_queue *queue, void **token, uint32_t *used_length) {
    uint16_t device_index = *(volatile uint16_t *)(queue->used + 2U);
    /* The device publishes ring elements before used.idx.  Acquire only after
     * observing the index, before consuming an element. */
    dma_rmb();
    if (device_index == queue->last_used_index) return QUEUE_CONSUME_EMPTY;

    uint16_t ready = (uint16_t)(device_index - queue->last_used_index);
    if (!queue->outstanding || ready > queue->outstanding)
        goto malformed;

    volatile struct virtq_used_element *ring =
        (volatile struct virtq_used_element *)(queue->used + 4U);
    const volatile struct virtq_used_element *element =
        &ring[queue->last_used_index & (queue->size - 1U)];
    if (element->id >= queue->size) goto malformed;

    uint16_t head = (uint16_t)element->id;
    void *request = queue->request_tokens[head];
    if (!request) goto malformed;
    uint32_t length = element->length;

    if (!queue_release_chain(queue, head)) goto malformed;
    queue->last_used_index++;
    queue->outstanding--;
    if (token) *token = request;
    if (used_length) *used_length = length;
    return QUEUE_CONSUME_USED;

malformed:
    queue->transport->failed = true;
    return QUEUE_CONSUME_ERROR;
}

bool virtio_pci_queue_poll(struct virtio_pci_queue *queue, void **token,
                           uint32_t *used_length) {
    if (!queue || !queue->active || !queue->transport ||
        !queue->transport->started || queue->transport->failed)
        return false;
    return queue_consume_used(queue, token, used_length) == QUEUE_CONSUME_USED;
}

bool virtio_pci_queue_wait(struct virtio_pci_queue *queue, uint64_t timeout_ns,
                           void **token, uint32_t *used_length) {
    if (!queue || !queue->active || !queue->transport ||
        !queue->transport->started || queue->transport->failed ||
        !queue->outstanding || !timeout_ns)
        return false;

    enum queue_consume_result result =
        queue_consume_used(queue, token, used_length);
    if (result == QUEUE_CONSUME_USED) return true;
    if (result == QUEUE_CONSUME_ERROR) return false;

    uint64_t now = monotonic_ns();
    if (timeout_ns > UINT64_MAX - now) return false;
    uint64_t deadline = now + timeout_ns;

    for (;;) {
        if (completion_wait_timeout(&queue->completion, deadline - now) !=
            COMPLETION_OK)
            return false;

        result = queue_consume_used(queue, token, used_length);
        if (result == QUEUE_CONSUME_USED) return true;
        if (result == QUEUE_CONSUME_ERROR) return false;

        now = monotonic_ns();
        if (now >= deadline) return false;
    }
}

bool virtio_pci_reset(struct virtio_pci_transport *transport) {
    return transport && transport->active && reset_device(transport);
}

bool virtio_pci_queue_destroy(struct virtio_pci_queue *queue) {
    if (!queue || !queue->active || !queue->transport)
        return false;
    /* Even a queue that never reached DRIVER_OK may contain device-visible
     * addresses.  A successful reset is the ownership barrier before freeing
     * its interrupt context and DMA pages. */
    if (!reset_device(queue->transport)) return false;
    if (!pci_msix_vector_disable(&queue->interrupt)) return false;
    if (!dma_free_coherent(&queue->ring_memory))
        panic("virtio queue lost DMA allocation during destroy");
    queue->transport->active_queues--;
    queue->active = false;
    queue->transport = NULL;
    return true;
}

bool virtio_pci_close(struct virtio_pci_transport *transport) {
    if (!transport || !transport->active || transport->active_queues ||
        transport->started)
        return false;
    if (!reset_device(transport)) return false;
    if (transport->msix.active && !pci_msix_close(&transport->msix)) return false;
    if (!pci_config_write16(transport->device, 0x04,
                            transport->original_command))
        return false;
    bool device_config_ok = !transport->device_config.active ||
                            mmio_unmap(&transport->device_config);
    bool isr_ok = mmio_unmap(&transport->isr);
    bool notify_ok = mmio_unmap(&transport->notify);
    bool common_ok = mmio_unmap(&transport->common);
    bool claim_ok = pci_device_claim_release(&transport->claim);
    if (!device_config_ok || !isr_ok || !notify_ok || !common_ok || !claim_ok)
        panic("virtio close resource invariant failed");
    transport->active = false;
    return true;
}
