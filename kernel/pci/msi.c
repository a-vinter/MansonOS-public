#include <manson/msi.h>
#include <manson/cpu.h>
#include <manson/string.h>

#define PCI_CAP_ID_MSI 0x05U

#define PCI_MSI_CONTROL_ENABLE BIT(0)
#define PCI_MSI_CONTROL_MMC_SHIFT 1U
#define PCI_MSI_CONTROL_MMC_MASK (0x7U << PCI_MSI_CONTROL_MMC_SHIFT)
#define PCI_MSI_CONTROL_MME_SHIFT 4U
#define PCI_MSI_CONTROL_MME_MASK (0x7U << PCI_MSI_CONTROL_MME_SHIFT)
#define PCI_MSI_CONTROL_64BIT BIT(7)
#define PCI_MSI_CONTROL_MASK_CAPABLE BIT(8)

#define PCI_MSI_ADDRESS_LOW_OFFSET 4U
#define PCI_MSI_ADDRESS_HIGH_OFFSET 8U
#define PCI_MSI_DATA_32_OFFSET 8U
#define PCI_MSI_DATA_64_OFFSET 12U
#define PCI_MSI_MASK_32_OFFSET 12U
#define PCI_MSI_MASK_64_OFFSET 16U

#define X86_MSI_ADDRESS_BASE 0xfee00000U

struct msi_layout {
    uint8_t data_offset;
    uint8_t mask_offset;
    bool is_64bit;
    bool mask_capable;
};

static bool msi_layout(uint8_t capability_offset, uint16_t control,
                       struct msi_layout *layout) {
    if (!layout) return false;

    bool is_64bit = (control & PCI_MSI_CONTROL_64BIT) != 0;
    bool mask_capable = (control & PCI_MSI_CONTROL_MASK_CAPABLE) != 0;

    uint8_t data_offset = is_64bit
        ? PCI_MSI_DATA_64_OFFSET : PCI_MSI_DATA_32_OFFSET;
    uint8_t mask_offset = mask_capable
        ? (is_64bit ? PCI_MSI_MASK_64_OFFSET : PCI_MSI_MASK_32_OFFSET)
        : 0;

    uint16_t bytes = mask_capable
        ? (uint16_t)mask_offset + sizeof(uint32_t)
        : (uint16_t)data_offset + sizeof(uint16_t);

    if ((uint16_t)capability_offset + bytes > 0x100U)
        return false;

    *layout = (struct msi_layout) {
        .data_offset = data_offset,
        .mask_offset = mask_offset,
        .is_64bit = is_64bit,
        .mask_capable = mask_capable,
    };
    return true;
}

static bool write_control(const struct pci_msi *msi, uint16_t control) {
    uint16_t readback;
    uint16_t offset = (uint16_t)(msi->capability_offset + 2U);

    return pci_config_write16(msi->claim->device, offset, control) &&
           pci_config_read16(msi->claim->device, offset, &readback) &&
           readback == control;
}

static bool write32_readback(const struct pci_msi *msi, uint8_t relative,
                             uint32_t value) {
    uint32_t readback;
    uint16_t offset = (uint16_t)(msi->capability_offset + relative);

    return pci_config_write32(msi->claim->device, offset, value) &&
           pci_config_read32(msi->claim->device, offset, &readback) &&
           readback == value;
}

static bool write16_readback(const struct pci_msi *msi, uint8_t relative,
                             uint16_t value) {
    uint16_t readback;
    uint16_t offset = (uint16_t)(msi->capability_offset + relative);

    return pci_config_write16(msi->claim->device, offset, value) &&
           pci_config_read16(msi->claim->device, offset, &readback) &&
           readback == value;
}

static bool restore_message(const struct pci_msi *msi) {
    if (!write32_readback(msi, PCI_MSI_ADDRESS_LOW_OFFSET,
                          msi->original_address_low))
        return false;
    if (msi->is_64bit &&
        !write32_readback(msi, PCI_MSI_ADDRESS_HIGH_OFFSET,
                          msi->original_address_high))
        return false;
    return write16_readback(msi, msi->data_offset, msi->original_data);
}

static bool write_mask_bits(const struct pci_msi *msi, uint32_t mask) {
    if (!msi->mask_capable) return false;
    return write32_readback(msi, msi->mask_offset, mask);
}

static uint16_t live_control(const struct pci_msi *msi) {
    return (uint16_t)((msi->original_control &
                       ~PCI_MSI_CONTROL_MME_MASK) |
                      PCI_MSI_CONTROL_ENABLE);
}

bool pci_msi_open(struct pci_device_claim *claim, struct pci_msi *msi) {
    if (!claim || !claim->active || !msi || msi->active ||
        !pci_device_claim_pin(claim))
        return false;

    struct pci_cap_iterator iterator;
    struct pci_capability found = {0};
    bool have_msi = false;

    if (!pci_capabilities_begin(claim->device, &iterator))
        goto fail_pin;

    for (;;) {
        struct pci_capability capability;
        enum pci_cap_result result =
            pci_capability_next(claim->device, &iterator, &capability);

        if (result == PCI_CAP_END) break;
        if (result == PCI_CAP_INVALID) goto fail_pin;
        if (capability.id != PCI_CAP_ID_MSI) continue;

        if (have_msi) goto fail_pin;
        found = capability;
        have_msi = true;
    }

    if (!have_msi) goto fail_pin;

    uint16_t control;
    if (!pci_config_read16(claim->device,
                           (uint16_t)(found.offset + 2U),
                           &control))
        goto fail_pin;

    /*
     * Taking over firmware-live MSI requires a device-specific quiesce path.
     * The generic layer only accepts a disabled capability.
     */
    if (control & PCI_MSI_CONTROL_ENABLE)
        goto fail_pin;

    struct msi_layout layout;
    if (!msi_layout(found.offset, control, &layout))
        goto fail_pin;

    uint32_t original_address_low;
    uint32_t original_address_high = 0;
    uint16_t original_data;

    if (!pci_config_read32(claim->device,
                           (uint16_t)(found.offset +
                                      PCI_MSI_ADDRESS_LOW_OFFSET),
                           &original_address_low))
        goto fail_pin;

    if (layout.is_64bit &&
        !pci_config_read32(claim->device,
                           (uint16_t)(found.offset +
                                      PCI_MSI_ADDRESS_HIGH_OFFSET),
                           &original_address_high))
        goto fail_pin;

    if (!pci_config_read16(claim->device,
                           (uint16_t)(found.offset + layout.data_offset),
                           &original_data))
        goto fail_pin;

    uint32_t original_mask = 0;
    if (layout.mask_capable &&
        !pci_config_read32(claim->device,
                           (uint16_t)(found.offset + layout.mask_offset),
                           &original_mask))
        goto fail_pin;

    uint32_t generation = msi->generation + 1U;
    if (!generation) generation++;

    memset(msi, 0, sizeof(*msi));
    msi->claim = claim;
    msi->original_control = control;
    msi->original_data = original_data;
    msi->original_address_low = original_address_low;
    msi->original_address_high = original_address_high;
    msi->original_mask_bits = original_mask;
    msi->capability_offset = found.offset;
    msi->data_offset = layout.data_offset;
    msi->mask_offset = layout.mask_offset;
    msi->generation = generation;
    msi->is_64bit = layout.is_64bit;
    msi->mask_capable = layout.mask_capable;
    msi->active = true;
    return true;

fail_pin:
    pci_device_claim_unpin(claim);
    return false;
}

bool pci_msi_vector_enable(struct pci_msi *msi, uint32_t target_cpu,
                           irq_handler_t handler, void *context,
                           struct pci_msi_vector *vector) {
    if (!msi || !msi->active || msi->vector_active ||
        !handler || !vector || vector->active ||
        target_cpu >= g_cpu_count ||
        g_cpus[target_cpu].lapic_id > UINT8_MAX)
        return false;

    struct irq_registration irq = {0};
    if (!irq_register(handler, context, &irq))
        return false;

    bool masked = false;
    if (msi->mask_capable) {
        if (!write_mask_bits(msi, msi->original_mask_bits | BIT(0)))
            goto fail_irq;
        masked = true;
    }

    uint32_t address = X86_MSI_ADDRESS_BASE |
                       (g_cpus[target_cpu].lapic_id << 12);

    if (!write32_readback(msi, PCI_MSI_ADDRESS_LOW_OFFSET, address))
        goto fail_program;

    if (msi->is_64bit &&
        !write32_readback(msi, PCI_MSI_ADDRESS_HIGH_OFFSET, 0))
        goto fail_program;

    if (!write16_readback(msi, msi->data_offset, irq.vector))
        goto fail_program;

    if (!write_control(msi, live_control(msi)))
        goto fail_program;

    if (msi->mask_capable &&
        !write_mask_bits(msi, msi->original_mask_bits & ~BIT(0)))
        goto fail_enabled;

    msi->vector_active = true;
    *vector = (struct pci_msi_vector) {
        .owner = msi,
        .irq = irq,
        .owner_generation = msi->generation,
        .target_cpu = target_cpu,
        .active = true,
    };
    return true;

fail_enabled:
    if (!write_mask_bits(msi, msi->original_mask_bits | BIT(0)))
        panic("MSI rollback failed to mask message");
fail_program:
    if (!write_control(msi, msi->original_control) ||
        !restore_message(msi) ||
        (masked && !write_mask_bits(msi, msi->original_mask_bits)))
        panic("MSI failed to restore PCI config during enable rollback");
fail_irq:
    if (!irq_unregister(&irq))
        panic("MSI rollback lost IRQ vector=%u", irq.vector);
    return false;
}

bool pci_msi_vector_disable(struct pci_msi_vector *vector) {
    if (!vector || !vector->active || !vector->owner)
        return false;

    struct pci_msi *msi = vector->owner;
    if (!msi->active || !msi->vector_active ||
        vector->owner_generation != msi->generation)
        return false;

    /*
     * If PVM exists, mask message zero here. Without PVM the caller must have
     * already quiesced the device-specific source before entering this path.
     */
    if (msi->mask_capable &&
        !write_mask_bits(msi, msi->original_mask_bits | BIT(0)))
        return false;

    if (!write_control(msi, msi->original_control))
        return false;

    if (!irq_unregister(&vector->irq))
        return false;

    msi->vector_active = false;
    vector->active = false;
    vector->owner = NULL;

    bool message_restored = restore_message(msi);
    bool mask_restored = true;
    if (msi->mask_capable)
        mask_restored = write_mask_bits(msi, msi->original_mask_bits);

    return message_restored && mask_restored;
}

bool pci_msi_close(struct pci_msi *msi) {
    if (!msi || !msi->active || msi->vector_active)
        return false;

    bool control_ok = write_control(msi, msi->original_control);
    bool message_ok = restore_message(msi);
    bool mask_ok = true;

    if (msi->mask_capable)
        mask_ok = write_mask_bits(msi, msi->original_mask_bits);

    if (!control_ok || !message_ok || !mask_ok)
        return false;

    if (!pci_device_claim_unpin(msi->claim))
        panic("MSI close lost PCI claim pin");

    msi->active = false;
    msi->claim = NULL;
    return true;
}

bool pci_msi_selftest(void) {
    struct msi_layout layout;

    if (!msi_layout(0x40, 0, &layout) ||
        layout.is_64bit || layout.mask_capable ||
        layout.data_offset != PCI_MSI_DATA_32_OFFSET ||
        layout.mask_offset != 0)
        return false;

    if (!msi_layout(0x40, PCI_MSI_CONTROL_64BIT, &layout) ||
        !layout.is_64bit || layout.mask_capable ||
        layout.data_offset != PCI_MSI_DATA_64_OFFSET ||
        layout.mask_offset != 0)
        return false;

    if (!msi_layout(0x40, PCI_MSI_CONTROL_MASK_CAPABLE, &layout) ||
        layout.is_64bit || !layout.mask_capable ||
        layout.data_offset != PCI_MSI_DATA_32_OFFSET ||
        layout.mask_offset != PCI_MSI_MASK_32_OFFSET)
        return false;

    if (!msi_layout(0x40,
                    PCI_MSI_CONTROL_64BIT |
                    PCI_MSI_CONTROL_MASK_CAPABLE,
                    &layout) ||
        !layout.is_64bit || !layout.mask_capable ||
        layout.data_offset != PCI_MSI_DATA_64_OFFSET ||
        layout.mask_offset != PCI_MSI_MASK_64_OFFSET)
        return false;

    if (msi_layout(0xf0,
                   PCI_MSI_CONTROL_64BIT |
                   PCI_MSI_CONTROL_MASK_CAPABLE,
                   &layout))
        return false;

    uint16_t control =
        PCI_MSI_CONTROL_ENABLE |
        (5U << PCI_MSI_CONTROL_MMC_SHIFT) |
        (7U << PCI_MSI_CONTROL_MME_SHIFT) |
        PCI_MSI_CONTROL_64BIT;

    struct pci_msi fake = {
        .original_control = (uint16_t)(control &
                                       ~PCI_MSI_CONTROL_ENABLE),
    };

    uint16_t enabled = live_control(&fake);
    return (enabled & PCI_MSI_CONTROL_ENABLE) &&
           !(enabled & PCI_MSI_CONTROL_MME_MASK) &&
           (enabled & PCI_MSI_CONTROL_MMC_MASK) ==
               (control & PCI_MSI_CONTROL_MMC_MASK);
}
