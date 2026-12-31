#ifndef MANSON_PMM_H
#define MANSON_PMM_H

#include <manson/types.h>
struct limine_memmap_response;

bool pmm_init(struct limine_memmap_response *memmap);
uint64_t pmm_alloc_page(void);
void pmm_free_page(uint64_t phys);
uint64_t pmm_alloc_contiguous(uint32_t page_count, uint32_t align_pages,
                              uint64_t max_address);
void pmm_free_contiguous(uint64_t phys, uint32_t page_count);
uint64_t pmm_total_pages(void);
uint64_t pmm_free_pages(void);
bool pmm_selftest(void);
void pmm_print_stats(void);

#endif
