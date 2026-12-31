#include <manson/apic.h>
#include <manson/io.h>
#include <manson/cpu.h>
#include <manson/vmm.h>
#include <manson/print.h>
#include <manson/acpi.h>

#define APIC_VIRT 0xffffffffffe00000ULL
#define IOAPIC_VIRT 0xffffffffffe01000ULL

static volatile uint32_t *lapic;
static uint64_t lapic_phys;
static bool x2apic_mode;
static _Atomic bool global_ready;

#define IA32_APIC_BASE_MSR 0x1bU
#define IA32_APIC_BASE_ENABLE BIT(11)
#define IA32_APIC_BASE_X2APIC BIT(10)
#define X2APIC_MSR_BASE 0x800U
#define X2APIC_ICR_MSR 0x830U
#define X2APIC_EOI_MSR 0x80bU

static inline uint32_t x2apic_msr_for_reg(uint32_t reg) {
    return X2APIC_MSR_BASE + (reg >> 4);
}

static inline uint32_t read_reg(uint32_t reg) {
    if (x2apic_mode) return (uint32_t)rdmsr(x2apic_msr_for_reg(reg));
    return lapic[reg / 4];
}

static inline void write_reg(uint32_t reg, uint32_t value) {
    if (x2apic_mode) {
        wrmsr(x2apic_msr_for_reg(reg), value);
        return;
    }

    lapic[reg / 4] = value;
    (void)read_reg(0x20);
}

bool apic_init_global(void) {
    if (!g_cpu_features.apic) return false;

    uint64_t base = rdmsr(IA32_APIC_BASE_MSR);
    lapic_phys = base & 0xfffff000ULL;

    /* Select one APIC backend for the whole machine.  Per-CPU enablement is
     * intentionally deferred to apic_init_local(). */
    if (g_cpu_features.x2apic) {
        x2apic_mode = true;
        lapic = NULL;
    } else {
        x2apic_mode = false;
        uint64_t existing;
        if (!vmm_map4k(APIC_VIRT, lapic_phys, VMM_WRITE | VMM_PCD | VMM_NX) &&
            (!vmm_translate(APIC_VIRT, &existing, NULL) || existing != lapic_phys))
            return false;
        lapic = (volatile uint32_t *)APIC_VIRT;
    }

    atomic_store_explicit(&global_ready, true, memory_order_release);
    return true;
}

bool apic_init_local(void) {
    if (!atomic_load_explicit(&global_ready, memory_order_acquire)) return false;

    struct cpu_local *cpu = cpu_current();
    uint64_t base = rdmsr(IA32_APIC_BASE_MSR);
    if (x2apic_mode) {
        wrmsr(IA32_APIC_BASE_MSR,
              base | IA32_APIC_BASE_ENABLE | IA32_APIC_BASE_X2APIC);
    } else {
        if ((base & 0xfffff000ULL) != lapic_phys) return false;
        wrmsr(IA32_APIC_BASE_MSR, base | IA32_APIC_BASE_ENABLE);
    }

    write_reg(0xf0, 0x100 | 0xff);
    cpu->apic_ready = true;
    return true;
}

volatile uint32_t *apic_mmio(void) { return lapic; }

uint32_t apic_read_reg(uint32_t reg) {
    if (!cpu_current()->apic_ready) return 0;
    return read_reg(reg);
}

void apic_write_reg(uint32_t reg, uint32_t value) {
    if (!cpu_current()->apic_ready) return;
    write_reg(reg, value);
}

bool apic_is_x2apic(void) {
    return atomic_load_explicit(&global_ready, memory_order_acquire) && x2apic_mode;
}

void apic_eoi(void) {
    if (!cpu_current()->apic_ready) return;

    if (x2apic_mode) {
        wrmsr(X2APIC_EOI_MSR, 0);
        return;
    }

    /*
     * EOI is a write-only acknowledgement.  The generic write_reg() helper
     * performs an APIC-ID MMIO readback after every write; under KVM that adds
     * another expensive virtual-APIC access on the interrupt return path.
     * Do not force a readback for EOI.
     */
    lapic[0xb0 / 4] = 0;
}

void apic_send_ipi(uint32_t lapic_id, uint8_t vector) {
    if (!cpu_current()->apic_ready) return;

    if (x2apic_mode) {
        /*
         * x2APIC ICR is one 64-bit MSR write: destination in bits 63:32 and
         * the normal vector/delivery fields in the low dword.  There is no
         * xAPIC MMIO ICR-high/ICR-low transaction or delivery-status polling.
         */
        wrmsr(X2APIC_ICR_MSR, ((uint64_t)lapic_id << 32) | vector);
        return;
    }

    while (read_reg(0x300) & BIT(12)) cpu_pause();

    /*
     * ICR high/low are an ordered xAPIC MMIO pair.  The generic write_reg()
     * helper performs an unrelated APIC-ID readback after every write, which
     * is especially expensive under KVM.  Keep the real ICR delivery-status
     * polls, but do not add two extra APIC MMIO reads to every IPI.
     */
    lapic[0x310 / 4] = lapic_id << 24;
    lapic[0x300 / 4] = vector;

    while (read_reg(0x300) & BIT(12)) cpu_pause();
}

void apic_broadcast_ipi(uint8_t vector, bool include_self) {
    if (!cpu_current()->apic_ready) return;

    uint32_t shorthand = include_self ? (2U << 18) : (3U << 18);
    if (x2apic_mode) {
        wrmsr(X2APIC_ICR_MSR, vector | shorthand);
        return;
    }

    while (read_reg(0x300) & BIT(12)) cpu_pause();
    write_reg(0x300, vector | shorthand);
}

#define IOAPIC_MAX_DEVICES 8U
#define ACPI_MADT_SIGNATURE "APIC"

enum acpi_discovery_result {
    ACPI_DISCOVERY_NONE,
    ACPI_DISCOVERY_OK,
    ACPI_DISCOVERY_BAD,
};

struct acpi_madt {
    struct acpi_sdt_header header;
    uint32_t lapic_address;
    uint32_t flags;
    uint8_t entries[];
} PACKED;

struct acpi_madt_entry_header {
    uint8_t type;
    uint8_t length;
} PACKED;

struct acpi_madt_ioapic {
    struct acpi_madt_entry_header header;
    uint8_t id;
    uint8_t reserved;
    uint32_t address;
    uint32_t gsi_base;
} PACKED;

struct acpi_madt_iso {
    struct acpi_madt_entry_header header;
    uint8_t bus;
    uint8_t source;
    uint32_t gsi;
    uint16_t flags;
} PACKED;

struct ioapic_device {
    volatile uint32_t *mmio;
    uint64_t phys;
    uint32_t gsi_base;
    uint32_t max_entry;
};

struct legacy_irq_route {
    uint32_t gsi;
    bool active_low;
    bool level_triggered;
    bool overridden;
};

static struct ioapic_device ioapics[IOAPIC_MAX_DEVICES];
static uint32_t ioapic_count;
static uint32_t iso_count;
static struct legacy_irq_route legacy_routes[16];
static bool ioapic_from_madt;

static void legacy_routes_reset(void) {
    for (uint32_t irq = 0; irq < ARRAY_LEN(legacy_routes); irq++)
        legacy_routes[irq] = (struct legacy_irq_route) { .gsi = irq };
}

static bool madt_parse_iso(const struct acpi_madt_iso *iso) {
    if (iso->bus != 0 || iso->source >= ARRAY_LEN(legacy_routes)) return true;
    uint16_t polarity = iso->flags & 3U;
    uint16_t trigger = (iso->flags >> 2) & 3U;
    if (polarity == 2 || trigger == 2) return false;

    struct legacy_irq_route route = {
        .gsi = iso->gsi,
        .active_low = polarity == 3,
        .level_triggered = trigger == 3,
        .overridden = true,
    };
    struct legacy_irq_route *old = &legacy_routes[iso->source];
    if (old->overridden &&
        (old->gsi != route.gsi || old->active_low != route.active_low ||
         old->level_triggered != route.level_triggered))
        return false;
    *old = route;
    iso_count++;
    return true;
}

static enum acpi_discovery_result madt_discover_ioapics(void) {
    const struct acpi_sdt_header *header;
    enum acpi_table_result table = acpi_find_table(ACPI_MADT_SIGNATURE, &header);
    if (table == ACPI_TABLE_ABSENT) return ACPI_DISCOVERY_NONE;
    if (table != ACPI_TABLE_FOUND || header->length < sizeof(struct acpi_madt))
        return ACPI_DISCOVERY_BAD;
    const struct acpi_madt *madt = (const struct acpi_madt *)header;

    ioapic_count = 0;
    iso_count = 0;
    legacy_routes_reset();
    size_t offset = sizeof(*madt);
    while (offset < madt->header.length) {
        size_t remaining = madt->header.length - offset;
        if (remaining < sizeof(struct acpi_madt_entry_header)) return ACPI_DISCOVERY_BAD;
        const struct acpi_madt_entry_header *entry =
            (const void *)((const uint8_t *)madt + offset);
        if (entry->length < sizeof(*entry) || entry->length > remaining)
            return ACPI_DISCOVERY_BAD;

        if (entry->type == 1) {
            if (entry->length != sizeof(struct acpi_madt_ioapic) ||
                ioapic_count == ARRAY_LEN(ioapics))
                return ACPI_DISCOVERY_BAD;
            const struct acpi_madt_ioapic *desc = (const void *)entry;
            if (!desc->address || (desc->address & (PAGE_SIZE - 1)))
                return ACPI_DISCOVERY_BAD;
            for (uint32_t i = 0; i < ioapic_count; i++)
                if (ioapics[i].gsi_base == desc->gsi_base ||
                    ioapics[i].phys == desc->address)
                    return ACPI_DISCOVERY_BAD;
            ioapics[ioapic_count++] = (struct ioapic_device) {
                .phys = desc->address,
                .gsi_base = desc->gsi_base,
            };
        } else if (entry->type == 2) {
            if (entry->length != sizeof(struct acpi_madt_iso) ||
                !madt_parse_iso((const void *)entry))
                return ACPI_DISCOVERY_BAD;
        }
        offset += entry->length;
    }
    return ioapic_count ? ACPI_DISCOVERY_OK : ACPI_DISCOVERY_BAD;
}

static uint32_t ioapic_read(const struct ioapic_device *device, uint8_t reg) {
    device->mmio[0] = reg;
    return device->mmio[4];
}

static void ioapic_write(const struct ioapic_device *device, uint8_t reg,
                         uint32_t value) {
    device->mmio[0] = reg;
    device->mmio[4] = value;
}

static struct ioapic_device *ioapic_for_gsi(uint32_t gsi) {
    for (uint32_t i = 0; i < ioapic_count; i++) {
        struct ioapic_device *device = &ioapics[i];
        if (gsi >= device->gsi_base &&
            gsi - device->gsi_base <= device->max_entry)
            return device;
    }
    return NULL;
}

static bool ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint32_t lapic_id,
                             bool active_low, bool level_triggered) {
    if (lapic_id > 0xff) return false;
    struct ioapic_device *device = ioapic_for_gsi(gsi);
    if (!device) return false;
    uint32_t pin = gsi - device->gsi_base;
    uint8_t reg = (uint8_t)(0x10 + pin * 2);
    uint32_t low = vector;
    if (active_low) low |= BIT(13);
    if (level_triggered) low |= BIT(15);
    ioapic_write(device, (uint8_t)(reg + 1), lapic_id << 24);
    ioapic_write(device, reg, low);
    return true;
}

static bool ioapic_route_legacy(uint8_t irq, uint8_t vector, uint32_t lapic_id) {
    if (irq >= ARRAY_LEN(legacy_routes)) return false;
    const struct legacy_irq_route *route = &legacy_routes[irq];
    return ioapic_route_gsi(route->gsi, vector, lapic_id,
                            route->active_low, route->level_triggered);
}

static bool ioapic_map_devices(void) {
    for (uint32_t i = 0; i < ioapic_count; i++) {
        uintptr_t virt = IOAPIC_VIRT + (uintptr_t)i * PAGE_SIZE;
        uint64_t existing;
        if (!vmm_map4k(virt, ioapics[i].phys, VMM_WRITE | VMM_PCD | VMM_NX) &&
            (!vmm_translate(virt, &existing, NULL) || existing != ioapics[i].phys))
            return false;
        ioapics[i].mmio = (volatile uint32_t *)virt;
        ioapics[i].max_entry = (ioapic_read(&ioapics[i], 1) >> 16) & 0xff;
        if (ioapics[i].max_entry > 119) return false;
    }

    /* GSI ownership ranges must not overlap. */
    for (uint32_t i = 0; i < ioapic_count; i++)
        for (uint32_t j = i + 1; j < ioapic_count; j++) {
            uint32_t a0 = ioapics[i].gsi_base;
            uint32_t a1 = a0 + ioapics[i].max_entry;
            uint32_t b0 = ioapics[j].gsi_base;
            uint32_t b1 = b0 + ioapics[j].max_entry;
            if (!(a1 < b0 || b1 < a0)) return false;
        }
    return true;
}

bool ioapic_init_legacy(void) {
    enum acpi_discovery_result discovery = madt_discover_ioapics();
    if (discovery == ACPI_DISCOVERY_BAD) return false;
    ioapic_from_madt = discovery == ACPI_DISCOVERY_OK;
    if (discovery == ACPI_DISCOVERY_NONE) {
        ioapic_count = 1;
        iso_count = 0;
        legacy_routes_reset();
        ioapics[0] = (struct ioapic_device) {
            .phys = 0xfec00000ULL,
            .gsi_base = 0,
        };
    }
    if (!ioapic_map_devices()) return false;

    for (uint32_t i = 0; i < ioapic_count; i++) {
        struct ioapic_device *device = &ioapics[i];
        for (uint32_t pin = 0; pin <= device->max_entry; pin++) {
            uint8_t reg = (uint8_t)(0x10 + pin * 2);
            ioapic_write(device, (uint8_t)(reg + 1), 0);
            ioapic_write(device, reg, BIT(16));
        }
    }

    if (!ioapic_route_legacy(1, 33, g_cpus[0].lapic_id) ||
        !ioapic_route_legacy(4, 36, g_cpus[0].lapic_id) ||
        !ioapic_route_legacy(12, 44, g_cpus[0].lapic_id))
        return false;
    return true;
}

bool ioapic_platform_selftest(void) {
    if (!ioapic_count || !ioapic_for_gsi(legacy_routes[1].gsi) ||
        !ioapic_for_gsi(legacy_routes[4].gsi) ||
        !ioapic_for_gsi(legacy_routes[12].gsi))
        return false;
    kprintf("TEST-DIAG arch.ioapic source=%s ioapics=%u keyboard_gsi=%u "
            "serial_gsi=%u mouse_gsi=%u iso=%u\n",
            ioapic_from_madt ? "madt" : "legacy", ioapic_count,
            legacy_routes[1].gsi, legacy_routes[4].gsi,
            legacy_routes[12].gsi, iso_count);
    return true;
}
