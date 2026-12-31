#ifndef MANSON_CPU_H
#define MANSON_CPU_H

#include <manson/types.h>
#include <manson/config.h>
#include <manson/stats.h>
#include <manson/ring.h>
#include <manson/spinlock.h>

struct thread;

enum cpu_runtime_state {
    CPU_RUNTIME_OFFLINE = 0,
    CPU_RUNTIME_BOOTING,
    CPU_RUNTIME_READY,
};

struct cpu_features {
    char vendor[13];
    uint32_t family;
    uint32_t model;
    uint32_t stepping;
    uint32_t logical_cpus;
    uint32_t cache_line_bytes;
    uint32_t l1d_kib;
    uint32_t l2_kib;
    uint32_t l3_kib;
    bool apic;
    bool x2apic;
    bool invariant_tsc;
    bool rdtscp;
    bool tsc_deadline;
    bool sse;
    bool sse2;
    bool avx;
    bool xsave;
    bool page_1g;
    bool syscall;
};

struct pmm_local_cache {
    uint64_t pages[MANSON_PMM_LOCAL_CAP];
    uint32_t count;
};

struct heap_local_cache {
    void *free_lists[8];
    uint32_t counts[8];
    _Atomic(void *) remote_head;
};

struct timer_local {
    uint64_t lapic_frequency;
    bool deadline_mode;
};

struct sched_queue {
    struct thread *slots[MANSON_SCHED_QUEUE_CAP];
    uint32_t head;
    uint32_t tail;
};

struct sched_local {
    struct thread *current;
    struct thread *idle;
    struct thread *pending_park;
    struct thread *pending_reap;
    struct sched_queue runqueues[3];
    uint32_t runnable_count;
    uint32_t policy_cursor;
    uint8_t nonempty_mask;
    struct mpmc_ring remote;
    struct mpmc_slot remote_slots[MANSON_SCHED_QUEUE_CAP];
    struct mpmc_ring stealable ALIGNED(CACHE_LINE);
    struct mpmc_slot stealable_slots[MANSON_SCHED_QUEUE_CAP];
    _Atomic int32_t steal_requester;
    /* CPU-owned timer arbitration.  The lock is only taken by blocking and
     * timer control paths; runqueue operations never touch it. */
    spinlock_t sleep_lock;
    struct thread *sleepers[MANSON_SLEEP_QUEUE_CAP];
    uint64_t quantum_deadline_ns;
};

struct cpu_local {
    struct cpu_local *self;
    uint32_t id;
    uint32_t lapic_id;
    _Atomic uint8_t runtime_state;
    bool apic_ready;
    uint8_t _pad0[6];
    uint64_t syscall_user_rsp;
    uint64_t syscall_kernel_rsp;
    _Atomic int64_t tsc_offset_cycles;
    struct cpu_stats stats ALIGNED(CACHE_LINE);
    struct pmm_local_cache pmm ALIGNED(CACHE_LINE);
    struct heap_local_cache heap ALIGNED(CACHE_LINE);
    struct timer_local timer ALIGNED(CACHE_LINE);
    struct sched_local sched ALIGNED(CACHE_LINE);
} ALIGNED(CACHE_LINE);

/* Used by the hand-written SYSCALL entry; keep checked against the C layout. */
#define CPU_LOCAL_SYSCALL_USER_RSP_OFFSET 24
#define CPU_LOCAL_SYSCALL_KERNEL_RSP_OFFSET 32
static_assert(offsetof(struct cpu_local, syscall_user_rsp) ==
              CPU_LOCAL_SYSCALL_USER_RSP_OFFSET);
static_assert(offsetof(struct cpu_local, syscall_kernel_rsp) ==
              CPU_LOCAL_SYSCALL_KERNEL_RSP_OFFSET);

extern struct cpu_features g_cpu_features;
extern struct cpu_local g_cpus[MANSON_MAX_CPUS];
extern uint32_t g_cpu_count;

void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b,
           uint32_t *c, uint32_t *d);
void cpu_detect_features(void);
void cpu_print_features(void);
void cpu_local_prepare(uint32_t id, uint32_t lapic_id);
void cpu_local_activate(uint32_t id);
void cpu_local_publish_ready(uint32_t id);
enum cpu_runtime_state cpu_runtime_state_load(uint32_t id);
bool cpu_is_ready(uint32_t id);
struct cpu_local *cpu_current(void);
uint32_t cpu_id(void);

#endif
