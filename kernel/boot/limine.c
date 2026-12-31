#include <limine.h>
#include <manson/boot.h>
#include <manson/config.h>
#include <manson/compiler.h>

USED SECTION(".limine_requests")
static volatile uint64_t base_revision[] = LIMINE_BASE_REVISION(6);

#define REQUEST0(type, name, ident) \
    USED SECTION(".limine_requests") static volatile struct type name = { \
        .id = ident, .revision = 0 }

REQUEST0(limine_bootloader_info_request, bootloader_request, LIMINE_BOOTLOADER_INFO_REQUEST_ID);
REQUEST0(limine_hhdm_request, hhdm_request, LIMINE_HHDM_REQUEST_ID);
REQUEST0(limine_memmap_request, memmap_request, LIMINE_MEMMAP_REQUEST_ID);
REQUEST0(limine_framebuffer_request, framebuffer_request, LIMINE_FRAMEBUFFER_REQUEST_ID);
REQUEST0(limine_tsc_frequency_request, tsc_request, LIMINE_TSC_FREQUENCY_REQUEST_ID);
REQUEST0(limine_rsdp_request, rsdp_request, LIMINE_RSDP_REQUEST_ID);
REQUEST0(limine_bootloader_performance_request, perf_request, LIMINE_BOOTLOADER_PERFORMANCE_REQUEST_ID);
USED SECTION(".limine_requests") static volatile struct limine_mp_request mp_request = {
    .id = LIMINE_MP_REQUEST_ID, .revision = 0, .flags = 0 };
USED SECTION(".limine_requests") static volatile struct limine_stack_size_request stack_request = {
    .id = LIMINE_STACK_SIZE_REQUEST_ID, .revision = 0, .stack_size = 64 * KiB };

USED SECTION(".limine_requests_start")
static volatile uint64_t requests_start[] = LIMINE_REQUESTS_START_MARKER;
USED SECTION(".limine_requests_end")
static volatile uint64_t requests_end[] = LIMINE_REQUESTS_END_MARKER;

struct boot_info g_boot;

bool boot_collect(void) {
    if (!LIMINE_BASE_REVISION_SUPPORTED(base_revision)) return false;
    if (!hhdm_request.response || !memmap_request.response || !mp_request.response) return false;
    g_boot.hhdm_offset = hhdm_request.response->offset;
    g_boot.memmap = memmap_request.response;
    g_boot.mp = mp_request.response;
    if (tsc_request.response) g_boot.tsc_hz = tsc_request.response->frequency;
    if (rsdp_request.response) g_boot.rsdp = rsdp_request.response->address;
    if (framebuffer_request.response && framebuffer_request.response->framebuffer_count)
        g_boot.framebuffer = framebuffer_request.response->framebuffers[0];
    if (bootloader_request.response) {
        g_boot.bootloader_name = bootloader_request.response->name;
        g_boot.bootloader_version = bootloader_request.response->version;
    }
    for (uint64_t i = 0; i < g_boot.memmap->entry_count; i++) {
        struct limine_memmap_entry *entry = g_boot.memmap->entries[i];
        if (entry->type == LIMINE_MEMMAP_USABLE) g_boot.usable_bytes += entry->length;
    }
    return true;
}

void *phys_to_hhdm(uint64_t phys) { return (void *)(uintptr_t)(g_boot.hhdm_offset + phys); }
uint64_t hhdm_to_phys(const void *virt) { return (uint64_t)(uintptr_t)virt - g_boot.hhdm_offset; }

static bool memmap_type_hhdm(uint64_t type) {
    return type == LIMINE_MEMMAP_USABLE ||
           type == LIMINE_MEMMAP_ACPI_RECLAIMABLE ||
           type == LIMINE_MEMMAP_ACPI_NVS ||
           type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE ||
           type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES ||
           type == LIMINE_MEMMAP_FRAMEBUFFER ||
           type == LIMINE_MEMMAP_RESERVED_MAPPED;
}

bool boot_hhdm_range_valid(uint64_t phys, uint64_t length) {
    if (!g_boot.memmap || !length || length > UINT64_MAX - phys ||
        phys > UINT64_MAX - g_boot.hhdm_offset ||
        phys + length - 1U > UINT64_MAX - g_boot.hhdm_offset)
        return false;
    uint64_t end = phys + length;
    uint64_t cursor = phys;
    while (cursor < end) {
        uint64_t covered_until = cursor;
        for (uint64_t i = 0; i < g_boot.memmap->entry_count; i++) {
            const struct limine_memmap_entry *entry = g_boot.memmap->entries[i];
            if (!entry || !memmap_type_hhdm(entry->type) ||
                entry->length > UINT64_MAX - entry->base ||
                cursor < entry->base || cursor >= entry->base + entry->length)
                continue;
            uint64_t entry_end = entry->base + entry->length;
            if (entry_end > covered_until) covered_until = entry_end;
        }
        if (covered_until == cursor) return false;
        cursor = covered_until < end ? covered_until : end;
    }
    return true;
}

bool boot_hhdm_range_selftest(void) {
    if (boot_hhdm_range_valid(UINT64_MAX - 7U, 16U) ||
        boot_hhdm_range_valid(0, 0))
        return false;
    for (uint64_t i = 0; i < g_boot.memmap->entry_count; i++) {
        const struct limine_memmap_entry *entry = g_boot.memmap->entries[i];
        if (!entry || !memmap_type_hhdm(entry->type) || !entry->length)
            continue;
        return boot_hhdm_range_valid(entry->base, 1U) &&
               boot_hhdm_range_valid(entry->base,
                                     entry->length < PAGE_SIZE
                                         ? entry->length : PAGE_SIZE);
    }
    return false;
}
