#include <manson/stats.h>
#include <manson/cpu.h>
#include <manson/print.h>
#include <manson/input.h>

void stats_print(void) {
    struct cpu_stats total = {0};
    for (uint32_t i = 0; i < g_cpu_count; i++) {
        struct cpu_stats *s = &g_cpus[i].stats;
        total.interrupts += s->interrupts; total.timer_events += s->timer_events;
        total.preemptions += s->preemptions; total.context_switches += s->context_switches;
        total.migrations += s->migrations;
        total.steals += s->steals; total.remote_enqueues += s->remote_enqueues;
        total.pmm_allocs += s->pmm_allocs; total.pmm_frees += s->pmm_frees;
        total.pmm_local_hits += s->pmm_local_hits; total.pmm_local_misses += s->pmm_local_misses;
        total.pmm_refills += s->pmm_refills; total.heap_allocs += s->heap_allocs;
        total.heap_frees += s->heap_frees; total.heap_remote_frees += s->heap_remote_frees;
        total.ring_ops += s->ring_ops;
        total.syscalls += s->syscalls;
    }
    kprintf("STATS cpus=%u interrupts=%llu timer=%llu preemptions=%llu switches=%llu migrations=%llu steals=%llu remote_enqueue=%llu\n",
            g_cpu_count, (unsigned long long)total.interrupts,
            (unsigned long long)total.timer_events, (unsigned long long)total.preemptions,
            (unsigned long long)total.context_switches,
            (unsigned long long)total.migrations, (unsigned long long)total.steals,
            (unsigned long long)total.remote_enqueues);
    kprintf("STATS pmm_alloc=%llu pmm_free=%llu local_hit=%llu local_miss=%llu refills=%llu heap_alloc=%llu heap_free=%llu heap_remote=%llu ring_ops=%llu syscalls=%llu\n",
            (unsigned long long)total.pmm_allocs, (unsigned long long)total.pmm_frees,
            (unsigned long long)total.pmm_local_hits, (unsigned long long)total.pmm_local_misses,
            (unsigned long long)total.pmm_refills, (unsigned long long)total.heap_allocs,
            (unsigned long long)total.heap_frees, (unsigned long long)total.heap_remote_frees,
            (unsigned long long)total.ring_ops, (unsigned long long)total.syscalls);
    input_print_stats();
}
