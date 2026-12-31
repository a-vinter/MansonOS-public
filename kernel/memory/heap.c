#include <manson/heap.h>
#include <manson/pmm.h>
#include <manson/boot.h>
#include <manson/cpu.h>
#include <manson/string.h>
#include <manson/interrupt.h>
#include <manson/log.h>

enum { HEAP_MAGIC_ALLOC = 0x4d414c43, HEAP_MAGIC_FREE = 0x46524545,
       HEAP_MAGIC_REMOTE = 0x52454d54 };
static const uint16_t class_sizes[8] = { 16, 32, 64, 128, 256, 512, 1024, 2048 };

struct object_header {
    struct object_header *next;
    uint32_t magic;
    uint16_t class_index;
    uint16_t owner_cpu;
};

static int class_for(size_t size) {
    for (int i = 0; i < 8; i++) if (size <= class_sizes[i]) return i;
    return -1;
}

void heap_init_cpu(uint32_t cpu) {
    struct heap_local_cache *heap = &g_cpus[cpu].heap;
    for (size_t i = 0; i < ARRAY_LEN(heap->free_lists); i++) {
        heap->free_lists[i] = NULL;
        heap->counts[i] = 0;
    }
    atomic_init(&heap->remote_head, NULL);
}

static void local_push(struct heap_local_cache *heap, struct object_header *h) {
    unsigned idx = h->class_index;
    h->next = heap->free_lists[idx];
    heap->free_lists[idx] = h;
    heap->counts[idx]++;
}

static void drain_remote(struct cpu_local *cpu) {
    /* Remote frees are uncommon for CPU-owned objects.  Avoid an unconditional
     * locked exchange in every local allocation; a producer racing this empty
     * probe remains queued for the next allocation, exactly as if it arrived
     * immediately after the exchange below. */
    if (!atomic_load_explicit(&cpu->heap.remote_head, memory_order_relaxed))
        return;
    struct object_header *head = atomic_exchange_explicit(&cpu->heap.remote_head, NULL,
                                                           memory_order_acquire);
    while (head) {
        struct object_header *next = head->next;
        if (head->magic != HEAP_MAGIC_REMOTE) panic("heap remote queue corruption");
        head->magic = HEAP_MAGIC_FREE;
        local_push(&cpu->heap, head);
        head = next;
    }
}

static bool refill_class(struct cpu_local *cpu, unsigned idx) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) return false;
    uint8_t *page = phys_to_hhdm(phys);
    memset(page, 0, PAGE_SIZE);
    size_t stride = ALIGN_UP(sizeof(struct object_header) + class_sizes[idx], 16);
    size_t count = PAGE_SIZE / stride;
    for (size_t i = 0; i < count; i++) {
        struct object_header *h = (void *)(page + i * stride);
        h->magic = HEAP_MAGIC_FREE;
        h->class_index = (uint16_t)idx;
        h->owner_cpu = (uint16_t)cpu->id;
        local_push(&cpu->heap, h);
    }
    return true;
}

void *kalloc(size_t size) {
    int idx = class_for(size ? size : 1);
    if (idx < 0) panic("kalloc unsupported size=%llu", (unsigned long long)size);
    struct cpu_local *cpu = cpu_current();
    drain_remote(cpu);
    struct object_header *h = cpu->heap.free_lists[idx];
    if (!h && (!refill_class(cpu, (unsigned)idx) || !(h = cpu->heap.free_lists[idx]))) return NULL;
    cpu->heap.free_lists[idx] = h->next;
    cpu->heap.counts[idx]--;
    if (h->magic != HEAP_MAGIC_FREE) panic("heap freelist corruption");
    h->magic = HEAP_MAGIC_ALLOC;
    h->next = NULL;
    cpu->stats.heap_allocs++;
    return h + 1;
}

void kfree(void *ptr) {
    if (!ptr) return;
    struct object_header *h = (struct object_header *)ptr - 1;
    if (h->magic != HEAP_MAGIC_ALLOC) panic("heap double/invalid free ptr=%p magic=%x", ptr, h->magic);
    struct cpu_local *cpu = cpu_current();
    cpu->stats.heap_frees++;
    if (h->owner_cpu == cpu->id) {
        h->magic = HEAP_MAGIC_FREE;
        local_push(&cpu->heap, h);
        return;
    }
    if (h->owner_cpu >= g_cpu_count) panic("heap invalid owner=%u", h->owner_cpu);
    h->magic = HEAP_MAGIC_REMOTE;
    struct heap_local_cache *owner = &g_cpus[h->owner_cpu].heap;
    void *old = atomic_load_explicit(&owner->remote_head, memory_order_relaxed);
    do { h->next = old; }
    while (!atomic_compare_exchange_weak_explicit(&owner->remote_head, &old, h,
            memory_order_release, memory_order_relaxed));
    cpu->stats.heap_remote_frees++;
}

bool heap_selftest(void) {
    void *ptrs[8];
    for (size_t i = 0; i < ARRAY_LEN(ptrs); i++) {
        ptrs[i] = kalloc(class_sizes[i]);
        if (!ptrs[i]) return false;
        memset(ptrs[i], (int)(i + 1), class_sizes[i]);
    }
    for (size_t i = 0; i < ARRAY_LEN(ptrs); i++) {
        uint8_t *p = ptrs[i];
        if (p[0] != i + 1 || p[class_sizes[i] - 1] != i + 1) return false;
        kfree(ptrs[i]);
    }
    return true;
}

void heap_print_stats(void) {
    struct cpu_local *cpu = cpu_current();
    KINFO("heap", "cpu=%u alloc=%llu free=%llu remote_free=%llu",
          cpu->id, (unsigned long long)cpu->stats.heap_allocs,
          (unsigned long long)cpu->stats.heap_frees,
          (unsigned long long)cpu->stats.heap_remote_frees);
}
