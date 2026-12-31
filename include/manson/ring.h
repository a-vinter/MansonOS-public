#ifndef MANSON_RING_H
#define MANSON_RING_H

#include <manson/types.h>
#include <manson/compiler.h>

struct spsc_ring {
    ALIGNED(CACHE_LINE) _Atomic uint64_t head;
    ALIGNED(CACHE_LINE) _Atomic uint64_t tail;
    uint32_t mask;
    void **slots;
};

void spsc_init(struct spsc_ring *ring, void **storage, uint32_t capacity);
bool spsc_push(struct spsc_ring *ring, void *value);
bool spsc_pop(struct spsc_ring *ring, void **value);
size_t spsc_push_batch(struct spsc_ring *ring, void *const *values, size_t count);
size_t spsc_pop_batch(struct spsc_ring *ring, void **values, size_t count);

struct mpmc_slot {
    _Atomic uint64_t sequence;
    void *value;
};

struct mpmc_ring {
    ALIGNED(CACHE_LINE) _Atomic uint64_t enqueue_pos;
    ALIGNED(CACHE_LINE) _Atomic uint64_t dequeue_pos;
    uint32_t mask;
    struct mpmc_slot *slots;
};

void mpmc_init(struct mpmc_ring *ring, struct mpmc_slot *storage,
               uint32_t capacity);
bool mpmc_push(struct mpmc_ring *ring, void *value);
bool mpmc_pop(struct mpmc_ring *ring, void **value);
bool ring_selftest(void);
bool mpmc_selftest(void);

#endif
