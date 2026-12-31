#ifndef MANSON_BOOT_H
#define MANSON_BOOT_H

#include <manson/types.h>
struct limine_memmap_response;
struct limine_mp_response;
struct limine_framebuffer;

struct boot_info {
    uint64_t hhdm_offset;
    uint64_t tsc_hz;
    uint64_t usable_bytes;
    struct limine_memmap_response *memmap;
    struct limine_mp_response *mp;
    struct limine_framebuffer *framebuffer;
    void *rsdp;
    const char *bootloader_name;
    const char *bootloader_version;
};

extern struct boot_info g_boot;
bool boot_collect(void);
void *phys_to_hhdm(uint64_t phys);
uint64_t hhdm_to_phys(const void *virt);
bool boot_hhdm_range_valid(uint64_t phys, uint64_t length);
bool boot_hhdm_range_selftest(void);

#endif
