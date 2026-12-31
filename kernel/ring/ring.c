#include <manson/ring.h>
#include <manson/cpu.h>

static bool power_of_two(uint32_t n) { return n >= 2 && (n & (n - 1)) == 0; }

void spsc_init(struct spsc_ring *ring, void **storage, uint32_t capacity) {
    atomic_init(&ring->head, 0);
    atomic_init(&ring->tail, 0);
    ring->mask = power_of_two(capacity) ? capacity - 1 : 0;
    ring->slots = storage;
}

bool spsc_push(struct spsc_ring *ring, void *value) {
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
    if (head - tail > ring->mask) return false;
    ring->slots[head & ring->mask] = value;
    atomic_store_explicit(&ring->head, head + 1, memory_order_release);
    return true;
}

bool spsc_pop(struct spsc_ring *ring, void **value) {
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_acquire);
    if (tail == head) return false;
    *value = ring->slots[tail & ring->mask];
    atomic_store_explicit(&ring->tail, tail + 1, memory_order_release);
    return true;
}

size_t spsc_push_batch(struct spsc_ring *ring, void *const *values, size_t count) {
    if (!count) return 0;
    if (count == 1) return spsc_push(ring, values[0]) ? 1 : 0;

    uint64_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
    uint64_t used = head - tail;
    if (used > ring->mask) return 0;

    uint64_t free = (uint64_t)ring->mask + 1 - used;
    size_t n = count;
    if ((uint64_t)n > free) n = (size_t)free;

    for (size_t i = 0; i < n; i++)
        ring->slots[(head + i) & ring->mask] = values[i];
    atomic_store_explicit(&ring->head, head + n, memory_order_release);
    return n;
}

size_t spsc_pop_batch(struct spsc_ring *ring, void **values, size_t count) {
    if (!count) return 0;
    if (count == 1) return spsc_pop(ring, &values[0]) ? 1 : 0;

    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_acquire);
    uint64_t available = head - tail;
    if (!available) return 0;

    size_t n = count;
    if ((uint64_t)n > available) n = (size_t)available;

    for (size_t i = 0; i < n; i++)
        values[i] = ring->slots[(tail + i) & ring->mask];
    atomic_store_explicit(&ring->tail, tail + n, memory_order_release);
    return n;
}

void mpmc_init(struct mpmc_ring *ring, struct mpmc_slot *storage, uint32_t capacity) {
    atomic_init(&ring->enqueue_pos, 0);
    atomic_init(&ring->dequeue_pos, 0);
    ring->mask = power_of_two(capacity) ? capacity - 1 : 0;
    ring->slots = storage;
    for (uint32_t i = 0; i < capacity; i++) atomic_init(&storage[i].sequence, i);
}

bool mpmc_push(struct mpmc_ring *ring, void *value) {
    uint64_t pos = atomic_load_explicit(&ring->enqueue_pos, memory_order_relaxed);
    for (;;) {
        struct mpmc_slot *slot = &ring->slots[pos & ring->mask];
        uint64_t seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);
        intptr_t diff = (intptr_t)seq - (intptr_t)pos;
        if (diff == 0) {
            if (atomic_compare_exchange_weak_explicit(&ring->enqueue_pos, &pos, pos + 1,
                    memory_order_relaxed, memory_order_relaxed)) {
                slot->value = value;
                atomic_store_explicit(&slot->sequence, pos + 1, memory_order_release);
                return true;
            }
        } else if (diff < 0) return false;
        else pos = atomic_load_explicit(&ring->enqueue_pos, memory_order_relaxed);
    }
}

bool mpmc_pop(struct mpmc_ring *ring, void **value) {
    uint64_t pos = atomic_load_explicit(&ring->dequeue_pos, memory_order_relaxed);
    for (;;) {
        struct mpmc_slot *slot = &ring->slots[pos & ring->mask];
        uint64_t seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);
        intptr_t diff = (intptr_t)seq - (intptr_t)(pos + 1);
        if (diff == 0) {
            if (atomic_compare_exchange_weak_explicit(&ring->dequeue_pos, &pos, pos + 1,
                    memory_order_relaxed, memory_order_relaxed)) {
                *value = slot->value;
                atomic_store_explicit(&slot->sequence, pos + ring->mask + 1,
                                      memory_order_release);
                return true;
            }
        } else if (diff < 0) return false;
        else pos = atomic_load_explicit(&ring->dequeue_pos, memory_order_relaxed);
    }
}

bool ring_selftest(void) {
    void *storage[8];
    struct spsc_ring ring;
    spsc_init(&ring, storage, ARRAY_LEN(storage));
    for (uintptr_t i = 1; i <= 8; i++) if (!spsc_push(&ring, (void *)i)) return false;
    if (spsc_push(&ring, (void *)9)) return false;
    for (uintptr_t i = 1; i <= 4; i++) { void *v; if (!spsc_pop(&ring, &v) || v != (void *)i) return false; }
    for (uintptr_t i = 9; i <= 12; i++) if (!spsc_push(&ring, (void *)i)) return false;
    for (uintptr_t i = 5; i <= 12; i++) { void *v; if (!spsc_pop(&ring, &v) || v != (void *)i) return false; }
    void *v;
    if (spsc_pop(&ring, &v)) return false;

    /* Exercise bulk partial-fill and wraparound semantics independently of the
     * scalar helpers. */
    void *input[10], *output[8];
    for (uintptr_t i = 0; i < ARRAY_LEN(input); i++)
        input[i] = (void *)(i + 1);

    spsc_init(&ring, storage, ARRAY_LEN(storage));
    if (spsc_push_batch(&ring, input, ARRAY_LEN(input)) != ARRAY_LEN(storage))
        return false;
    if (spsc_pop_batch(&ring, output, 3) != 3)
        return false;
    for (uintptr_t i = 0; i < 3; i++)
        if (output[i] != (void *)(i + 1)) return false;

    void *wrapped[5] = { (void *)9, (void *)10, (void *)11, (void *)12, (void *)13 };
    if (spsc_push_batch(&ring, wrapped, ARRAY_LEN(wrapped)) != 3)
        return false;
    if (spsc_pop_batch(&ring, output, ARRAY_LEN(output)) != ARRAY_LEN(output))
        return false;
    for (uintptr_t i = 0; i < ARRAY_LEN(output); i++)
        if (output[i] != (void *)(i + 4)) return false;

    return spsc_pop_batch(&ring, output, 1) == 0;
}

bool mpmc_selftest(void) {
    struct mpmc_slot storage[8];
    struct mpmc_ring ring;
    mpmc_init(&ring, storage, ARRAY_LEN(storage));
    for (uintptr_t i = 1; i <= 8; i++) if (!mpmc_push(&ring, (void *)i)) return false;
    if (mpmc_push(&ring, (void *)9)) return false;
    for (uintptr_t i = 1; i <= 4; i++) {
        void *value;
        if (!mpmc_pop(&ring, &value) || value != (void *)i) return false;
    }
    for (uintptr_t i = 9; i <= 12; i++) if (!mpmc_push(&ring, (void *)i)) return false;
    for (uintptr_t i = 5; i <= 12; i++) {
        void *value;
        if (!mpmc_pop(&ring, &value) || value != (void *)i) return false;
    }
    void *value;
    return !mpmc_pop(&ring, &value);
}
