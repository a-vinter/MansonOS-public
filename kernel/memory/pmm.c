#include <limine.h>
#include <manson/pmm.h>
#include <manson/config.h>
#include <manson/cpu.h>
#include <manson/spinlock.h>
#include <manson/log.h>
#include <manson/interrupt.h>
#include <manson/boot.h>
#include <manson/print.h>

enum page_state { PAGE_RESERVED, PAGE_FREE, PAGE_ALLOCATED, PAGE_LOCAL_FREE };

#define PAGE_STATE_BITS 2U
#define PAGE_STATES_PER_BYTE (8U / PAGE_STATE_BITS)
#define PAGE_STATE_MASK ((1U << PAGE_STATE_BITS) - 1U)

static _Atomic uint8_t *states;
static uint64_t state_bytes;
static uint64_t metadata_first_page;
static uint64_t metadata_pages;
static uint64_t max_page;
static uint64_t usable_pages;
static uint64_t scan_cursor;
static spinlock_t backing_lock = SPINLOCK_INIT;

static bool usable_page_range(const struct limine_memmap_entry *entry,
                              uint64_t *first_page, uint64_t *end_page) {
    if (!entry || entry->type != LIMINE_MEMMAP_USABLE || !entry->length)
        return false;
    if (entry->base > UINT64_MAX - (PAGE_SIZE - 1) ||
        entry->length > UINT64_MAX - entry->base)
        return false;

    uint64_t first = ALIGN_UP(entry->base, PAGE_SIZE);
    uint64_t end = ALIGN_DOWN(entry->base + entry->length, PAGE_SIZE);
    if (first >= end) return false;
    *first_page = first / PAGE_SIZE;
    *end_page = end / PAGE_SIZE;
    return true;
}

static uint8_t state_load(uint64_t page) {
    uint64_t byte = page / PAGE_STATES_PER_BYTE;
    uint32_t shift = (uint32_t)(page % PAGE_STATES_PER_BYTE) * PAGE_STATE_BITS;
    uint8_t value = atomic_load_explicit(&states[byte], memory_order_relaxed);
    return (uint8_t)((value >> shift) & PAGE_STATE_MASK);
}

static bool state_change(uint64_t page, uint8_t from, uint8_t to) {
    uint64_t byte = page / PAGE_STATES_PER_BYTE;
    uint32_t shift = (uint32_t)(page % PAGE_STATES_PER_BYTE) * PAGE_STATE_BITS;
    uint8_t mask = (uint8_t)(PAGE_STATE_MASK << shift);
    uint8_t old = atomic_load_explicit(&states[byte], memory_order_relaxed);

    for (;;) {
        if (((old & mask) >> shift) != from) return false;
        uint8_t desired = (uint8_t)((old & (uint8_t)~mask) | ((to << shift) & mask));
        if (atomic_compare_exchange_weak_explicit(&states[byte], &old, desired,
                                                   memory_order_acq_rel,
                                                   memory_order_relaxed))
            return true;
    }
}

static bool state_init_free(uint64_t page) {
    uint64_t byte = page / PAGE_STATES_PER_BYTE;
    uint32_t shift = (uint32_t)(page % PAGE_STATES_PER_BYTE) * PAGE_STATE_BITS;
    uint8_t old = atomic_fetch_or_explicit(&states[byte],
                                            (uint8_t)(PAGE_FREE << shift),
                                            memory_order_relaxed);
    return ((old >> shift) & PAGE_STATE_MASK) == PAGE_RESERVED;
}

bool pmm_init(struct limine_memmap_response *memmap) {
    if (!memmap) return false;

    max_page = usable_pages = scan_cursor = 0;
    state_bytes = metadata_first_page = metadata_pages = 0;

    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        uint64_t first, end;
        if (!usable_page_range(memmap->entries[i], &first, &end)) continue;
        if (end > max_page) max_page = end;
    }
    if (!max_page) return false;

    state_bytes = max_page / PAGE_STATES_PER_BYTE;
    if (max_page % PAGE_STATES_PER_BYTE) state_bytes++;
    metadata_pages = state_bytes / PAGE_SIZE;
    if (state_bytes % PAGE_SIZE) metadata_pages++;
    if (!metadata_pages) return false;

    bool found_metadata = false;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        uint64_t first, end;
        if (!usable_page_range(memmap->entries[i], &first, &end)) continue;
        if (end - first < metadata_pages) continue;
        uint64_t candidate = end - metadata_pages;
        if (!found_metadata || candidate > metadata_first_page) {
            metadata_first_page = candidate;
            found_metadata = true;
        }
    }
    if (!found_metadata) return false;

    states = (_Atomic uint8_t *)phys_to_hhdm(metadata_first_page * PAGE_SIZE);
    for (uint64_t i = 0; i < state_bytes; i++)
        atomic_init(&states[i], 0);

    uint64_t metadata_end_page = metadata_first_page + metadata_pages;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        uint64_t first, end;
        if (!usable_page_range(memmap->entries[i], &first, &end)) continue;
        for (uint64_t page = first; page < end; page++) {
            if (page == 0 ||
                (page >= metadata_first_page && page < metadata_end_page))
                continue;
            if (state_init_free(page)) usable_pages++;
        }
    }
    if (usable_pages < 256) return false;

    scan_cursor = 1;
    KINFO("pmm", "span=%llu pages usable=%llu MiB state_bytes=%llu metadata_phys=%llx",
          (unsigned long long)max_page,
          (unsigned long long)(usable_pages * PAGE_SIZE / MiB),
          (unsigned long long)state_bytes,
          (unsigned long long)(metadata_first_page * PAGE_SIZE));
    return true;
}

static uint32_t refill(struct pmm_local_cache *cache) {
    uint32_t added = 0;
    spin_lock(&backing_lock);
    uint64_t scanned = 0;
    while (added < MANSON_PMM_REFILL_BATCH && scanned < max_page) {
        uint64_t page = scan_cursor++;
        if (scan_cursor >= max_page) scan_cursor = 1;
        scanned++;
        if (state_change(page, PAGE_FREE, PAGE_LOCAL_FREE))
            cache->pages[cache->count++] = page * PAGE_SIZE, added++;
    }
    spin_unlock(&backing_lock);
    return added;
}

uint64_t pmm_alloc_page(void) {
    struct cpu_local *cpu = cpu_current();
    struct pmm_local_cache *cache = &cpu->pmm;
    cpu->stats.pmm_allocs++;
    if (!cache->count) {
        cpu->stats.pmm_local_misses++;
        if (!refill(cache)) return 0;
        cpu->stats.pmm_refills++;
    } else cpu->stats.pmm_local_hits++;
    uint64_t phys = cache->pages[--cache->count];
    uint64_t page = phys / PAGE_SIZE;
    if (!state_change(page, PAGE_LOCAL_FREE, PAGE_ALLOCATED))
        panic("PMM corrupt allocation state page=%llu", (unsigned long long)page);
    return phys;
}

uint64_t pmm_alloc_contiguous(uint32_t page_count, uint32_t align_pages,
                              uint64_t max_address) {
    if (!page_count || !align_pages || (align_pages & (align_pages - 1U)))
        return 0;

    uint64_t limit = max_page;
    if (max_address != UINT64_MAX) {
        uint64_t address_limit = (max_address + 1U) / PAGE_SIZE;
        if (address_limit < limit) limit = address_limit;
    }
    if (limit <= 1 || page_count > limit - 1U) return 0;

    spin_lock(&backing_lock);
    uint64_t start = ALIGN_UP(1U, align_pages);
    while (start < limit && page_count <= limit - start) {
        uint32_t available = 0;
        while (available < page_count &&
               state_load(start + available) == PAGE_FREE)
            available++;
        if (available == page_count) {
            uint32_t claimed = 0;
            while (claimed < page_count &&
                   state_change(start + claimed, PAGE_FREE, PAGE_ALLOCATED))
                claimed++;
            if (claimed == page_count) {
                spin_unlock(&backing_lock);
                return start * PAGE_SIZE;
            }
            while (claimed) {
                claimed--;
                if (!state_change(start + claimed, PAGE_ALLOCATED, PAGE_FREE))
                    panic("PMM contiguous rollback corrupt page=%llu",
                          (unsigned long long)(start + claimed));
            }
        }

        uint64_t next = start + available + 1U;
        if (next > UINT64_MAX - (align_pages - 1U)) break;
        start = ALIGN_UP(next, align_pages);
    }
    spin_unlock(&backing_lock);
    return 0;
}

void pmm_free_contiguous(uint64_t phys, uint32_t page_count) {
    if (!page_count || !phys || (phys & (PAGE_SIZE - 1U)) ||
        phys / PAGE_SIZE >= max_page ||
        page_count > max_page - phys / PAGE_SIZE)
        panic("PMM invalid contiguous free phys=%llx pages=%u",
              (unsigned long long)phys, page_count);
    for (uint32_t page = 0; page < page_count; page++)
        pmm_free_page(phys + (uint64_t)page * PAGE_SIZE);
}

void pmm_free_page(uint64_t phys) {
    if (!phys || (phys & (PAGE_SIZE - 1)) || phys / PAGE_SIZE >= max_page)
        panic("PMM invalid free phys=%llx", (unsigned long long)phys);
    uint64_t page = phys / PAGE_SIZE;
    if (!state_change(page, PAGE_ALLOCATED, PAGE_LOCAL_FREE))
        panic("PMM double/cross free page=%llu state=%u", (unsigned long long)page,
              state_load(page));
    struct cpu_local *cpu = cpu_current();
    struct pmm_local_cache *cache = &cpu->pmm;
    cpu->stats.pmm_frees++;
    if (cache->count == MANSON_PMM_LOCAL_CAP) {
        spin_lock(&backing_lock);
        for (uint32_t i = 0; i < MANSON_PMM_REFILL_BATCH; i++) {
            uint64_t drain_page = cache->pages[--cache->count] / PAGE_SIZE;
            if (!state_change(drain_page, PAGE_LOCAL_FREE, PAGE_FREE))
                panic("PMM drain state corrupt page=%llu", (unsigned long long)drain_page);
        }
        spin_unlock(&backing_lock);
    }
    cache->pages[cache->count++] = phys;
}

uint64_t pmm_total_pages(void) { return usable_pages; }

uint64_t pmm_free_pages(void) {
    uint64_t free = 0;
    for (uint64_t p = 1; p < max_page; p++) {
        uint8_t state = state_load(p);
        if (state == PAGE_FREE || state == PAGE_LOCAL_FREE) free++;
    }
    return free;
}

static bool highmem_selftest(bool *tested) {
    const uint64_t first_high_page = 4ULL * GiB / PAGE_SIZE;
    *tested = false;
    if (max_page <= first_high_page) return true;

    for (uint64_t page = first_high_page; page < max_page; page++) {
        if (!state_change(page, PAGE_FREE, PAGE_ALLOCATED)) continue;
        uint64_t phys = page * PAGE_SIZE;
        volatile uint64_t *word = phys_to_hhdm(phys);
        *word = 0x4d414e534f4e504dULL;
        if (*word != 0x4d414e534f4e504dULL) {
            pmm_free_page(phys);
            return false;
        }

        pmm_free_page(phys);
        uint64_t recycled = pmm_alloc_page();
        bool ok = recycled == phys;
        if (recycled) pmm_free_page(recycled);
        *tested = true;
        return ok;
    }
    return false;
}

bool pmm_selftest(void) {
    uint64_t pages[128];
    for (size_t i = 0; i < ARRAY_LEN(pages); i++) {
        pages[i] = pmm_alloc_page();
        if (!pages[i]) return false;
        for (size_t j = 0; j < i; j++) if (pages[j] == pages[i]) return false;
    }
    for (size_t i = 0; i < ARRAY_LEN(pages); i++) pmm_free_page(pages[i]);

    bool highmem_tested;
    if (!highmem_selftest(&highmem_tested)) return false;
    kprintf("TEST-DIAG memory.pmm_range max_phys=%llx metadata_pages=%llu highmem=%s\n",
            (unsigned long long)(max_page * PAGE_SIZE),
            (unsigned long long)metadata_pages,
            highmem_tested ? "tested" : "absent");
    return true;
}

void pmm_print_stats(void) {
    KINFO("pmm", "total=%llu free=%llu used=%llu pages",
          (unsigned long long)pmm_total_pages(), (unsigned long long)pmm_free_pages(),
          (unsigned long long)(pmm_total_pages() - pmm_free_pages()));
}
