#ifndef MANSON_MSI_H
#define MANSON_MSI_H

#include <manson/types.h>
#include <manson/pci.h>
#include <manson/interrupt.h>

struct pci_msi {
    struct pci_device_claim *claim;
    uint16_t original_control;
    uint16_t original_data;
    uint32_t original_address_low;
    uint32_t original_address_high;
    uint32_t original_mask_bits;
    uint8_t capability_offset;
    uint8_t data_offset;
    uint8_t mask_offset;
    uint32_t generation;
    bool is_64bit;
    bool mask_capable;
    bool vector_active;
    bool active;
};

struct pci_msi_vector {
    struct pci_msi *owner;
    struct irq_registration irq;
    uint32_t owner_generation;
    uint32_t target_cpu;
    bool active;
};

bool pci_msi_open(struct pci_device_claim *claim, struct pci_msi *msi);

/*
 * The caller must own and quiesce the device interrupt source before enabling
 * MSI. This layer owns MSI capability programming and the dynamic IRQ vector,
 * not device-specific interrupt-enable registers.
 */
bool pci_msi_vector_enable(struct pci_msi *msi, uint32_t target_cpu,
                           irq_handler_t handler, void *context,
                           struct pci_msi_vector *vector);

/*
 * For devices without per-vector masking, the caller must quiesce the
 * device-specific interrupt source before disable. irq_unregister() is
 * synchronous once the hardware source can no longer generate new messages.
 */
bool pci_msi_vector_disable(struct pci_msi_vector *vector);

bool pci_msi_close(struct pci_msi *msi);
bool pci_msi_selftest(void);

#endif
