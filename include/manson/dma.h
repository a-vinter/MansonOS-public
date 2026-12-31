#ifndef MANSON_DMA_H
#define MANSON_DMA_H

#include <manson/types.h>

/* VM-first coherent DMA allocation.  device_addr is intentionally distinct
 * from phys so a later IOMMU backend does not change driver-facing ownership. */
struct dma_allocation {
    void *cpu_addr;
    uint64_t device_addr;
    uint64_t phys;
    size_t length;
    uint32_t page_count;
    bool active;
};

bool dma_alloc_coherent(size_t length, size_t alignment, uint64_t dma_mask,
                        struct dma_allocation *allocation);
bool dma_free_coherent(struct dma_allocation *allocation);
bool dma_selftest(void);

static inline void dma_wmb(void) {
    atomic_thread_fence(memory_order_release);
}

static inline void dma_rmb(void) {
    atomic_thread_fence(memory_order_acquire);
}

static inline void dma_mb(void) {
    atomic_thread_fence(memory_order_seq_cst);
}

#endif
