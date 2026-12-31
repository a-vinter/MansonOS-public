#ifndef MANSON_MMIO_H
#define MANSON_MMIO_H

#include <manson/types.h>

/* A bounded kernel VA mapping.  The handle, rather than the returned pointer,
 * owns the mapping.  Drivers must release it before releasing the PCI BAR. */
struct mmio_region {
    volatile uint8_t *base;
    uint64_t phys;
    size_t length;
    uint32_t first_slot;
    uint32_t page_count;
    uint32_t generation;
    bool active;
};

bool mmio_map(uint64_t phys, size_t length, struct mmio_region *region);
bool mmio_unmap(struct mmio_region *region);
volatile void *mmio_region_ptr(const struct mmio_region *region, size_t offset,
                               size_t width);
bool mmio_selftest(void);

/* x86 UC device memory is strongly ordered.  Compiler fences keep ordinary
 * memory accesses from moving across an MMIO transaction.  DMA ownership
 * transitions still require the separate DMA barrier API. */
static inline uint8_t mmio_read8(const volatile void *address) {
    atomic_signal_fence(memory_order_seq_cst);
    uint8_t value = *(const volatile uint8_t *)address;
    atomic_signal_fence(memory_order_seq_cst);
    return value;
}

static inline uint16_t mmio_read16(const volatile void *address) {
    atomic_signal_fence(memory_order_seq_cst);
    uint16_t value = *(const volatile uint16_t *)address;
    atomic_signal_fence(memory_order_seq_cst);
    return value;
}

static inline uint32_t mmio_read32(const volatile void *address) {
    atomic_signal_fence(memory_order_seq_cst);
    uint32_t value = *(const volatile uint32_t *)address;
    atomic_signal_fence(memory_order_seq_cst);
    return value;
}

static inline uint64_t mmio_read64(const volatile void *address) {
    atomic_signal_fence(memory_order_seq_cst);
    uint64_t value = *(const volatile uint64_t *)address;
    atomic_signal_fence(memory_order_seq_cst);
    return value;
}

static inline void mmio_write8(volatile void *address, uint8_t value) {
    atomic_signal_fence(memory_order_seq_cst);
    *(volatile uint8_t *)address = value;
    atomic_signal_fence(memory_order_seq_cst);
}

static inline void mmio_write16(volatile void *address, uint16_t value) {
    atomic_signal_fence(memory_order_seq_cst);
    *(volatile uint16_t *)address = value;
    atomic_signal_fence(memory_order_seq_cst);
}

static inline void mmio_write32(volatile void *address, uint32_t value) {
    atomic_signal_fence(memory_order_seq_cst);
    *(volatile uint32_t *)address = value;
    atomic_signal_fence(memory_order_seq_cst);
}

static inline void mmio_write64(volatile void *address, uint64_t value) {
    atomic_signal_fence(memory_order_seq_cst);
    *(volatile uint64_t *)address = value;
    atomic_signal_fence(memory_order_seq_cst);
}

#endif
