#include <manson/bench.h>
#include <manson/time.h>
#include <manson/ring.h>
#include <manson/pmm.h>
#include <manson/heap.h>
#include <manson/sched.h>
#include <manson/cpu.h>
#include <manson/print.h>
#include <manson/string.h>
#include <manson/io.h>
#include <manson/compiler.h>
#include <manson/framebuffer.h>

static uint64_t median(uint64_t *values, size_t count) {
    for (size_t i = 1; i < count; i++) {
        uint64_t v = values[i]; size_t j = i;
        while (j && values[j - 1] > v) { values[j] = values[j - 1]; j--; }
        values[j] = v;
    }
    return values[count / 2];
}

static void result(const char *name, uint64_t ops, uint64_t ticks, uint32_t batch) {
    uint64_t hundredths = ops ? ticks * 100 / ops : 0;
    uint64_t per_second = ticks ? ops * time_tsc_hz() / ticks : 0;
    kprintf("BENCH %s ops=%llu cycles=%llu cycles_per_op=%llu.%02llu ops_per_sec=%llu batch=%u\n",
            name, (unsigned long long)ops, (unsigned long long)ticks,
            (unsigned long long)(hundredths / 100), (unsigned long long)(hundredths % 100),
            (unsigned long long)per_second, batch);
}

static uint64_t ring_local_once(uint32_t batch, uint64_t ops) {
    void *storage[1024], *values[32], *out[32];
    struct spsc_ring ring; spsc_init(&ring, storage, ARRAY_LEN(storage));
    for (uint32_t i = 0; i < batch; i++) values[i] = (void *)(uintptr_t)(i + 1);
    uint64_t start = cycles_begin(), completed = 0;
    while (completed < ops) {
        size_t n = batch;
        if (n > ops - completed) n = (size_t)(ops - completed);
        if (spsc_push_batch(&ring, values, n) != n) return UINT64_MAX;
        if (spsc_pop_batch(&ring, out, n) != n) return UINT64_MAX;
        completed += n;
    }
    BARRIER();
    return cycles_end() - start;
}

struct cross_state {
    struct spsc_ring ring;
    void *storage[1024];
    _Atomic bool start, done;
    uint64_t ops;
    uint32_t batch;
    volatile uintptr_t sink;
};
static struct cross_state cross;

static void ring_consumer(void *unused) {
    (void)unused;
    void *items[32]; uint64_t consumed = 0;
    while (!atomic_load_explicit(&cross.start, memory_order_acquire)) cpu_pause();
    while (consumed < cross.ops) {
        size_t want = cross.batch;
        if (want > cross.ops - consumed) want = (size_t)(cross.ops - consumed);
        size_t got = spsc_pop_batch(&cross.ring, items, want);
        if (!got) { cpu_pause(); continue; }
        cross.sink ^= (uintptr_t)items[got - 1];
        consumed += got;
    }
    atomic_store_explicit(&cross.done, true, memory_order_release);
}

static uint64_t ring_cross_once(uint32_t batch, uint64_t ops) {
    spsc_init(&cross.ring, cross.storage, ARRAY_LEN(cross.storage));
    atomic_store_explicit(&cross.start, false, memory_order_relaxed);
    atomic_store_explicit(&cross.done, false, memory_order_relaxed);
    cross.ops = ops; cross.batch = batch; cross.sink = 0;
    if (!kthread_create("ring-consumer", ring_consumer, NULL, 1, BIT(1), 1, LATENCY_NORMAL)) return UINT64_MAX;
    atomic_store_explicit(&cross.start, true, memory_order_release);
    void *items[32]; for (uint32_t i = 0; i < batch; i++) items[i] = (void *)(uintptr_t)(i + 1);
    uint64_t produced = 0, start = cycles_begin();
    while (produced < ops) {
        size_t want = batch;
        if (want > ops - produced) want = (size_t)(ops - produced);
        size_t sent = spsc_push_batch(&cross.ring, items, want);
        if (!sent) { cpu_pause(); continue; }
        produced += sent;
    }
    while (!atomic_load_explicit(&cross.done, memory_order_acquire)) cpu_pause();
    return cycles_end() - start;
}

void bench_ring(void) {
    const uint64_t ops = 200000;
    const uint32_t batches[] = {1, 8, 32};
    for (size_t b = 0; b < ARRAY_LEN(batches); b++) {
        (void)ring_local_once(batches[b], 4096);
        uint64_t samples[7];
        for (size_t i = 0; i < ARRAY_LEN(samples); i++) samples[i] = ring_local_once(batches[b], ops);
        result("ring.same_cpu", ops, median(samples, ARRAY_LEN(samples)), batches[b]);
        cpu_current()->stats.ring_ops += ops;
    }
    if (g_cpu_count > 1) for (size_t b = 0; b < ARRAY_LEN(batches); b++) {
        uint64_t samples[3];
        for (size_t i = 0; i < ARRAY_LEN(samples); i++) samples[i] = ring_cross_once(batches[b], ops);
        result("ring.cross_cpu", ops, median(samples, ARRAY_LEN(samples)), batches[b]);
        cpu_current()->stats.ring_ops += ops;
    }
}

void bench_pmm(void) {
    const uint64_t ops = 50000;
    for (uint64_t i = 0; i < 1024; i++) { uint64_t p = pmm_alloc_page(); pmm_free_page(p); }
    struct cpu_stats *stats = &cpu_current()->stats;
    uint64_t hits_before = stats->pmm_local_hits;
    uint64_t misses_before = stats->pmm_local_misses;
    uint64_t refills_before = stats->pmm_refills;
    uint64_t samples[7];
    for (size_t s = 0; s < ARRAY_LEN(samples); s++) {
        uint64_t start = cycles_begin();
        for (uint64_t i = 0; i < ops; i++) { uint64_t p = pmm_alloc_page(); pmm_free_page(p); }
        samples[s] = cycles_end() - start;
    }
    result("pmm.local", ops, median(samples, ARRAY_LEN(samples)), 1);
    uint64_t hits = stats->pmm_local_hits - hits_before;
    uint64_t misses = stats->pmm_local_misses - misses_before;
    uint64_t refills = stats->pmm_refills - refills_before;
    uint64_t requests = hits + misses;
    uint64_t hit_hundredths = requests ? hits * 10000 / requests : 0;
    kprintf("BENCH pmm.cache alloc_free_ops=%llu local_hits=%llu local_misses=%llu hit_percent=%llu.%02llu backing_refills=%llu\n",
            (unsigned long long)(ops * ARRAY_LEN(samples) * 2),
            (unsigned long long)hits, (unsigned long long)misses,
            (unsigned long long)(hit_hundredths / 100),
            (unsigned long long)(hit_hundredths % 100),
            (unsigned long long)refills);
}

void bench_heap(void) {
    const uint64_t ops = 50000;
    for (uint64_t i = 0; i < 1024; i++) { void *p = kalloc(64); kfree(p); }
    struct cpu_stats *stats = &cpu_current()->stats;
    uint64_t allocs_before = stats->heap_allocs;
    uint64_t frees_before = stats->heap_frees;
    uint64_t remote_before = stats->heap_remote_frees;
    uint64_t samples[7];
    for (size_t s = 0; s < ARRAY_LEN(samples); s++) {
        uint64_t start = cycles_begin();
        for (uint64_t i = 0; i < ops; i++) { void *p = kalloc(64); kfree(p); }
        samples[s] = cycles_end() - start;
    }
    result("heap.local64", ops, median(samples, ARRAY_LEN(samples)), 1);
    kprintf("BENCH heap.cache allocs=%llu frees=%llu remote_frees=%llu class=64\n",
            (unsigned long long)(stats->heap_allocs - allocs_before),
            (unsigned long long)(stats->heap_frees - frees_before),
            (unsigned long long)(stats->heap_remote_frees - remote_before));
}

struct switch_state { uint64_t yields; _Atomic bool done; };
static struct switch_state switch_state;

static struct thread_context raw_main_context;
static struct thread_context raw_peer_context;
static uint8_t raw_peer_stack[4096] ALIGNED(16);

static NORETURN void raw_peer_entry(void) {
    for (;;) context_switch(&raw_peer_context, &raw_main_context);
}

static void raw_peer_prepare(void) {
    /*
     * context_switch restores:
     * r15,r14,r13,r12,rbx,rbp,ret-address.
     *
     * RFLAGS is deliberately not part of a sched context. sched_yield()
     * disables IRQs before every switch and re-enables them after resumption.
     * Keep the synthetic entry stack at SysV's expected RSP % 16 == 8.
     */
    uintptr_t top = (uintptr_t)(raw_peer_stack + sizeof(raw_peer_stack));
    top &= ~(uintptr_t)0xf;
    top -= 8;
    uint64_t *sp = (uint64_t *)top;

    *--sp = (uintptr_t)raw_peer_entry;
    *--sp = 0;   /* rbp */
    *--sp = 0;   /* rbx */
    *--sp = 0;   /* r12 */
    *--sp = 0;   /* r13 */
    *--sp = 0;   /* r14 */
    *--sp = 0;   /* r15 */

    raw_peer_context.rsp = (uintptr_t)sp;
}

static void bench_raw_context_switch(void) {
    const uint64_t warmup_pairs = 4096;
    const uint64_t measured_pairs = 200000;

    raw_peer_prepare();
    irq_disable();

    for (uint64_t i = 0; i < warmup_pairs; i++)
        context_switch(&raw_main_context, &raw_peer_context);

    uint64_t start = cycles_begin();
    for (uint64_t i = 0; i < measured_pairs; i++)
        context_switch(&raw_main_context, &raw_peer_context);
    uint64_t ticks = cycles_end() - start;

    irq_enable();

    /* One A->B plus one B->A context_switch per pair. */
    result("ctxswitch.raw", measured_pairs * 2, ticks, 1);
}

static void bench_yield_noswitch(void) {
    const uint64_t ops = 200000;
    struct cpu_local *cpu = cpu_current();

    uint64_t switches_before = cpu->stats.context_switches;
    uint64_t start = cycles_begin();
    for (uint64_t i = 0; i < ops; i++) sched_yield();
    uint64_t ticks = cycles_end() - start;
    uint64_t switches = cpu->stats.context_switches - switches_before;

    if (switches) {
        kprintf("BENCH sched.yield_noswitch INVALID unexpected_switches=%llu ops=%llu\n",
                (unsigned long long)switches, (unsigned long long)ops);
        return;
    }

    result("sched.yield_noswitch", ops, ticks, 1);
}

static void switch_worker(void *unused) {
    (void)unused;
    for (uint64_t i = 0; i < switch_state.yields; i++) sched_yield();
    atomic_store_explicit(&switch_state.done, true, memory_order_release);
}

void bench_switch(void) {
    bench_raw_context_switch();
    bench_yield_noswitch();

    switch_state.yields = 20000;
    atomic_store_explicit(&switch_state.done, false, memory_order_relaxed);
    uint64_t before = cpu_current()->stats.context_switches;
    kthread_create("switch-bench", switch_worker, NULL, cpu_id(), BIT(cpu_id()), 1, LATENCY_NORMAL);
    uint64_t start = cycles_begin();
    while (!atomic_load_explicit(&switch_state.done, memory_order_acquire)) sched_yield();
    uint64_t ticks = cycles_end() - start;
    uint64_t switches = cpu_current()->stats.context_switches - before;
    result("ctxswitch", switches, ticks, 1);
}

static uint32_t display_row[MANSON_DISPLAY_WIDTH];

static bool display_frames(uint64_t frames) {
    for (uint64_t frame = 0; frame < frames; frame++) {
        display_row[frame & (MANSON_DISPLAY_WIDTH - 1U)] ^= (uint32_t)frame + 1U;
        for (uint32_t row = 0; row < MANSON_DISPLAY_HEIGHT; row++)
            if (!fb_scanout_xrgb_row(row, display_row,
                                     ARRAY_LEN(display_row)))
                return false;
    }
    return true;
}

static void bench_display(void) {
    const uint64_t frames = 32;
    uint64_t samples[5];

    for (size_t i = 0; i < ARRAY_LEN(display_row); i++)
        display_row[i] = (uint32_t)(i * UINT32_C(2654435761));
    if (!fb_scanout_begin()) {
        kprintf("BENCH display.scanout INVALID unavailable\n");
        return;
    }
    if (!display_frames(4)) {
        fb_scanout_end();
        kprintf("BENCH display.scanout INVALID scanout-failed\n");
        return;
    }
    for (size_t sample = 0; sample < ARRAY_LEN(samples); sample++) {
        uint64_t start = cycles_begin();
        if (!display_frames(frames)) {
            fb_scanout_end();
            kprintf("BENCH display.scanout INVALID scanout-failed\n");
            return;
        }
        samples[sample] = cycles_end() - start;
    }
    fb_scanout_end();
    result("display.scanout", frames, median(samples, ARRAY_LEN(samples)), 1);
}

void bench_run(const char *which) {
    if (!which || !*which || !strcmp(which, "all")) {
        bench_ring(); bench_pmm(); bench_heap(); bench_switch(); bench_display();
        return;
    }
    if (!strcmp(which, "ring")) bench_ring();
    else if (!strcmp(which, "pmm")) bench_pmm();
    else if (!strcmp(which, "heap")) bench_heap();
    else if (!strcmp(which, "switch")) bench_switch();
    else if (!strcmp(which, "display")) bench_display();
    else kprintf("unknown benchmark: %s\n", which);
}
