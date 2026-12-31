#include <manson/pci.h>
#include <manson/config.h>
#include <manson/io.h>
#include <manson/print.h>
#include <manson/log.h>
#include <manson/acpi.h>
#include <manson/vmm.h>
#include <manson/spinlock.h>

#define PCI_ECAM_WINDOW 0xfffffffffff00000ULL
#define PCI_ECAM_BUS_BYTES (1ULL << 20)
#define PCI_MAX_ECAM_SEGMENTS 16U
#define ACPI_MCFG_SIGNATURE "MCFG"

struct acpi_mcfg {
    struct acpi_sdt_header header;
    uint64_t reserved;
    uint8_t allocations[];
} PACKED;

struct acpi_mcfg_allocation {
    uint64_t base_address;
    uint16_t segment_group;
    uint8_t start_bus;
    uint8_t end_bus;
    uint32_t reserved;
} PACKED;

struct pci_ecam_segment {
    uint64_t base;
    uint16_t segment;
    uint8_t start_bus;
    uint8_t end_bus;
};

enum pci_config_backend {
    PCI_CONFIG_NONE,
    PCI_CONFIG_LEGACY,
    PCI_CONFIG_ECAM,
};

enum mcfg_discovery_result {
    MCFG_DISCOVERY_NONE,
    MCFG_DISCOVERY_OK,
    MCFG_DISCOVERY_BAD,
};

static struct pci_device devices[MANSON_MAX_PCI_DEVICES];
static size_t device_count;
static bool device_claimed[MANSON_MAX_PCI_DEVICES];
static uint32_t device_claim_generation[MANSON_MAX_PCI_DEVICES];
static uint32_t device_claim_pins[MANSON_MAX_PCI_DEVICES];
static struct pci_ecam_segment ecam_segments[PCI_MAX_ECAM_SEGMENTS];
static size_t ecam_segment_count;
static enum pci_config_backend config_backend;
/* Serializes the CF8/CFC address-data pair and the single ECAM map window. */
static spinlock_t config_lock = SPINLOCK_INIT;

static uint64_t config_lock_irqsave(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (!spin_trylock(&config_lock)) {
        /*
         * ECAM access can unmap a temporary kernel VA while config_lock is held.
         * That unmap may synchronously shoot down a TLB entry on this CPU.
         * Service pending shootdowns explicitly while spinning with IF clear,
         * otherwise two CPUs can deadlock on config_lock vs. TLB acknowledgement.
         */
        vmm_tlb_shootdown_interrupt();
        cpu_pause();
    }
    return flags;
}

static void config_unlock_irqrestore(uint64_t flags) {
    spin_unlock(&config_lock);
    if (flags & BIT(9)) irq_enable();
}

static uint32_t legacy_address(uint8_t bus, uint8_t dev, uint8_t fn,
                               uint8_t off) {
    return BIT(31) | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
           ((uint32_t)fn << 8) | (off & 0xfc);
}

static uint32_t legacy_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    outl(0xcf8, legacy_address(bus, dev, fn, off));
    return inl(0xcfc);
}

static uint16_t legacy_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return (uint16_t)(legacy_read32(bus, dev, fn, off) >> ((off & 2) * 8));
}

static uint8_t legacy_read8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return (uint8_t)(legacy_read32(bus, dev, fn, off) >> ((off & 3) * 8));
}

static void legacy_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off,
                           uint32_t value) {
    outl(0xcf8, legacy_address(bus, dev, fn, off));
    outl(0xcfc, value);
}

static void legacy_write16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off,
                           uint16_t value) {
    outl(0xcf8, legacy_address(bus, dev, fn, off));
    outw((uint16_t)(0xcfc + (off & 2)), value);
}

static void legacy_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off,
                          uint8_t value) {
    outl(0xcf8, legacy_address(bus, dev, fn, off));
    outb((uint16_t)(0xcfc + (off & 3)), value);
}

static void decode_bars(struct pci_device *device, const uint32_t raw[6],
                        unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        struct pci_bar *bar = &device->bars[i];
        bar->raw = raw[i];
        if (!raw[i]) continue;
        if (raw[i] == UINT32_MAX) {
            bar->kind = PCI_BAR_INVALID;
            continue;
        }
        if (raw[i] & 1U) {
            bar->kind = PCI_BAR_IO;
            bar->base = raw[i] & ~3U;
            continue;
        }

        uint32_t memory_type = (raw[i] >> 1) & 3U;
        bar->prefetchable = (raw[i] & BIT(3)) != 0;
        if (memory_type == 0) {
            bar->kind = PCI_BAR_MMIO32;
            bar->base = raw[i] & ~0xfU;
        } else if (memory_type == 2 && i + 1 < count) {
            bar->kind = PCI_BAR_MMIO64;
            bar->base = ((uint64_t)raw[i + 1] << 32) | (raw[i] & ~0xfU);
            device->bars[i + 1] = (struct pci_bar) {
                .raw = raw[i + 1],
                .kind = PCI_BAR_UPPER_HALF,
            };
            i++;
        } else {
            bar->kind = PCI_BAR_INVALID;
        }
    }
}

static unsigned bar_slot_count(uint8_t header_type) {
    switch (header_type & 0x7f) {
        case 0: return 6;
        case 1: return 2;
        case 2: return 1;
        default: return 0;
    }
}

static bool record_legacy(uint8_t bus, uint8_t dev, uint8_t fn) {
    if (device_count == MANSON_MAX_PCI_DEVICES) return false;
    struct pci_device *p = &devices[device_count++];
    *p = (struct pci_device) {
        .segment = 0, .bus = bus, .device = dev, .function = fn,
        .vendor = legacy_read16(bus, dev, fn, 0x00),
        .device_id = legacy_read16(bus, dev, fn, 0x02),
        .prog_if = legacy_read8(bus, dev, fn, 0x09),
        .subclass = legacy_read8(bus, dev, fn, 0x0a),
        .class_code = legacy_read8(bus, dev, fn, 0x0b),
        .header_type = legacy_read8(bus, dev, fn, 0x0e),
        .irq_line = legacy_read8(bus, dev, fn, 0x3c),
    };
    unsigned bars = bar_slot_count(p->header_type);
    uint32_t raw[6] = {0};
    for (unsigned i = 0; i < bars; i++)
        raw[i] = legacy_read32(bus, dev, fn, (uint8_t)(0x10 + i * 4));
    decode_bars(p, raw, bars);
    return true;
}

static uint32_t ecam_read32(const volatile uint8_t *cfg, uint16_t off) {
    return *(const volatile uint32_t *)(cfg + (off & 0xffcU));
}

static uint16_t ecam_read16(const volatile uint8_t *cfg, uint16_t off) {
    return *(const volatile uint16_t *)(cfg + off);
}

static uint8_t ecam_read8(const volatile uint8_t *cfg, uint16_t off) {
    return *(const volatile uint8_t *)(cfg + off);
}

static void ecam_write32(volatile uint8_t *cfg, uint16_t off, uint32_t value) {
    *(volatile uint32_t *)(cfg + (off & 0xffcU)) = value;
}

static void ecam_write16(volatile uint8_t *cfg, uint16_t off, uint16_t value) {
    *(volatile uint16_t *)(cfg + off) = value;
}

static void ecam_write8(volatile uint8_t *cfg, uint16_t off, uint8_t value) {
    *(volatile uint8_t *)(cfg + off) = value;
}

static bool record_ecam(const struct pci_ecam_segment *segment,
                        uint8_t bus, uint8_t dev, uint8_t fn,
                        const volatile uint8_t *cfg) {
    if (device_count == MANSON_MAX_PCI_DEVICES) return false;
    struct pci_device *p = &devices[device_count++];
    *p = (struct pci_device) {
        .segment = segment->segment, .bus = bus, .device = dev, .function = fn,
        .vendor = ecam_read16(cfg, 0x00),
        .device_id = ecam_read16(cfg, 0x02),
        .prog_if = ecam_read8(cfg, 0x09),
        .subclass = ecam_read8(cfg, 0x0a),
        .class_code = ecam_read8(cfg, 0x0b),
        .header_type = ecam_read8(cfg, 0x0e),
        .irq_line = ecam_read8(cfg, 0x3c),
    };
    unsigned bars = bar_slot_count(p->header_type);
    uint32_t raw[6] = {0};
    for (unsigned i = 0; i < bars; i++)
        raw[i] = ecam_read32(cfg, (uint16_t)(0x10 + i * 4));
    decode_bars(p, raw, bars);
    return true;
}

static bool ecam_function_phys(const struct pci_ecam_segment *segment,
                               uint8_t bus, uint8_t dev, uint8_t fn,
                               uint64_t *phys) {
    if (!segment || !phys || bus < segment->start_bus || bus > segment->end_bus ||
        dev >= 32 || fn >= 8)
        return false;
    uint64_t bus_offset = (uint64_t)(bus - segment->start_bus) << 20;
    uint64_t function_offset = ((uint64_t)dev << 15) | ((uint64_t)fn << 12);
    if (segment->base > UINT64_MAX - bus_offset - function_offset) return false;
    *phys = segment->base + bus_offset + function_offset;
    return true;
}

static const struct pci_ecam_segment *ecam_segment_for_device(
        const struct pci_device *device) {
    if (!device) return NULL;
    for (size_t i = 0; i < ecam_segment_count; i++) {
        const struct pci_ecam_segment *segment = &ecam_segments[i];
        if (segment->segment == device->segment &&
            device->bus >= segment->start_bus &&
            device->bus <= segment->end_bus)
            return segment;
    }
    return NULL;
}

static bool ecam_map_device_locked(const struct pci_device *device,
                                   volatile uint8_t **cfg) {
    const struct pci_ecam_segment *segment = ecam_segment_for_device(device);
    uint64_t phys, existing;
    if (!cfg || !segment ||
        !ecam_function_phys(segment, device->bus, device->device,
                            device->function, &phys) ||
        vmm_translate(PCI_ECAM_WINDOW, &existing, NULL))
        return false;
    if (!vmm_map4k(PCI_ECAM_WINDOW, phys, VMM_WRITE | VMM_PCD | VMM_NX))
        return false;
    *cfg = (volatile uint8_t *)PCI_ECAM_WINDOW;
    return true;
}

static bool device_address_valid(const struct pci_device *device) {
    if (!device || device->device >= 32 || device->function >= 8) return false;
    if (config_backend == PCI_CONFIG_LEGACY) return device->segment == 0;
    return config_backend == PCI_CONFIG_ECAM && ecam_segment_for_device(device);
}

static bool config_offset_valid(uint16_t offset, uint16_t width) {
    uint16_t limit = config_backend == PCI_CONFIG_ECAM ? 4096U : 256U;
    return width && !(offset & (width - 1U)) && offset <= limit - width;
}

static bool config_read8_locked(const struct pci_device *device, uint16_t offset,
                                uint8_t *value) {
    if (config_backend == PCI_CONFIG_LEGACY) {
        *value = legacy_read8(device->bus, device->device, device->function,
                              (uint8_t)offset);
        return true;
    }
    volatile uint8_t *cfg;
    if (!ecam_map_device_locked(device, &cfg)) return false;
    *value = ecam_read8(cfg, offset);
    return vmm_unmap(PCI_ECAM_WINDOW);
}

static bool config_read16_locked(const struct pci_device *device, uint16_t offset,
                                 uint16_t *value) {
    if (config_backend == PCI_CONFIG_LEGACY) {
        *value = legacy_read16(device->bus, device->device, device->function,
                               (uint8_t)offset);
        return true;
    }
    volatile uint8_t *cfg;
    if (!ecam_map_device_locked(device, &cfg)) return false;
    *value = ecam_read16(cfg, offset);
    return vmm_unmap(PCI_ECAM_WINDOW);
}

static bool config_read32_locked(const struct pci_device *device, uint16_t offset,
                                 uint32_t *value) {
    if (config_backend == PCI_CONFIG_LEGACY) {
        *value = legacy_read32(device->bus, device->device, device->function,
                               (uint8_t)offset);
        return true;
    }
    volatile uint8_t *cfg;
    if (!ecam_map_device_locked(device, &cfg)) return false;
    *value = ecam_read32(cfg, offset);
    return vmm_unmap(PCI_ECAM_WINDOW);
}

static bool config_write8_locked(const struct pci_device *device, uint16_t offset,
                                 uint8_t value) {
    if (config_backend == PCI_CONFIG_LEGACY) {
        legacy_write8(device->bus, device->device, device->function,
                      (uint8_t)offset, value);
        return true;
    }
    volatile uint8_t *cfg;
    if (!ecam_map_device_locked(device, &cfg)) return false;
    ecam_write8(cfg, offset, value);
    return vmm_unmap(PCI_ECAM_WINDOW);
}

static bool config_write16_locked(const struct pci_device *device, uint16_t offset,
                                  uint16_t value) {
    if (config_backend == PCI_CONFIG_LEGACY) {
        legacy_write16(device->bus, device->device, device->function,
                       (uint8_t)offset, value);
        return true;
    }
    volatile uint8_t *cfg;
    if (!ecam_map_device_locked(device, &cfg)) return false;
    ecam_write16(cfg, offset, value);
    return vmm_unmap(PCI_ECAM_WINDOW);
}

static bool config_write32_locked(const struct pci_device *device, uint16_t offset,
                                  uint32_t value) {
    if (config_backend == PCI_CONFIG_LEGACY) {
        legacy_write32(device->bus, device->device, device->function,
                       (uint8_t)offset, value);
        return true;
    }
    volatile uint8_t *cfg;
    if (!ecam_map_device_locked(device, &cfg)) return false;
    ecam_write32(cfg, offset, value);
    return vmm_unmap(PCI_ECAM_WINDOW);
}

bool pci_config_read8(const struct pci_device *device, uint16_t offset,
                      uint8_t *value) {
    if (!value || !device_address_valid(device) ||
        !config_offset_valid(offset, sizeof(*value)))
        return false;
    uint64_t flags = config_lock_irqsave();
    bool ok = config_read8_locked(device, offset, value);
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_config_read16(const struct pci_device *device, uint16_t offset,
                       uint16_t *value) {
    if (!value || !device_address_valid(device) ||
        !config_offset_valid(offset, sizeof(*value)))
        return false;
    uint64_t flags = config_lock_irqsave();
    bool ok = config_read16_locked(device, offset, value);
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_config_read32(const struct pci_device *device, uint16_t offset,
                       uint32_t *value) {
    if (!value || !device_address_valid(device) ||
        !config_offset_valid(offset, sizeof(*value)))
        return false;
    uint64_t flags = config_lock_irqsave();
    bool ok = config_read32_locked(device, offset, value);
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_config_write8(const struct pci_device *device, uint16_t offset,
                       uint8_t value) {
    if (!device_address_valid(device) || !config_offset_valid(offset, sizeof(value)))
        return false;
    uint64_t flags = config_lock_irqsave();
    bool ok = config_write8_locked(device, offset, value);
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_config_write16(const struct pci_device *device, uint16_t offset,
                        uint16_t value) {
    if (!device_address_valid(device) || !config_offset_valid(offset, sizeof(value)))
        return false;
    uint64_t flags = config_lock_irqsave();
    bool ok = config_write16_locked(device, offset, value);
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_config_write32(const struct pci_device *device, uint16_t offset,
                        uint32_t value) {
    if (!device_address_valid(device) || !config_offset_valid(offset, sizeof(value)))
        return false;
    uint64_t flags = config_lock_irqsave();
    bool ok = config_write32_locked(device, offset, value);
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_command_update(const struct pci_device *device, uint16_t set_bits,
                        uint16_t clear_bits, uint16_t *new_value) {
    if ((set_bits & clear_bits) || !device_address_valid(device)) return false;
    uint64_t flags = config_lock_irqsave();
    uint16_t old_value = 0, readback = 0;
    bool ok = config_read16_locked(device, 0x04, &old_value);
    uint16_t desired = (uint16_t)((old_value | set_bits) & (uint16_t)~clear_bits);
    if (ok) ok = config_write16_locked(device, 0x04, desired);
    if (ok) ok = config_read16_locked(device, 0x04, &readback) && readback == desired;
    config_unlock_irqrestore(flags);
    if (ok && new_value) *new_value = readback;
    return ok;
}

static bool device_slot(const struct pci_device *device, size_t *slot) {
    if (!device || !slot) return false;
    for (size_t i = 0; i < device_count; i++) {
        if (device == &devices[i]) {
            *slot = i;
            return true;
        }
    }
    return false;
}

static bool device_claim_valid_locked(const struct pci_device_claim *claim,
                                      size_t *slot) {
    return claim && claim->active &&
           device_slot(claim->device, slot) && device_claimed[*slot] &&
           device_claim_generation[*slot] == claim->generation;
}

bool pci_device_claim_acquire(const struct pci_device *device,
                              struct pci_device_claim *claim) {
    if (!claim || claim->active) return false;
    uint64_t flags = config_lock_irqsave();
    size_t slot;
    bool ok = device_slot(device, &slot) && !device_claimed[slot];
    if (ok) {
        uint32_t generation = ++device_claim_generation[slot];
        if (!generation) generation = ++device_claim_generation[slot];
        device_claimed[slot] = true;
        *claim = (struct pci_device_claim) {
            .device = device,
            .generation = generation,
            .active = true,
        };
    }
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_device_claim_release(struct pci_device_claim *claim) {
    if (!claim || !claim->active) return false;
    uint64_t flags = config_lock_irqsave();
    size_t slot;
    bool ok = device_claim_valid_locked(claim, &slot) &&
              device_claim_pins[slot] == 0;
    if (ok) {
        device_claimed[slot] = false;
        claim->active = false;
        claim->device = NULL;
    }
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_device_claim_pin(struct pci_device_claim *claim) {
    uint64_t flags = config_lock_irqsave();
    size_t slot;
    bool ok = device_claim_valid_locked(claim, &slot) &&
              device_claim_pins[slot] != UINT32_MAX;
    if (ok) device_claim_pins[slot]++;
    config_unlock_irqrestore(flags);
    return ok;
}

bool pci_device_claim_unpin(struct pci_device_claim *claim) {
    uint64_t flags = config_lock_irqsave();
    size_t slot;
    bool ok = device_claim_valid_locked(claim, &slot) &&
              device_claim_pins[slot] != 0;
    if (ok) device_claim_pins[slot]--;
    config_unlock_irqrestore(flags);
    return ok;
}

static bool bar_size_from_mask(enum pci_bar_kind kind, uint32_t low,
                               uint32_t high, uint64_t *size) {
    uint64_t value;
    if (kind == PCI_BAR_IO) {
        uint32_t mask = low & ~3U;
        value = (uint32_t)(~mask + 1U);
    } else if (kind == PCI_BAR_MMIO32) {
        uint32_t mask = low & ~0xfU;
        value = (uint32_t)(~mask + 1U);
    } else if (kind == PCI_BAR_MMIO64) {
        uint64_t mask = ((uint64_t)high << 32) | (low & ~0xfU);
        value = ~mask + 1U;
    } else {
        return false;
    }
    if (!value || (value & (value - 1U))) return false;
    *size = value;
    return true;
}

bool pci_bar_probe(struct pci_device_claim *claim, uint8_t index,
                   struct pci_bar *resource) {
    if (!resource) return false;
    uint64_t flags = config_lock_irqsave();
    size_t slot;
    if (!device_claim_valid_locked(claim, &slot)) {
        config_unlock_irqrestore(flags);
        return false;
    }

    struct pci_device *device = &devices[slot];
    unsigned count = bar_slot_count(device->header_type);
    if (index >= count || device->bars[index].kind == PCI_BAR_NONE ||
        device->bars[index].kind == PCI_BAR_UPPER_HALF ||
        device->bars[index].kind == PCI_BAR_INVALID) {
        config_unlock_irqrestore(flags);
        return false;
    }

    struct pci_bar bar = device->bars[index];
    bool is_64 = bar.kind == PCI_BAR_MMIO64;
    if (is_64 && index + 1U >= count) {
        config_unlock_irqrestore(flags);
        return false;
    }
    uint16_t offset = (uint16_t)(0x10U + index * 4U);
    uint16_t command = 0, disabled = 0, command_readback = 0;
    uint32_t original_low = 0, original_high = 0;
    uint32_t mask_low = 0, mask_high = 0;
    bool have_originals = config_read16_locked(device, 0x04, &command) &&
                          config_read32_locked(device, offset, &original_low) &&
                          (!is_64 || config_read32_locked(device, offset + 4U,
                                                          &original_high));
    bool kind_matches = (bar.kind == PCI_BAR_IO && (original_low & 1U)) ||
                        (bar.kind == PCI_BAR_MMIO32 && !(original_low & 1U) &&
                         ((original_low >> 1) & 3U) == 0) ||
                        (bar.kind == PCI_BAR_MMIO64 && !(original_low & 1U) &&
                         ((original_low >> 1) & 3U) == 2);
    have_originals = have_originals && kind_matches;
    disabled = (uint16_t)(command & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY |
                                      PCI_COMMAND_BUS_MASTER));
    bool attempted_disable = have_originals;
    bool prepared = have_originals &&
                    config_write16_locked(device, 0x04, disabled) &&
                    config_read16_locked(device, 0x04, &command_readback) &&
                    command_readback == disabled;

    bool measured = false;
    if (prepared) {
        measured = config_write32_locked(device, offset, UINT32_MAX) &&
                   (!is_64 || config_write32_locked(device, offset + 4U,
                                                    UINT32_MAX)) &&
                   config_read32_locked(device, offset, &mask_low) &&
                   (!is_64 || config_read32_locked(device, offset + 4U,
                                                   &mask_high));
    }

    /* Once decode has been disabled, every exit attempts the full restore.
     * Do not short-circuit these writes: a failed BAR restore must not skip
     * reenabling the original command state. */
    bool restore_low = true, restore_high = true, restore_command = true;
    bool readback_low = true, readback_high = true, readback_command = true;
    if (attempted_disable) {
        restore_low = config_write32_locked(device, offset, original_low);
        if (is_64)
            restore_high = config_write32_locked(device, offset + 4U,
                                                 original_high);
        restore_command = config_write16_locked(device, 0x04, command);
        uint32_t value32;
        uint16_t value16;
        readback_low = config_read32_locked(device, offset, &value32) &&
                       value32 == original_low;
        if (is_64)
            readback_high = config_read32_locked(device, offset + 4U,
                                                 &value32) &&
                            value32 == original_high;
        readback_command = config_read16_locked(device, 0x04, &value16) &&
                           value16 == command;
    }

    bool restored = restore_low && restore_high && restore_command &&
                    readback_low && readback_high && readback_command;
    uint64_t size = 0;
    if (bar.kind == PCI_BAR_IO)
        bar.base = original_low & ~3U;
    else
        bar.base = ((is_64 ? (uint64_t)original_high << 32 : 0) |
                    (original_low & ~0xfU));
    bool ok = prepared && measured && restored &&
              bar_size_from_mask(bar.kind, mask_low, mask_high, &size) &&
              !(bar.base & (size - 1U)) &&
              bar.base <= UINT64_MAX - (size - 1U);
    if (ok) {
        bar.raw = original_low;
        bar.size = size;
        device->bars[index] = bar;
        if (is_64) device->bars[index + 1U].raw = original_high;
        *resource = bar;
    }
    config_unlock_irqrestore(flags);
    return ok;
}

static bool capability_offset_valid(uint8_t offset) {
    return !offset || (offset >= 0x40 && !(offset & 3U));
}

bool pci_capabilities_begin(const struct pci_device *device,
                            struct pci_cap_iterator *iterator) {
    if (!iterator) return false;
    *iterator = (struct pci_cap_iterator) { .remaining = 48 };
    uint16_t status;
    if (!pci_config_read16(device, 0x06, &status)) return false;
    if (!(status & BIT(4))) return true;

    uint8_t header = device->header_type & 0x7f;
    uint16_t pointer_offset;
    if (header == 0 || header == 1) pointer_offset = 0x34;
    else if (header == 2) pointer_offset = 0x14;
    else return false;
    if (!pci_config_read8(device, pointer_offset, &iterator->next) ||
        !capability_offset_valid(iterator->next))
        return false;
    return true;
}

enum pci_cap_result pci_capability_next(const struct pci_device *device,
                                        struct pci_cap_iterator *iterator,
                                        struct pci_capability *capability) {
    if (!device || !iterator || !capability) return PCI_CAP_INVALID;
    if (!iterator->next) return PCI_CAP_END;
    if (!iterator->remaining || !capability_offset_valid(iterator->next))
        return PCI_CAP_INVALID;

    uint8_t offset = iterator->next;
    uint64_t bit = BIT(offset & 63U);
    uint64_t *word = &iterator->visited[offset >> 6];
    if (*word & bit) return PCI_CAP_INVALID;
    *word |= bit;
    iterator->remaining--;

    uint16_t header;
    if (!pci_config_read16(device, offset, &header)) return PCI_CAP_INVALID;
    uint8_t next = (uint8_t)(header >> 8);
    if (!capability_offset_valid(next)) return PCI_CAP_INVALID;
    capability->id = (uint8_t)header;
    capability->offset = offset;
    iterator->next = next;
    return PCI_CAP_FOUND;
}

static bool ecam_probe_function(const struct pci_ecam_segment *segment,
                                uint8_t bus, uint8_t dev, uint8_t fn,
                                bool *present, uint8_t *header_type) {
    uint64_t phys;
    if (!present || !header_type ||
        !ecam_function_phys(segment, bus, dev, fn, &phys))
        return false;

    uint64_t existing;
    if (vmm_translate(PCI_ECAM_WINDOW, &existing, NULL)) return false;
    if (!vmm_map4k(PCI_ECAM_WINDOW, phys, VMM_PCD | VMM_NX)) return false;

    const volatile uint8_t *cfg = (const volatile uint8_t *)PCI_ECAM_WINDOW;
    uint16_t vendor = ecam_read16(cfg, 0x00);
    *present = vendor != 0xffff;
    *header_type = *present ? ecam_read8(cfg, 0x0e) : 0;
    bool recorded = !*present || record_ecam(segment, bus, dev, fn, cfg);

    return vmm_unmap(PCI_ECAM_WINDOW) && recorded;
}

static enum mcfg_discovery_result discover_mcfg(void) {
    const struct acpi_sdt_header *header;
    enum acpi_table_result result = acpi_find_table(ACPI_MCFG_SIGNATURE, &header);
    if (result == ACPI_TABLE_ABSENT || result == ACPI_TABLE_NOT_FOUND)
        return MCFG_DISCOVERY_NONE;
    if (result != ACPI_TABLE_FOUND || header->length < sizeof(struct acpi_mcfg))
        return MCFG_DISCOVERY_BAD;

    const struct acpi_mcfg *mcfg = (const struct acpi_mcfg *)header;
    if (mcfg->reserved != 0) return MCFG_DISCOVERY_BAD;
    size_t payload = header->length - sizeof(*mcfg);
    if (!payload || payload % sizeof(struct acpi_mcfg_allocation))
        return MCFG_DISCOVERY_BAD;
    size_t count = payload / sizeof(struct acpi_mcfg_allocation);
    if (count > ARRAY_LEN(ecam_segments)) return MCFG_DISCOVERY_BAD;

    ecam_segment_count = 0;
    for (size_t i = 0; i < count; i++) {
        const struct acpi_mcfg_allocation *entry =
            (const void *)(mcfg->allocations + i * sizeof(*entry));
        if (!entry->base_address || (entry->base_address & (PCI_ECAM_BUS_BYTES - 1)) ||
            entry->reserved != 0 || entry->start_bus > entry->end_bus)
            return MCFG_DISCOVERY_BAD;

        uint64_t buses = (uint64_t)entry->end_bus - entry->start_bus + 1;
        uint64_t span = buses << 20;
        if (entry->base_address > UINT64_MAX - span) return MCFG_DISCOVERY_BAD;

        for (size_t j = 0; j < ecam_segment_count; j++) {
            const struct pci_ecam_segment *old = &ecam_segments[j];
            if (old->segment != entry->segment_group) continue;
            if (!(entry->end_bus < old->start_bus || entry->start_bus > old->end_bus))
                return MCFG_DISCOVERY_BAD;
        }
        ecam_segments[ecam_segment_count++] = (struct pci_ecam_segment) {
            .base = entry->base_address,
            .segment = entry->segment_group,
            .start_bus = entry->start_bus,
            .end_bus = entry->end_bus,
        };
    }
    return ecam_segment_count ? MCFG_DISCOVERY_OK : MCFG_DISCOVERY_BAD;
}

static bool enumerate_ecam(void) {
    for (size_t s = 0; s < ecam_segment_count; s++) {
        const struct pci_ecam_segment *segment = &ecam_segments[s];
        for (uint32_t bus = segment->start_bus; bus <= segment->end_bus; bus++) {
            for (uint32_t dev = 0; dev < 32; dev++) {
                bool present;
                uint8_t header_type;
                if (!ecam_probe_function(segment, (uint8_t)bus, (uint8_t)dev, 0,
                                         &present, &header_type))
                    return false;
                if (!present || !(header_type & 0x80)) continue;
                for (uint32_t fn = 1; fn < 8; fn++) {
                    uint8_t ignored_header;
                    if (!ecam_probe_function(segment, (uint8_t)bus, (uint8_t)dev,
                                             (uint8_t)fn, &present, &ignored_header))
                        return false;
                }
            }
        }
    }
    return true;
}

static bool enumerate_legacy(void) {
    for (unsigned bus = 0; bus < 256; bus++) {
        for (unsigned dev = 0; dev < 32; dev++) {
            uint16_t vendor = legacy_read16((uint8_t)bus, (uint8_t)dev, 0, 0);
            if (vendor == 0xffff) continue;
            if (!record_legacy((uint8_t)bus, (uint8_t)dev, 0)) return false;
            if (legacy_read8((uint8_t)bus, (uint8_t)dev, 0, 0x0e) & 0x80) {
                for (unsigned fn = 1; fn < 8; fn++) {
                    if (legacy_read16((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0) !=
                        0xffff)
                        if (!record_legacy((uint8_t)bus, (uint8_t)dev,
                                           (uint8_t)fn))
                            return false;
                }
            }
        }
    }
    return true;
}

bool pci_enumerate(void) {
    device_count = 0;
    for (size_t i = 0; i < ARRAY_LEN(device_claimed); i++)
        device_claimed[i] = false, device_claim_pins[i] = 0;
    ecam_segment_count = 0;
    config_backend = PCI_CONFIG_NONE;

    enum mcfg_discovery_result mcfg = discover_mcfg();
    if (mcfg == MCFG_DISCOVERY_BAD) return false;
    if (mcfg == MCFG_DISCOVERY_OK) {
        config_backend = PCI_CONFIG_ECAM;
        if (!enumerate_ecam()) return false;
    } else {
        config_backend = PCI_CONFIG_LEGACY;
        if (!enumerate_legacy()) return false;
    }

    KINFO("pci", "backend=%s segments=%llu enumerated=%llu virtio=%llu",
          pci_config_backend_name(), (unsigned long long)pci_config_segment_count(),
          (unsigned long long)device_count, (unsigned long long)pci_virtio_count());
    return true;
}

void pci_print_devices(void) {
    kprintf("seg  bus dev fn vendor device class/sub irq BAR resources\n");
    for (size_t i = 0; i < device_count; i++) {
        struct pci_device *p = &devices[i];
        kprintf("%04x %02x  %02x  %x  %04x   %04x   %02x/%02x    %u ", p->segment,
                p->bus, p->device, p->function, p->vendor, p->device_id,
                p->class_code, p->subclass, p->irq_line);
        for (size_t bar = 0; bar < ARRAY_LEN(p->bars); bar++) {
            const struct pci_bar *resource = &p->bars[bar];
            if (resource->kind == PCI_BAR_NONE ||
                resource->kind == PCI_BAR_UPPER_HALF)
                continue;
            if (resource->kind == PCI_BAR_IO)
                kprintf("bar%llu=io:%llx ", (unsigned long long)bar,
                        (unsigned long long)resource->base);
            else if (resource->kind == PCI_BAR_MMIO32 ||
                     resource->kind == PCI_BAR_MMIO64)
                kprintf("bar%llu=mmio%u:%llx%s ", (unsigned long long)bar,
                        resource->kind == PCI_BAR_MMIO64 ? 64U : 32U,
                        (unsigned long long)resource->base,
                        resource->prefetchable ? ":pref" : "");
            else
                kprintf("bar%llu=invalid:%x ", (unsigned long long)bar,
                        resource->raw);
        }
        kprintf("\n");
    }
}

size_t pci_device_count(void) { return device_count; }

const struct pci_device *pci_device_at(size_t index) {
    return index < device_count ? &devices[index] : NULL;
}

size_t pci_virtio_count(void) {
    size_t count = 0;
    for (size_t i = 0; i < device_count; i++) {
        if (devices[i].vendor == 0x1af4) count++;
    }
    return count;
}

const char *pci_config_backend_name(void) {
    switch (config_backend) {
        case PCI_CONFIG_LEGACY: return "legacy";
        case PCI_CONFIG_ECAM: return "ecam";
        default: return "none";
    }
}

size_t pci_config_segment_count(void) {
    if (config_backend == PCI_CONFIG_ECAM) return ecam_segment_count;
    return config_backend == PCI_CONFIG_LEGACY ? 1 : 0;
}

bool pci_platform_selftest(void) {
    bool ok = config_backend != PCI_CONFIG_NONE && pci_config_segment_count() > 0;
    if (ok)
        kprintf("TEST-DIAG arch.pci_config backend=%s segments=%llu\n",
                pci_config_backend_name(),
                (unsigned long long)pci_config_segment_count());
    return ok;
}

enum selftest_result pci_driver_substrate_selftest(void) {
    size_t capabilities = 0, vendor_capabilities = 0;
    size_t msix_capabilities = 0, bars = 0;
    for (size_t i = 0; i < device_count; i++) {
        const struct pci_device *device = &devices[i];
        uint16_t vendor, device_id, command;
        if (!pci_config_read16(device, 0x00, &vendor) ||
            !pci_config_read16(device, 0x02, &device_id) ||
            vendor != device->vendor || device_id != device->device_id ||
            !pci_command_update(device, 0, 0, &command))
            return SELFTEST_FAIL;

        bool virtio_vendor_capability = false;
        struct pci_cap_iterator iterator;
        if (!pci_capabilities_begin(device, &iterator)) return SELFTEST_FAIL;
        for (;;) {
            struct pci_capability capability;
            enum pci_cap_result result = pci_capability_next(
                device, &iterator, &capability);
            if (result == PCI_CAP_END) break;
            if (result == PCI_CAP_INVALID) return SELFTEST_FAIL;
            capabilities++;
            if (capability.id == 0x09) {
                vendor_capabilities++;
                virtio_vendor_capability = true;
            }
            if (capability.id == 0x11) msix_capabilities++;
        }
        if (device->vendor == 0x1af4 && !virtio_vendor_capability)
            return SELFTEST_FAIL;

        for (size_t bar = 0; bar < ARRAY_LEN(device->bars); bar++) {
            enum pci_bar_kind kind = device->bars[bar].kind;
            if (kind == PCI_BAR_INVALID) return SELFTEST_FAIL;
            if (kind == PCI_BAR_IO || kind == PCI_BAR_MMIO32 ||
                kind == PCI_BAR_MMIO64)
                bars++;
        }
    }
    const struct pci_device *resource_device = NULL;
    uint8_t resource_bar = 0;
    for (size_t i = 0; i < device_count && !resource_device; i++) {
        const struct pci_device *device = &devices[i];
        for (uint8_t bar_index = 0; bar_index < ARRAY_LEN(device->bars);
             bar_index++) {
            enum pci_bar_kind kind = device->bars[bar_index].kind;
            if ((kind != PCI_BAR_MMIO32 && kind != PCI_BAR_MMIO64) ||
                !device->bars[bar_index].base)
                continue;

            struct pci_device_claim claim = {0}, duplicate = {0};
            struct pci_bar resource = {0};
            if (!pci_device_claim_acquire(device, &claim)) continue;

            bool duplicate_rejected =
                !pci_device_claim_acquire(device, &duplicate);
            bool probed = duplicate_rejected &&
                          pci_bar_probe(&claim, bar_index, &resource) &&
                          resource.size != 0;
            bool released = pci_device_claim_release(&claim);
            bool double_release_rejected =
                !pci_device_claim_release(&claim);
            if (duplicate.active) (void)pci_device_claim_release(&duplicate);
            if (!duplicate_rejected || !probed || !released ||
                !double_release_rejected)
                return SELFTEST_FAIL;

            resource_device = device;
            resource_bar = bar_index;
            break;
        }
    }

    if (!resource_device) {
        kprintf("TEST-DIAG pci.driver_substrate write=ok caps=%llu "
                "vendor_caps=%llu msix_caps=%llu bars=%llu resource=none\n",
                (unsigned long long)capabilities,
                (unsigned long long)vendor_capabilities,
                (unsigned long long)msix_capabilities,
                (unsigned long long)bars);
        return SELFTEST_SKIP;
    }

    kprintf("TEST-DIAG pci.driver_substrate write=ok caps=%llu vendor_caps=%llu "
            "msix_caps=%llu bars=%llu resource=%04x:%02x:%02x.%u/bar%u "
            "lifecycle=claimed-sized-released\n",
            (unsigned long long)capabilities,
            (unsigned long long)vendor_capabilities,
            (unsigned long long)msix_capabilities,
            (unsigned long long)bars, resource_device->segment,
            resource_device->bus, resource_device->device,
            resource_device->function, resource_bar);
    return SELFTEST_PASS;
}
