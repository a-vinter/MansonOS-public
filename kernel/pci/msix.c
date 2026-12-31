#include <manson/msix.h>
#include <manson/cpu.h>
#include <manson/dma.h>
#include <manson/string.h>
#include <manson/print.h>

#define PCI_CAP_ID_MSIX 0x11U
#define PCI_MSIX_CONTROL_ENABLE BIT(15)
#define PCI_MSIX_CONTROL_MASK BIT(14)
#define PCI_MSIX_CONTROL_SIZE_MASK 0x07ffU
#define PCI_MSIX_TABLE_BIR_MASK 0x7U
#define PCI_MSIX_TABLE_OFFSET_MASK (~0x7U)
#define PCI_MSIX_ENTRY_BYTES 16U
#define PCI_MSIX_ENTRY_ADDR_LOW 0U
#define PCI_MSIX_ENTRY_ADDR_HIGH 4U
#define PCI_MSIX_ENTRY_DATA 8U
#define PCI_MSIX_ENTRY_CONTROL 12U
#define PCI_MSIX_ENTRY_MASKED 1U
#define X86_MSI_ADDRESS_BASE 0xfee00000U

static bool write_control(const struct pci_msix *msix, uint16_t control) {
    uint16_t readback;
    return pci_config_write16(msix->claim->device,
                              (uint16_t)(msix->capability_offset + 2U), control) &&
           pci_config_read16(msix->claim->device,
                             (uint16_t)(msix->capability_offset + 2U),
                             &readback) && readback == control;
}

static bool entry_is_active(const struct pci_msix *msix, uint16_t entry) {
    return (msix->active_entries[entry >> 6] & BIT(entry & 63U)) != 0;
}

static volatile uint8_t *entry_base(struct pci_msix *msix, uint16_t entry) {
    return msix->table.base + (uint32_t)entry * PCI_MSIX_ENTRY_BYTES;
}

bool pci_msix_open(struct pci_device_claim *claim, struct pci_msix *msix) {
    if (!claim || !claim->active || !msix || msix->active ||
        !pci_device_claim_pin(claim))
        return false;

    struct pci_cap_iterator iterator;
    struct pci_capability found = {0};
    bool have_msix = false;
    if (!pci_capabilities_begin(claim->device, &iterator)) goto fail_pin;
    for (;;) {
        struct pci_capability capability;
        enum pci_cap_result result = pci_capability_next(
            claim->device, &iterator, &capability);
        if (result == PCI_CAP_END) break;
        if (result == PCI_CAP_INVALID) goto fail_pin;
        if (capability.id != PCI_CAP_ID_MSIX) continue;
        if (have_msix) goto fail_pin;
        found = capability;
        have_msix = true;
    }
    if (!have_msix) goto fail_pin;

    uint16_t command, control;
    uint32_t table_descriptor, pba_descriptor;
    if (!pci_config_read16(claim->device, 0x04, &command) ||
        !pci_config_read16(claim->device, (uint16_t)(found.offset + 2U),
                           &control) ||
        !pci_config_read32(claim->device, (uint16_t)(found.offset + 4U),
                           &table_descriptor) ||
        !pci_config_read32(claim->device, (uint16_t)(found.offset + 8U),
                           &pba_descriptor))
        goto fail_pin;
    /* Ownership transfer starts from a disabled MSI-X function.  Taking over
     * firmware-live interrupts needs a device-specific quiesce/reset path. */
    if (control & PCI_MSIX_CONTROL_ENABLE) goto fail_pin;

    uint16_t entry_count = (uint16_t)((control & PCI_MSIX_CONTROL_SIZE_MASK) + 1U);
    uint8_t bir = (uint8_t)(table_descriptor & PCI_MSIX_TABLE_BIR_MASK);
    uint32_t table_offset = table_descriptor & PCI_MSIX_TABLE_OFFSET_MASK;
    uint8_t pba_bir = (uint8_t)(pba_descriptor & PCI_MSIX_TABLE_BIR_MASK);
    uint32_t pba_offset = pba_descriptor & PCI_MSIX_TABLE_OFFSET_MASK;
    struct pci_bar bar;
    if (!entry_count || bir >= ARRAY_LEN(claim->device->bars) ||
        !pci_bar_probe(claim, bir, &bar) ||
        (bar.kind != PCI_BAR_MMIO32 && bar.kind != PCI_BAR_MMIO64) || !bar.base)
        goto fail_pin;
    uint64_t table_bytes = (uint64_t)entry_count * PCI_MSIX_ENTRY_BYTES;
    if (table_offset > bar.size || table_bytes > bar.size - table_offset ||
        bar.base > UINT64_MAX - table_offset)
        goto fail_pin;

    struct pci_bar pba_bar;
    uint64_t pba_bytes = ((uint64_t)entry_count + 63U) / 64U * sizeof(uint64_t);
    if (pba_bir >= ARRAY_LEN(claim->device->bars) ||
        !pci_bar_probe(claim, pba_bir, &pba_bar) ||
        (pba_bar.kind != PCI_BAR_MMIO32 && pba_bar.kind != PCI_BAR_MMIO64) ||
        !pba_bar.base || pba_offset > pba_bar.size ||
        pba_bytes > pba_bar.size - pba_offset ||
        pba_bar.base > UINT64_MAX - pba_offset)
        goto fail_pin;

    struct mmio_region table = {0};
    if (!mmio_map(bar.base + table_offset, (size_t)table_bytes, &table))
        goto fail_pin;

    uint16_t enabled_masked = (uint16_t)(control | PCI_MSIX_CONTROL_ENABLE |
                                         PCI_MSIX_CONTROL_MASK);
    if (!pci_config_write16(claim->device, (uint16_t)(found.offset + 2U),
                            enabled_masked)) {
        if (!pci_config_write16(claim->device,
                                (uint16_t)(found.offset + 2U), control))
            panic("MSI-X failed to restore control after enable failure");
        goto fail_map;
    }
    uint16_t command_after;
    if (!pci_command_update(claim->device, PCI_COMMAND_MEMORY, 0,
                            &command_after)) {
        if (!pci_config_write16(claim->device,
                                (uint16_t)(found.offset + 2U), control) ||
            !pci_config_write16(claim->device, 0x04, command))
            panic("MSI-X failed to restore PCI config during open rollback");
        goto fail_map;
    }

    uint32_t generation = msix->generation + 1U;
    if (!generation) generation++;
    memset(msix, 0, sizeof(*msix));
    msix->claim = claim;
    msix->table = table;
    msix->original_command = command;
    msix->original_control = control;
    msix->entry_count = entry_count;
    msix->capability_offset = found.offset;
    msix->generation = generation;
    msix->active = true;
    atomic_flag_clear_explicit(&msix->lock.flag, memory_order_relaxed);
    return true;

fail_map:
    mmio_unmap(&table);
fail_pin:
    pci_device_claim_unpin(claim);
    return false;
}

bool pci_msix_vector_enable(struct pci_msix *msix, uint16_t entry,
                            uint32_t target_cpu, irq_handler_t handler,
                            void *context, struct pci_msix_vector *vector) {
    if (!msix || !msix->active || !handler || !vector || vector->active ||
        entry >= msix->entry_count || target_cpu >= g_cpu_count ||
        g_cpus[target_cpu].lapic_id > UINT8_MAX)
        return false;

    spin_lock(&msix->lock);
    if (entry_is_active(msix, entry)) {
        spin_unlock(&msix->lock);
        return false;
    }
    volatile uint8_t *base = entry_base(msix, entry);
    volatile void *entry_control = base + PCI_MSIX_ENTRY_CONTROL;
    mmio_write32(entry_control, PCI_MSIX_ENTRY_MASKED);
    if (!(mmio_read32(entry_control) & PCI_MSIX_ENTRY_MASKED)) {
        spin_unlock(&msix->lock);
        return false;
    }

    struct irq_registration irq = {0};
    if (!irq_register(handler, context, &irq)) {
        spin_unlock(&msix->lock);
        return false;
    }
    uint32_t address = X86_MSI_ADDRESS_BASE |
                       (g_cpus[target_cpu].lapic_id << 12);
    mmio_write32(base + PCI_MSIX_ENTRY_ADDR_LOW, address);
    mmio_write32(base + PCI_MSIX_ENTRY_ADDR_HIGH, 0);
    mmio_write32(base + PCI_MSIX_ENTRY_DATA, irq.vector);
    dma_wmb();
    mmio_write32(entry_control, 0);
    bool entry_unmasked = !(mmio_read32(entry_control) & PCI_MSIX_ENTRY_MASKED);

    uint16_t live_control = (uint16_t)((msix->original_control |
                                        PCI_MSIX_CONTROL_ENABLE) &
                                       ~PCI_MSIX_CONTROL_MASK);
    bool function_unmasked = msix->active_count != 0 ||
                             write_control(msix, live_control);
    if (!entry_unmasked || !function_unmasked) {
        mmio_write32(entry_control, PCI_MSIX_ENTRY_MASKED);
        (void)mmio_read32(entry_control);
        if (!msix->active_count)
            (void)write_control(msix, (uint16_t)(msix->original_control |
                                                 PCI_MSIX_CONTROL_ENABLE |
                                                 PCI_MSIX_CONTROL_MASK));
        if (!irq_unregister(&irq))
            panic("MSI-X rollback lost IRQ vector=%u", irq.vector);
        spin_unlock(&msix->lock);
        return false;
    }

    msix->active_entries[entry >> 6] |= BIT(entry & 63U);
    msix->active_count++;
    *vector = (struct pci_msix_vector) {
        .owner = msix,
        .irq = irq,
        .owner_generation = msix->generation,
        .entry = entry,
        .active = true,
    };
    spin_unlock(&msix->lock);
    return true;
}

bool pci_msix_vector_disable(struct pci_msix_vector *vector) {
    if (!vector || !vector->active || !vector->owner) return false;
    struct pci_msix *msix = vector->owner;
    spin_lock(&msix->lock);
    if (!msix->active || vector->owner_generation != msix->generation ||
        vector->entry >= msix->entry_count ||
        !entry_is_active(msix, vector->entry)) {
        spin_unlock(&msix->lock);
        return false;
    }

    volatile void *control = entry_base(msix, vector->entry) +
                             PCI_MSIX_ENTRY_CONTROL;
    mmio_write32(control, PCI_MSIX_ENTRY_MASKED);
    if (!(mmio_read32(control) & PCI_MSIX_ENTRY_MASKED)) {
        spin_unlock(&msix->lock);
        return false;
    }
    if (msix->active_count == 1U) {
        uint16_t masked = (uint16_t)(msix->original_control |
                                     PCI_MSIX_CONTROL_ENABLE |
                                     PCI_MSIX_CONTROL_MASK);
        if (!write_control(msix, masked)) {
            spin_unlock(&msix->lock);
            return false;
        }
    }
    if (!irq_unregister(&vector->irq)) {
        spin_unlock(&msix->lock);
        return false;
    }
    msix->active_entries[vector->entry >> 6] &= ~BIT(vector->entry & 63U);
    msix->active_count--;
    vector->active = false;
    vector->owner = NULL;
    spin_unlock(&msix->lock);
    return true;
}

bool pci_msix_close(struct pci_msix *msix) {
    if (!msix || !msix->active) return false;
    spin_lock(&msix->lock);
    if (msix->active_count) {
        spin_unlock(&msix->lock);
        return false;
    }
    bool control_ok = write_control(msix, msix->original_control);
    bool command_ok = pci_config_write16(msix->claim->device, 0x04,
                                         msix->original_command);
    if (!control_ok || !command_ok) {
        spin_unlock(&msix->lock);
        return false;
    }
    if (!mmio_unmap(&msix->table)) {
        spin_unlock(&msix->lock);
        return false;
    }
    if (!pci_device_claim_unpin(msix->claim))
        panic("MSI-X close lost PCI claim pin");
    msix->active = false;
    msix->claim = NULL;
    spin_unlock(&msix->lock);
    return true;
}

static _Atomic uint32_t msix_selftest_hits;

static void msix_selftest_handler(void *context) {
    atomic_fetch_add_explicit((_Atomic uint32_t *)context, 1,
                              memory_order_relaxed);
}

static enum pci_cap_result device_msix_capability(
    const struct pci_device *device, bool *present) {
    struct pci_cap_iterator iterator;
    *present = false;
    if (!pci_capabilities_begin(device, &iterator)) return PCI_CAP_INVALID;
    for (;;) {
        struct pci_capability capability;
        enum pci_cap_result result = pci_capability_next(
            device, &iterator, &capability);
        if (result != PCI_CAP_FOUND) return result;
        if (capability.id == PCI_CAP_ID_MSIX) *present = true;
    }
}

enum selftest_result pci_msix_selftest(void) {
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *device = pci_device_at(i);
        if (!device) return SELFTEST_FAIL;
        bool has_msix;
        enum pci_cap_result capability_result =
            device_msix_capability(device, &has_msix);
        if (capability_result == PCI_CAP_INVALID) return SELFTEST_FAIL;
        if (!has_msix) continue;

        /* A generic MSI-X capability does not imply that it is safe to
         * reprogram an arbitrary firmware-live function.  Modern VirtIO is
         * the canonical disposable test fixture.  Other functions are
         * eligible only while all PCI decode and bus mastering are disabled. */
        uint16_t command;
        if (!pci_config_read16(device, 0x04, &command)) return SELFTEST_FAIL;
        bool virtio_fixture = device->vendor == 0x1af4;
        if (!virtio_fixture &&
            (command & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY |
                        PCI_COMMAND_BUS_MASTER)))
            continue;

        struct pci_device_claim claim = {0};
        struct pci_msix msix = {0};
        struct pci_msix_vector vector = {0};
        if (!pci_device_claim_acquire(device, &claim)) continue;
        if (!pci_msix_open(&claim, &msix)) {
            (void)pci_device_claim_release(&claim);
            return SELFTEST_FAIL;
        }
        atomic_store_explicit(&msix_selftest_hits, 0, memory_order_relaxed);
        bool ok = pci_msix_vector_enable(&msix, 0, cpu_id(),
                                         msix_selftest_handler,
                                         &msix_selftest_hits, &vector);
        if (ok && vector.irq.vector == 64U)
            __asm__ volatile("int $64" ::: "memory");
        else
            ok = false;
        uint16_t entries = msix.entry_count;
        uint8_t irq_vector = vector.irq.vector;
        ok = ok && atomic_load_explicit(&msix_selftest_hits,
                                        memory_order_relaxed) == 1 &&
             !pci_device_claim_release(&claim);
        bool vector_closed = !vector.active || pci_msix_vector_disable(&vector);
        bool msix_closed = !msix.active || pci_msix_close(&msix);
        bool claim_released = !claim.active || pci_device_claim_release(&claim);
        ok = ok && vector_closed && msix_closed && claim_released;
        if (ok)
            kprintf("TEST-DIAG pci.msix device=%04x:%02x:%02x.%u entries=%u "
                    "vector=%u fixture=%s lifecycle=ok\n", device->segment,
                    device->bus, device->device, device->function, entries,
                    irq_vector, virtio_fixture ? "virtio" : "quiescent");
        return ok ? SELFTEST_PASS : SELFTEST_FAIL;
    }
    return SELFTEST_SKIP;
}
