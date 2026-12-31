#include <manson/dma.h>
#include <manson/pmm.h>
#include <manson/boot.h>
#include <manson/string.h>

bool dma_alloc_coherent(size_t length, size_t alignment, uint64_t dma_mask,
                        struct dma_allocation *allocation) {
    if (!allocation || allocation->active || !length || !alignment ||
        (alignment & (alignment - 1U)) || alignment > UINT32_MAX * PAGE_SIZE ||
        length > UINT32_MAX * PAGE_SIZE ||
        length > SIZE_MAX - (PAGE_SIZE - 1U))
        return false;

    uint32_t pages = (uint32_t)(ALIGN_UP(length, PAGE_SIZE) / PAGE_SIZE);
    uint32_t align_pages = alignment <= PAGE_SIZE
        ? 1U : (uint32_t)(alignment / PAGE_SIZE);
    if (alignment > PAGE_SIZE && (alignment & (PAGE_SIZE - 1U))) return false;

    uint64_t phys = pmm_alloc_contiguous(pages, align_pages, dma_mask);
    if (!phys) return false;
    uint64_t allocated_bytes = (uint64_t)pages * PAGE_SIZE;
    if (phys > dma_mask || allocated_bytes - 1U > dma_mask - phys) {
        pmm_free_contiguous(phys, pages);
        return false;
    }

    void *cpu_addr = phys_to_hhdm(phys);
    memset(cpu_addr, 0, (size_t)allocated_bytes);
    *allocation = (struct dma_allocation) {
        .cpu_addr = cpu_addr,
        .device_addr = phys,
        .phys = phys,
        .length = length,
        .page_count = pages,
        .active = true,
    };
    return true;
}

bool dma_free_coherent(struct dma_allocation *allocation) {
    if (!allocation || !allocation->active || !allocation->phys ||
        !allocation->page_count)
        return false;
    pmm_free_contiguous(allocation->phys, allocation->page_count);
    allocation->active = false;
    allocation->cpu_addr = NULL;
    allocation->device_addr = 0;
    allocation->phys = 0;
    return true;
}

bool dma_selftest(void) {
    struct dma_allocation allocation = {0};
    size_t length = 2U * PAGE_SIZE - 17U;
    if (!dma_alloc_coherent(length, 2U * PAGE_SIZE, UINT32_MAX, &allocation))
        return false;
    bool zeroed = true;
    uint8_t *bytes = allocation.cpu_addr;
    for (size_t i = 0; i < length; i++) {
        if (bytes[i]) {
            zeroed = false;
            break;
        }
    }
    bytes[0] = 0x4d;
    bytes[length - 1U] = 0x53;
    dma_wmb();
    dma_rmb();
    bool ok = zeroed && allocation.device_addr == allocation.phys &&
              !(allocation.phys & (2U * PAGE_SIZE - 1U)) &&
              allocation.phys + allocation.page_count * PAGE_SIZE - 1U <=
                  UINT32_MAX &&
              bytes[0] == 0x4d && bytes[length - 1U] == 0x53 &&
              dma_free_coherent(&allocation) &&
              !dma_free_coherent(&allocation);

    struct dma_allocation invalid = {0};
    return ok && !dma_alloc_coherent(0, PAGE_SIZE, UINT64_MAX, &invalid) &&
           !dma_alloc_coherent(PAGE_SIZE, 3U * PAGE_SIZE, UINT64_MAX,
                               &invalid) &&
           !dma_alloc_coherent(PAGE_SIZE, PAGE_SIZE, PAGE_SIZE - 1U,
                               &invalid);
}
