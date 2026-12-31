#ifndef MANSON_ACPI_H
#define MANSON_ACPI_H

#include <manson/types.h>
#include <manson/compiler.h>

struct acpi_sdt_header {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} PACKED;

enum acpi_table_result {
    ACPI_TABLE_ABSENT,
    ACPI_TABLE_FOUND,
    ACPI_TABLE_NOT_FOUND,
    ACPI_TABLE_BAD,
};

enum acpi_table_result acpi_find_table(const char signature[4],
                                       const struct acpi_sdt_header **out);

#endif
