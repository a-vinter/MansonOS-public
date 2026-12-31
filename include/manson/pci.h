#ifndef MANSON_PCI_H
#define MANSON_PCI_H

#include <manson/types.h>
#include <manson/selftest.h>

#define PCI_COMMAND_IO         BIT(0)
#define PCI_COMMAND_MEMORY     BIT(1)
#define PCI_COMMAND_BUS_MASTER BIT(2)

enum pci_bar_kind {
    PCI_BAR_NONE,
    PCI_BAR_IO,
    PCI_BAR_MMIO32,
    PCI_BAR_MMIO64,
    PCI_BAR_UPPER_HALF,
    PCI_BAR_INVALID,
};

struct pci_bar {
    uint64_t base;
    /* Zero means not probed. Sizing changes live config state and belongs to
     * the later explicit device-claim path, not read-only enumeration. */
    uint64_t size;
    uint32_t raw;
    enum pci_bar_kind kind;
    bool prefetchable;
};

struct pci_device {
    uint16_t segment;
    uint8_t bus, device, function, header_type;
    uint16_t vendor, device_id;
    uint8_t class_code, subclass, prog_if, irq_line;
    struct pci_bar bars[6];
};

/* Exclusive control-plane ownership of a function.  This keeps BAR sizing and
 * command/MSI-X programming from racing another driver on the same device.
 * Copying the handle does not create another owner: release validates the
 * discovery slot and generation. */
struct pci_device_claim {
    const struct pci_device *device;
    uint32_t generation;
    bool active;
};

struct pci_capability {
    uint8_t id;
    uint8_t offset;
};

struct pci_cap_iterator {
    uint64_t visited[4];
    uint8_t next;
    uint8_t remaining;
};

enum pci_cap_result {
    PCI_CAP_END,
    PCI_CAP_FOUND,
    PCI_CAP_INVALID,
};

bool pci_enumerate(void);
void pci_print_devices(void);
size_t pci_device_count(void);
const struct pci_device *pci_device_at(size_t index);
size_t pci_virtio_count(void);
bool pci_platform_selftest(void);
enum selftest_result pci_driver_substrate_selftest(void);
const char *pci_config_backend_name(void);
size_t pci_config_segment_count(void);
bool pci_config_read8(const struct pci_device *device, uint16_t offset,
                      uint8_t *value);
bool pci_config_read16(const struct pci_device *device, uint16_t offset,
                       uint16_t *value);
bool pci_config_read32(const struct pci_device *device, uint16_t offset,
                       uint32_t *value);
bool pci_config_write8(const struct pci_device *device, uint16_t offset,
                       uint8_t value);
bool pci_config_write16(const struct pci_device *device, uint16_t offset,
                        uint16_t value);
bool pci_config_write32(const struct pci_device *device, uint16_t offset,
                        uint32_t value);
bool pci_command_update(const struct pci_device *device, uint16_t set_bits,
                        uint16_t clear_bits, uint16_t *new_value);
bool pci_device_claim_acquire(const struct pci_device *device,
                              struct pci_device_claim *claim);
bool pci_device_claim_release(struct pci_device_claim *claim);
bool pci_device_claim_pin(struct pci_device_claim *claim);
bool pci_device_claim_unpin(struct pci_device_claim *claim);
bool pci_bar_probe(struct pci_device_claim *claim, uint8_t index,
                   struct pci_bar *resource);
bool pci_capabilities_begin(const struct pci_device *device,
                            struct pci_cap_iterator *iterator);
enum pci_cap_result pci_capability_next(const struct pci_device *device,
                                        struct pci_cap_iterator *iterator,
                                        struct pci_capability *capability);

#endif
