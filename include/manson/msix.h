#ifndef MANSON_MSIX_H
#define MANSON_MSIX_H

#include <manson/types.h>
#include <manson/pci.h>
#include <manson/mmio.h>
#include <manson/interrupt.h>
#include <manson/spinlock.h>

#define PCI_MSIX_MAX_VECTORS 2048U

struct pci_msix {
    struct pci_device_claim *claim;
    struct mmio_region table;
    spinlock_t lock;
    uint64_t active_entries[PCI_MSIX_MAX_VECTORS / 64U];
    uint16_t original_command;
    uint16_t original_control;
    uint16_t entry_count;
    uint16_t active_count;
    uint8_t capability_offset;
    uint32_t generation;
    bool active;
};

struct pci_msix_vector {
    struct pci_msix *owner;
    struct irq_registration irq;
    uint32_t owner_generation;
    uint16_t entry;
    bool active;
};

bool pci_msix_open(struct pci_device_claim *claim, struct pci_msix *msix);
bool pci_msix_vector_enable(struct pci_msix *msix, uint16_t entry,
                            uint32_t target_cpu, irq_handler_t handler,
                            void *context, struct pci_msix_vector *vector);
bool pci_msix_vector_disable(struct pci_msix_vector *vector);
bool pci_msix_close(struct pci_msix *msix);
enum selftest_result pci_msix_selftest(void);

#endif
