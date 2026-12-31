#ifndef MANSON_STATS_H
#define MANSON_STATS_H

#include <manson/types.h>

struct cpu_stats {
    uint64_t interrupts;
    uint64_t timer_events;
    uint64_t preemptions;
    uint64_t context_switches;
    uint64_t migrations;
    uint64_t steals;
    uint64_t remote_enqueues;
    uint64_t pmm_allocs;
    uint64_t pmm_frees;
    uint64_t pmm_local_hits;
    uint64_t pmm_local_misses;
    uint64_t pmm_refills;
    uint64_t heap_allocs;
    uint64_t heap_frees;
    uint64_t heap_remote_frees;
    uint64_t ring_ops;
    uint64_t syscalls;
};

void stats_print(void);

#endif
