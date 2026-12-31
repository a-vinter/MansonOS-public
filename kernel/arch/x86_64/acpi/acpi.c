#include <manson/acpi.h>
#include <manson/boot.h>
#include <manson/string.h>

#define ACPI_MAX_TABLE_BYTES (1U * MiB)

struct acpi_rsdp {
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t extended_checksum;
    uint8_t reserved[3];
} PACKED;

static bool acpi_checksum_ok(const void *data, size_t length) {
    const uint8_t *bytes = data;
    uint8_t sum = 0;
    for (size_t i = 0; i < length; i++) sum = (uint8_t)(sum + bytes[i]);
    return sum == 0;
}

static const struct acpi_sdt_header *acpi_map_sdt(uint64_t phys) {
    if (!phys || !boot_hhdm_range_valid(phys, sizeof(struct acpi_sdt_header)))
        return NULL;
    const struct acpi_sdt_header *header = phys_to_hhdm(phys);
    if (header->length < sizeof(*header) || header->length > ACPI_MAX_TABLE_BYTES)
        return NULL;
    if (!boot_hhdm_range_valid(phys, header->length)) return NULL;
    if (!acpi_checksum_ok(header, header->length)) return NULL;
    return header;
}

static enum acpi_table_result acpi_find_in_root(
    uint64_t root_phys, const char signature[4], bool xsdt,
    const struct acpi_sdt_header **out) {
    const struct acpi_sdt_header *root = acpi_map_sdt(root_phys);
    if (!root || memcmp(root->signature, xsdt ? "XSDT" : "RSDT", 4) != 0)
        return ACPI_TABLE_BAD;

    size_t entry_size = xsdt ? sizeof(uint64_t) : sizeof(uint32_t);
    size_t payload = root->length - sizeof(*root);
    if (payload % entry_size) return ACPI_TABLE_BAD;
    const uint8_t *entries = (const uint8_t *)root + sizeof(*root);
    size_t count = payload / entry_size;
    for (size_t i = 0; i < count; i++) {
        uint64_t phys;
        if (xsdt) {
            memcpy(&phys, entries + i * entry_size, sizeof(uint64_t));
        } else {
            uint32_t phys32;
            memcpy(&phys32, entries + i * entry_size, sizeof(uint32_t));
            phys = phys32;
        }
        if (!phys) continue;

        if (!boot_hhdm_range_valid(phys, sizeof(struct acpi_sdt_header)))
            return ACPI_TABLE_BAD;
        const struct acpi_sdt_header *raw = phys_to_hhdm(phys);
        if (memcmp(raw->signature, signature, 4) != 0) continue;
        const struct acpi_sdt_header *table = acpi_map_sdt(phys);
        if (!table) return ACPI_TABLE_BAD;
        *out = table;
        return ACPI_TABLE_FOUND;
    }
    return ACPI_TABLE_NOT_FOUND;
}

enum acpi_table_result acpi_find_table(const char signature[4],
                                       const struct acpi_sdt_header **out) {
    if (!signature || !out) return ACPI_TABLE_BAD;
    *out = NULL;
    if (!g_boot.rsdp) return ACPI_TABLE_ABSENT;

    const struct acpi_rsdp *rsdp = g_boot.rsdp;
    if (memcmp(rsdp->signature, "RSD PTR ", 8) != 0 ||
        !acpi_checksum_ok(rsdp, 20))
        return ACPI_TABLE_BAD;

    bool valid_root = false;
    if (rsdp->revision >= 2) {
        if (rsdp->length < sizeof(*rsdp) || rsdp->length > 4096 ||
            !acpi_checksum_ok(rsdp, rsdp->length))
            return ACPI_TABLE_BAD;
        if (rsdp->xsdt_address) {
            enum acpi_table_result result =
                acpi_find_in_root(rsdp->xsdt_address, signature, true, out);
            if (result == ACPI_TABLE_FOUND) return result;
            if (result == ACPI_TABLE_NOT_FOUND) valid_root = true;
        }
    }

    if (rsdp->rsdt_address) {
        enum acpi_table_result result =
            acpi_find_in_root(rsdp->rsdt_address, signature, false, out);
        if (result == ACPI_TABLE_FOUND) return result;
        if (result == ACPI_TABLE_NOT_FOUND) valid_root = true;
    }
    return valid_root ? ACPI_TABLE_NOT_FOUND : ACPI_TABLE_BAD;
}
