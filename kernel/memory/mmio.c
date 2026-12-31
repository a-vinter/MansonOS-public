#include <manson/mmio.h>
#include <manson/vmm.h>
#include <manson/pmm.h>
#include <manson/boot.h>
#include <manson/spinlock.h>
#include <manson/interrupt.h>

#define MMIO_ARENA_BASE 0xffffffd000000000ULL
#define MMIO_ARENA_SIZE (64ULL * MiB)
#define MMIO_ARENA_PAGES (MMIO_ARENA_SIZE / PAGE_SIZE)
#define MMIO_BITMAP_WORDS (MMIO_ARENA_PAGES / 64U)

static spinlock_t mmio_lock = SPINLOCK_INIT;
static uint64_t mmio_bitmap[MMIO_BITMAP_WORDS];
static uint32_t mmio_generation[MMIO_ARENA_PAGES];

static bool slot_used(uint32_t slot) {
    return (mmio_bitmap[slot >> 6] & BIT(slot & 63U)) != 0;
}

static void slot_set(uint32_t slot) {
    mmio_bitmap[slot >> 6] |= BIT(slot & 63U);
}

static void slot_clear(uint32_t slot) {
    mmio_bitmap[slot >> 6] &= ~BIT(slot & 63U);
}

static bool find_run(uint32_t pages, uint32_t *first) {
    uint32_t run = 0;
    for (uint32_t slot = 0; slot < MMIO_ARENA_PAGES; slot++) {
        if (slot_used(slot)) {
            run = 0;
            continue;
        }
        if (++run == pages) {
            *first = slot + 1U - pages;
            return true;
        }
    }
    return false;
}

static bool mmio_map_with_flags(uint64_t phys, size_t length,
                                struct mmio_region *region, uint64_t flags) {
    if (!region || region->active || !length) return false;
    uint64_t offset = phys & (PAGE_SIZE - 1U);
    if ((uint64_t)length > UINT64_MAX - offset) return false;
    uint64_t span = offset + (uint64_t)length;
    if (span > MMIO_ARENA_SIZE || span > UINT64_MAX - (PAGE_SIZE - 1U))
        return false;
    uint32_t pages = (uint32_t)(ALIGN_UP(span, PAGE_SIZE) / PAGE_SIZE);
    uint64_t aligned_phys = ALIGN_DOWN(phys, PAGE_SIZE);
    if (aligned_phys > UINT64_MAX - (uint64_t)(pages - 1U) * PAGE_SIZE)
        return false;

    spin_lock(&mmio_lock);
    uint32_t first;
    if (!find_run(pages, &first)) {
        spin_unlock(&mmio_lock);
        return false;
    }

    uintptr_t mapped = MMIO_ARENA_BASE + (uint64_t)first * PAGE_SIZE;
    uint32_t done = 0;
    while (done < pages &&
           vmm_map4k(mapped + (uint64_t)done * PAGE_SIZE,
                     aligned_phys + (uint64_t)done * PAGE_SIZE,
                     flags))
        done++;
    if (done != pages) {
        while (done) {
            done--;
            if (!vmm_unmap(mapped + (uint64_t)done * PAGE_SIZE))
                panic("MMIO rollback lost mapping slot=%u", first + done);
        }
        spin_unlock(&mmio_lock);
        return false;
    }

    for (uint32_t i = 0; i < pages; i++) slot_set(first + i);
    uint32_t generation = ++mmio_generation[first];
    if (!generation) generation = ++mmio_generation[first];
    *region = (struct mmio_region) {
        .base = (volatile uint8_t *)(mapped + offset),
        .phys = phys,
        .length = length,
        .first_slot = first,
        .page_count = pages,
        .generation = generation,
        .active = true,
    };
    spin_unlock(&mmio_lock);
    return true;
}

bool mmio_map(uint64_t phys, size_t length, struct mmio_region *region) {
    /* PCD+PWT selects UC with the architectural reset PAT layout used by the
     * current q35 target.  PAT ownership is tracked as real-hardware debt. */
    return mmio_map_with_flags(phys, length, region,
                               VMM_WRITE | VMM_PWT | VMM_PCD | VMM_NX |
                               VMM_GLOBAL);
}

bool mmio_unmap(struct mmio_region *region) {
    if (!region || !region->active || !region->page_count ||
        region->first_slot >= MMIO_ARENA_PAGES ||
        region->page_count > MMIO_ARENA_PAGES - region->first_slot)
        return false;

    spin_lock(&mmio_lock);
    uint32_t first = region->first_slot;
    if (mmio_generation[first] != region->generation) {
        spin_unlock(&mmio_lock);
        return false;
    }
    for (uint32_t i = 0; i < region->page_count; i++) {
        if (!slot_used(first + i)) {
            spin_unlock(&mmio_lock);
            return false;
        }
    }

    uintptr_t mapped = MMIO_ARENA_BASE + (uint64_t)first * PAGE_SIZE;
    for (uint32_t i = 0; i < region->page_count; i++) {
        if (!vmm_unmap(mapped + (uint64_t)i * PAGE_SIZE))
            panic("MMIO release lost mapping slot=%u", first + i);
        slot_clear(first + i);
    }
    region->active = false;
    region->base = NULL;
    spin_unlock(&mmio_lock);
    return true;
}

volatile void *mmio_region_ptr(const struct mmio_region *region, size_t offset,
                               size_t width) {
    if (!region || !region->active || !width || offset > region->length ||
        width > region->length - offset)
        return NULL;
    return region->base + offset;
}

bool mmio_selftest(void) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) return false;
    struct mmio_region region = {0};
    /* Test the arena through the existing WB RAM mapping, avoiding conflicting
     * WB/UC aliases.  Public device mappings always take the UC path above. */
    bool ok = mmio_map_with_flags(phys + 3, 16, &region,
                                  VMM_WRITE | VMM_NX | VMM_GLOBAL);
    volatile void *word = ok ? mmio_region_ptr(&region, 5, sizeof(uint64_t)) : NULL;
    if (word) {
        mmio_write64(word, 0x4d4d494f54455354ULL);
        ok = mmio_read64(word) == 0x4d4d494f54455354ULL &&
             *(volatile uint64_t *)((uint8_t *)phys_to_hhdm(phys) + 8) ==
                 0x4d4d494f54455354ULL;
    } else {
        ok = false;
    }
    ok = mmio_unmap(&region) && !mmio_unmap(&region) && ok;
    pmm_free_page(phys);
    return ok;
}
