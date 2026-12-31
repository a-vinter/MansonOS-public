#ifndef MANSON_VIRTIO_PCI_H
#define MANSON_VIRTIO_PCI_H

#include <manson/types.h>
#include <manson/pci.h>
#include <manson/mmio.h>
#include <manson/msix.h>
#include <manson/dma.h>
#include <manson/completion.h>

#define VIRTIO_F_VERSION_1 32U
#define VIRTQ_DESC_F_NEXT  1U
#define VIRTQ_DESC_F_WRITE 2U

struct virtq_descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
};

struct virtq_used_element {
    uint32_t id;
    uint32_t length;
};

struct virtio_pci_queue_buffer {
    uint64_t device_address;
    uint32_t length;
    uint16_t flags;
};

struct virtio_pci_transport {
    const struct pci_device *device;
    struct pci_device_claim claim;
    struct mmio_region common;
    struct mmio_region notify;
    struct mmio_region isr;
    struct mmio_region device_config;
    struct pci_msix msix;
    uint64_t device_features;
    uint64_t negotiated_features;
    uint16_t original_command;
    uint16_t active_queues;
    uint32_t notify_multiplier;
    bool active;
    bool started;
    bool failed;
};

struct virtio_pci_queue {
    struct virtio_pci_transport *transport;
    struct dma_allocation ring_memory;
    volatile struct virtq_descriptor *descriptors;
    volatile uint8_t *available;
    volatile uint8_t *used;
    void **request_tokens;
    volatile void *notify_register;
    struct pci_msix_vector interrupt;
    struct completion completion;
    uint16_t index;
    uint16_t size;
    uint16_t available_index;
    uint16_t last_used_index;
    uint16_t descriptor_free_head;
    uint16_t descriptor_free_count;
    uint16_t outstanding;
    bool kick_pending;
    bool active;
};

/*
 * Submission and used-ring consumption are deliberately single-owner and
 * lockless. The IRQ path only signals completion; drivers needing concurrent
 * producers must serialize above the queue or use separate queues.
 *
 * Queue memory and handler context remain owned by the caller until the device
 * has acknowledged reset and queue_destroy has synchronized MSI-X teardown.
 */

/*
 * Feature masks contain VirtIO feature bits 0..63 for the selected device.
 * required_features must all be offered; optional_features are accepted only
 * when offered. The modern PCI transport always requires VERSION_1 itself.
 */
bool virtio_pci_open(const struct pci_device *device, uint16_t device_type,
                     struct virtio_pci_transport *transport);
bool virtio_pci_open_features(
    const struct pci_device *device, uint16_t device_type,
    uint64_t required_features, uint64_t optional_features,
    struct virtio_pci_transport *transport);
bool virtio_pci_feature_negotiated(const struct virtio_pci_transport *transport,
                                   uint32_t feature);
bool virtio_pci_device_config_read(struct virtio_pci_transport *transport,
                                   size_t offset, void *buffer,
                                   size_t length);
bool virtio_pci_queue_create(struct virtio_pci_transport *transport,
                             uint16_t queue_index, uint16_t maximum_size,
                             uint16_t msix_entry,
                             struct virtio_pci_queue *queue);
bool virtio_pci_start(struct virtio_pci_transport *transport);
bool virtio_pci_queue_add_chain(
    struct virtio_pci_queue *queue,
    const struct virtio_pci_queue_buffer *buffers, uint16_t count, void *token);
bool virtio_pci_queue_kick(struct virtio_pci_queue *queue);
bool virtio_pci_queue_submit_chain(
    struct virtio_pci_queue *queue,
    const struct virtio_pci_queue_buffer *buffers, uint16_t count, void *token);
bool virtio_pci_queue_submit(struct virtio_pci_queue *queue,
                             uint64_t device_address, uint32_t length,
                             uint16_t flags, void *token);
bool virtio_pci_queue_poll(struct virtio_pci_queue *queue, void **token,
                           uint32_t *used_length);
bool virtio_pci_queue_wait(struct virtio_pci_queue *queue, uint64_t timeout_ns,
                           void **token, uint32_t *used_length);
bool virtio_pci_reset(struct virtio_pci_transport *transport);
bool virtio_pci_queue_destroy(struct virtio_pci_queue *queue);
bool virtio_pci_close(struct virtio_pci_transport *transport);

#endif
