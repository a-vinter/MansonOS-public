#include <manson/sched.h>
#include <manson/cpu.h>
#include <manson/heap.h>
#include <manson/pmm.h>
#include <manson/boot.h>
#include <manson/apic.h>
#include <manson/interrupt.h>
#include <manson/string.h>
#include <manson/print.h>
#include <manson/log.h>
#include <manson/io.h>
#include <manson/process.h>
#include <manson/vmm.h>
#include <manson/syscall.h>
#include <manson/spinlock.h>
#include <manson/time.h>

static struct thread bootstrap_threads[MANSON_MAX_CPUS] ALIGNED(CACHE_LINE);
static struct thread *thread_table[MANSON_MAX_THREADS];
static spinlock_t thread_table_lock = SPINLOCK_INIT;
static _Atomic uint64_t next_id = 1;
static _Atomic uint64_t thread_count;
static _Atomic uint32_t thread_objects;
static void finish_pending_park_local(void);
static void park_seal_for_death(struct thread *thread);
static bool park_is_sealed_for_death(const struct thread *thread);

/*
 * Virtual kernel stacks live in PML4 slot 511, whose upper-half page-table
 * hierarchy is shared by every process address space.  Each stack gets one
 * unmapped guard page below one mapped stack page.
 *
 * A slot becomes reusable only after vmm_unmap() has completed its synchronous
 * local/remote TLB invalidation.  At most MANSON_MAX_THREADS dynamic stacks can
 * exist at once, so a fixed free stack of that size is sufficient: allocation
 * always consumes a released slot before extending the high-water mark.
 */
#define KSTACK_REGION_BASE 0xffffffc000000000ULL
#define KSTACK_SLOT_BYTES (2ULL * PAGE_SIZE)
#define KSTACK_SLOT_COUNT (1ULL << 20)
#define SCHED_USER_QUANTUM_NS 4000000ULL
#define SCHED_MAX_SLEEP_NS (24ULL * 60ULL * 60ULL * 1000000000ULL)
static spinlock_t kstack_slot_lock = SPINLOCK_INIT;
static uint64_t kstack_next_slot;
static uint64_t kstack_free_slots[MANSON_MAX_THREADS];
static uint32_t kstack_free_count;

static_assert(((KSTACK_REGION_BASE >> 39) & 0x1ff) == 511);
static_assert((((KSTACK_REGION_BASE + KSTACK_SLOT_BYTES * KSTACK_SLOT_COUNT - 1) >> 39) & 0x1ff) == 511);
static_assert(MANSON_MAX_THREADS <= KSTACK_SLOT_COUNT);

static bool kstack_slot_acquire(uint64_t *slot) {
    if (!slot) return false;

    spin_lock(&kstack_slot_lock);
    if (kstack_free_count) {
        *slot = kstack_free_slots[--kstack_free_count];
        spin_unlock(&kstack_slot_lock);
        return true;
    }
    if (kstack_next_slot >= KSTACK_SLOT_COUNT) {
        spin_unlock(&kstack_slot_lock);
        return false;
    }
    *slot = kstack_next_slot++;
    spin_unlock(&kstack_slot_lock);
    return true;
}

static void kstack_slot_release(uint64_t slot) {
    if (slot >= KSTACK_SLOT_COUNT)
        panic("releasing invalid kernel stack slot=%llu",
              (unsigned long long)slot);

    spin_lock(&kstack_slot_lock);
    if (kstack_free_count >= ARRAY_LEN(kstack_free_slots)) {
        spin_unlock(&kstack_slot_lock);
        panic("kernel stack free-slot overflow slot=%llu",
              (unsigned long long)slot);
    }
    kstack_free_slots[kstack_free_count++] = slot;
    spin_unlock(&kstack_slot_lock);
}

static uint64_t kstack_slot_from_stack(uintptr_t stack) {
    uintptr_t first_stack = KSTACK_REGION_BASE + PAGE_SIZE;
    if (stack < first_stack)
        panic("kernel stack outside managed region virt=%llx",
              (unsigned long long)stack);

    uint64_t offset = stack - first_stack;
    if ((offset % KSTACK_SLOT_BYTES) != 0)
        panic("misaligned managed kernel stack virt=%llx",
              (unsigned long long)stack);

    uint64_t slot = offset / KSTACK_SLOT_BYTES;
    if (slot >= KSTACK_SLOT_COUNT)
        panic("kernel stack slot out of range virt=%llx slot=%llu",
              (unsigned long long)stack, (unsigned long long)slot);
    return slot;
}

enum sched_band {
    SCHED_BAND_NORMAL,
    SCHED_BAND_INTERACTIVE,
    SCHED_BAND_BACKGROUND,
    SCHED_BAND_COUNT,
};
static_assert(SCHED_BAND_COUNT == ARRAY_LEN(((struct sched_local *)0)->runqueues));
static_assert(MANSON_SCHED_QUEUE_CAP >= MANSON_MAX_THREADS);
static_assert((MANSON_SCHED_QUEUE_CAP & (MANSON_SCHED_QUEUE_CAP - 1)) == 0);

static bool thread_object_reserve(void) {
    uint32_t count = atomic_load_explicit(&thread_objects, memory_order_relaxed);
    while (count < MANSON_MAX_THREADS) {
        if (atomic_compare_exchange_weak_explicit(&thread_objects, &count, count + 1,
                                                   memory_order_relaxed,
                                                   memory_order_relaxed))
            return true;
    }
    return false;
}

static void thread_object_release(void) {
    uint32_t old = atomic_fetch_sub_explicit(&thread_objects, 1, memory_order_relaxed);
    if (old == 0) panic("thread object admission underflow");
}

static uint32_t thread_band(const struct thread *thread) {
    /* priority is a bounded 0..31 hint.  Latency class is authoritative;
     * extreme priorities may promote/demote otherwise-normal work. */
    if (thread->latency_class == LATENCY_INTERACTIVE)
        return SCHED_BAND_INTERACTIVE;
    if (thread->latency_class == LATENCY_BACKGROUND)
        return SCHED_BAND_BACKGROUND;
    if (thread->priority >= 24) return SCHED_BAND_INTERACTIVE;
    if (thread->priority == 0) return SCHED_BAND_BACKGROUND;
    return SCHED_BAND_NORMAL;
}

static bool rq_push(struct cpu_local *cpu, struct thread *thread) {
    struct sched_local *s = &cpu->sched;
    uint32_t band = thread->sched_band;
    if (band >= SCHED_BAND_COUNT) return false;
    struct sched_queue *queue = &s->runqueues[band];
    if (queue->tail - queue->head >= MANSON_SCHED_QUEUE_CAP) return false;
    bool was_empty = queue->head == queue->tail;
    queue->slots[queue->tail++ & (MANSON_SCHED_QUEUE_CAP - 1)] = thread;
    if (was_empty) s->nonempty_mask |= (uint8_t)BIT(band);
    s->runnable_count++;
    return true;
}

static struct thread *rq_pop(struct cpu_local *cpu) {
    struct sched_local *s = &cpu->sched;
    static const uint8_t rotation[] = {
        SCHED_BAND_INTERACTIVE, SCHED_BAND_INTERACTIVE,
        SCHED_BAND_INTERACTIVE, SCHED_BAND_INTERACTIVE,
        SCHED_BAND_NORMAL, SCHED_BAND_NORMAL, SCHED_BAND_BACKGROUND,
    };
    if (!s->runnable_count) return NULL;
    uint32_t cursor = s->policy_cursor;
    uint32_t band = rotation[cursor];
    s->policy_cursor = cursor + 1 == ARRAY_LEN(rotation) ? 0 : cursor + 1;
    uint8_t mask = s->nonempty_mask;
    if (!(mask & BIT(band))) {
        if (mask & BIT(SCHED_BAND_INTERACTIVE)) band = SCHED_BAND_INTERACTIVE;
        else if (mask & BIT(SCHED_BAND_NORMAL)) band = SCHED_BAND_NORMAL;
        else if (mask & BIT(SCHED_BAND_BACKGROUND)) band = SCHED_BAND_BACKGROUND;
        else panic("cpu%u runnable_count=%u with empty policy bitmap",
                   cpu->id, s->runnable_count);
    }
    struct sched_queue *queue = &s->runqueues[band];
    struct thread *thread = queue->slots[queue->head++ &
                                         (MANSON_SCHED_QUEUE_CAP - 1)];
    if (queue->head == queue->tail)
        s->nonempty_mask &= (uint8_t)~BIT(band);
    s->runnable_count--;
    return thread;
}

void sched_prepare_cpu(uint32_t cpu) {
    struct sched_local *s = &g_cpus[cpu].sched;
    s->runnable_count = s->policy_cursor = 0;
    s->nonempty_mask = 0;
    for (size_t i = 0; i < ARRAY_LEN(s->runqueues); i++)
        s->runqueues[i].head = s->runqueues[i].tail = 0;
    s->current = s->idle = s->pending_park = s->pending_reap = NULL;
    s->quantum_deadline_ns = 0;
    atomic_flag_clear_explicit(&s->sleep_lock.flag, memory_order_relaxed);
    for (size_t i = 0; i < ARRAY_LEN(s->sleepers); i++) s->sleepers[i] = NULL;
    atomic_init(&s->steal_requester, -1);
    mpmc_init(&s->remote, s->remote_slots, MANSON_SCHED_QUEUE_CAP);
    mpmc_init(&s->stealable, s->stealable_slots, MANSON_SCHED_QUEUE_CAP);
}

void sched_attach_bootstrap(bool idle) {
    struct cpu_local *cpu = cpu_current();
    struct thread *thread = &bootstrap_threads[cpu->id];
    *thread = (struct thread) {
        .id = 0x80000000ULL + cpu->id,
        .name = idle ? "idle" : "boot",
        .cpu = cpu->id, .last_cpu = cpu->id, .preferred_cpu = cpu->id,
        .affinity = BIT(cpu->id), .priority = 0,
        .latency_class = idle ? LATENCY_BACKGROUND : LATENCY_INTERACTIVE,
    };
    atomic_init(&thread->park_permit, 0);
    atomic_init(&thread->state, idle ? THREAD_IDLE : THREAD_RUNNING);
    thread->sched_band = (uint8_t)thread_band(thread);
    cpu->sched.current = thread;
    if (idle) cpu->sched.idle = thread;
}

static void thread_registry_add(struct thread *thread) {
    spin_lock(&thread_table_lock);
    for (uint32_t slot = 0; slot < MANSON_MAX_THREADS; slot++) {
        if (thread_table[slot]) continue;
        thread_table[slot] = thread;
        thread->registry_slot = slot;
        spin_unlock(&thread_table_lock);
        return;
    }
    spin_unlock(&thread_table_lock);
    panic("thread registry full with admission reserved tid=%llu",
          (unsigned long long)thread->id);
}

static void thread_registry_remove(struct thread *thread) {
    uint32_t slot = thread->registry_slot;
    if (slot >= MANSON_MAX_THREADS)
        panic("reaping thread tid=%llu with invalid registry slot=%u",
              (unsigned long long)thread->id, slot);

    spin_lock(&thread_table_lock);
    bool found = thread_table[slot] == thread;
    if (found) thread_table[slot] = NULL;
    spin_unlock(&thread_table_lock);
    if (!found)
        panic("reaping unregistered thread tid=%llu slot=%u",
              (unsigned long long)thread->id, slot);
}

static __attribute__((noinline)) void reap_pending_local(void) {
    /*
     * Always resolve the CPU again here.  A runnable thread may migrate while
     * its saved sched_yield() frame still contains locals from the old CPU.
     */
    struct cpu_local *cpu = cpu_current();
    struct thread *dead = cpu->sched.pending_reap;
    if (!dead) return;
    cpu->sched.pending_reap = NULL;

    if (atomic_load_explicit(&dead->state, memory_order_acquire) != THREAD_ZOMBIE)
        panic("pending reap tid=%llu is not zombie",
              (unsigned long long)dead->id);
    if (dead == cpu->sched.current)
        panic("attempted to reap current thread tid=%llu",
              (unsigned long long)dead->id);
    if (!park_is_sealed_for_death(dead))
        panic("reaping tid=%llu with open unpark lifetime gate",
              (unsigned long long)dead->id);

    struct process *process = dead->process;
    uint64_t pid = process ? process->id : 0;
    uint64_t stack_phys = dead->stack_phys;
    uintptr_t stack_virt = dead->kernel_stack_top - PAGE_SIZE;
    uint64_t stack_slot = kstack_slot_from_stack(stack_virt);

    thread_registry_remove(dead);
    if (!vmm_unmap(stack_virt))
        panic("reaping tid=%llu with missing kernel stack mapping",
              (unsigned long long)dead->id);
    pmm_free_page(stack_phys);
    kstack_slot_release(stack_slot);
    kfree(dead);
    thread_object_release();

    if (process) {
        uint32_t owned = atomic_fetch_sub_explicit(&process->thread_count, 1,
                                                   memory_order_acq_rel);
        if (owned == 0)
            panic("process pid=%llu thread ownership underflow",
                  (unsigned long long)pid);
        if (owned == 1) {
            process_destroy(process);
            KINFO("process", "pid=%llu reaped", (unsigned long long)pid);
        }
    }
}

static NORETURN void thread_trampoline(void) {
    /* Fresh contexts never return through the caller's context_switch(). */
    finish_pending_park_local();
    reap_pending_local();
    struct thread *thread = cpu_current()->sched.current;
    /* A new context is entered from sched_yield() after it disabled IRQs. */
    if (thread->flags & THREAD_FLAG_USER) {
        arch_enter_user(thread->user_entry, thread->user_stack);
    }
    irq_enable();
    thread->entry(thread->arg);
    irq_disable();
    park_seal_for_death(thread);
    atomic_store_explicit(&thread->state, THREAD_ZOMBIE, memory_order_release);
    atomic_fetch_sub_explicit(&thread_count, 1, memory_order_relaxed);
    for (;;) sched_yield();
}

static bool allocate_kernel_stack(struct thread *thread) {
    uint64_t slot;
    if (!kstack_slot_acquire(&slot)) return false;

    uintptr_t guard = KSTACK_REGION_BASE + slot * KSTACK_SLOT_BYTES;
    uintptr_t stack = guard + PAGE_SIZE;
    uint64_t existing;
    if (vmm_translate(guard, &existing, NULL))
        panic("kernel stack guard collision virt=%llx",
              (unsigned long long)guard);
    if (vmm_translate(stack, &existing, NULL))
        panic("kernel stack slot collision virt=%llx slot=%llu",
              (unsigned long long)stack, (unsigned long long)slot);

    uint64_t phys = pmm_alloc_page();
    if (!phys) {
        kstack_slot_release(slot);
        return false;
    }
    if (!vmm_map4k(stack, phys, VMM_WRITE | VMM_NX)) {
        pmm_free_page(phys);
        kstack_slot_release(slot);
        return false;
    }

    thread->stack_phys = phys;
    thread->kernel_stack_top = stack + PAGE_SIZE;
    return true;
}

static void prepare_stack(struct thread *thread) {
    uint64_t *sp = (uint64_t *)thread->kernel_stack_top;
    /*
     * context_switch restores only SysV callee-saved GPRs + return address.
     * IRQ state is scheduler-owned: new threads enter with IF still clear and
     * thread_trampoline() enables interrupts explicitly.
     */
    *--sp = (uintptr_t)thread_trampoline;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    thread->context.rsp = (uintptr_t)sp;
}

static void enqueue_new_thread(struct thread *thread) {
    uint32_t cpu = thread->cpu;
    uint64_t affinity = thread->affinity;
    struct cpu_local *current = cpu_current();
    if (cpu == current->id) {
        bool exported = affinity != BIT(cpu);
        if (exported) {
            if (!mpmc_push(&current->sched.stealable, thread))
                panic("stealable queue full cpu=%u", cpu);
        } else if (!rq_push(current, thread)) panic("local runqueue full cpu=%u", cpu);
        if (exported)
            for (uint32_t i = 0; i < g_cpu_count; i++)
                if (i != current->id && cpu_is_ready(i))
                    apic_send_ipi(g_cpus[i].lapic_id, 240);
    } else {
        if (!mpmc_push(&g_cpus[cpu].sched.remote, thread))
            panic("remote runqueue full cpu=%u", cpu);
        current->stats.remote_enqueues++;
        if (cpu_is_ready(cpu)) apic_send_ipi(g_cpus[cpu].lapic_id, 240);
    }
}

enum park_permit_state {
    PARK_PERMIT_NONE,
    PARK_PERMIT_READY,
    PARK_PERMIT_UNPARKING,
    PARK_PERMIT_DEAD,
};

/* The UNPARKING value is held only across bounded atomic state transition and
 * enqueue work.  Waiting here is safe with IRQs disabled because its owner is
 * a concurrently executing CPU; same-CPU IRQ producers cannot interrupt this
 * scheduler path. */
static bool park_take_permit(struct thread *thread) {
    for (;;) {
        uint32_t value = atomic_load_explicit(&thread->park_permit,
                                               memory_order_acquire);
        if (value == PARK_PERMIT_NONE) return false;
        if (value == PARK_PERMIT_UNPARKING) {
            cpu_pause();
            continue;
        }
        if (value != PARK_PERMIT_READY)
            panic("invalid park permit tid=%llu value=%u",
                  (unsigned long long)thread->id, value);
        if (atomic_compare_exchange_weak_explicit(&thread->park_permit, &value,
                                                   PARK_PERMIT_NONE,
                                                   memory_order_acq_rel,
                                                   memory_order_acquire))
            return true;
    }
}

static void park_wait_unpark_complete(struct thread *thread) {
    while (atomic_load_explicit(&thread->park_permit,
                                memory_order_acquire) ==
           PARK_PERMIT_UNPARKING)
        cpu_pause();
}

/* Seal the park/unpark lifetime gate before publishing ZOMBIE.  Once DEAD is
 * visible, a racing sched_unpark() that observed an older RUNNING state cannot
 * enter its critical section, and an already active unpark has completed. */
static void park_seal_for_death(struct thread *thread) {
    for (;;) {
        uint32_t value = atomic_load_explicit(&thread->park_permit,
                                               memory_order_acquire);
        if (value == PARK_PERMIT_UNPARKING) {
            cpu_pause();
            continue;
        }
        if (value == PARK_PERMIT_DEAD) return;
        if (value != PARK_PERMIT_NONE && value != PARK_PERMIT_READY)
            panic("invalid park permit while sealing tid=%llu value=%u",
                  (unsigned long long)thread->id, value);
        if (atomic_compare_exchange_weak_explicit(&thread->park_permit, &value,
                                                   PARK_PERMIT_DEAD,
                                                   memory_order_acq_rel,
                                                   memory_order_acquire))
            return;
    }
}

static bool park_is_sealed_for_death(const struct thread *thread) {
    return atomic_load_explicit(&thread->park_permit, memory_order_acquire) ==
           PARK_PERMIT_DEAD;
}

static void finish_pending_park_local(void) {
    /*
     * The incoming context performs this transition, so THREAD_BLOCKED is
     * never observable while the parked thread is still physically current.
     */
    struct cpu_local *cpu = cpu_current();
    struct thread *thread = cpu->sched.pending_park;
    if (!thread) return;
    cpu->sched.pending_park = NULL;

    if (thread == cpu->sched.current)
        panic("finishing park for current tid=%llu",
              (unsigned long long)thread->id);
    enum thread_state state = atomic_load_explicit(&thread->state,
                                                    memory_order_acquire);
    if (state != THREAD_PARKING)
        panic("finishing park tid=%llu from state=%u",
              (unsigned long long)thread->id, state);

    atomic_store_explicit(&thread->state, THREAD_BLOCKED, memory_order_release);
    if (!park_take_permit(thread)) return;

    enum thread_state expected = THREAD_BLOCKED;
    if (!atomic_compare_exchange_strong_explicit(&thread->state, &expected,
                                                  THREAD_RUNNABLE,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
        if (expected != THREAD_RUNNABLE)
            panic("finishing notified park tid=%llu from state=%u",
                  (unsigned long long)thread->id, expected);
        return;
    }
    enqueue_new_thread(thread);
}

bool sched_unpark(struct thread *thread) {
    if (!thread) return false;
    enum thread_state state = atomic_load_explicit(&thread->state,
                                                    memory_order_acquire);
    if (state == THREAD_NEW || state == THREAD_RUNNABLE ||
        state == THREAD_ZOMBIE || state == THREAD_IDLE)
        return false;

    uint32_t permit = PARK_PERMIT_NONE;
    if (!atomic_compare_exchange_strong_explicit(&thread->park_permit, &permit,
                                                  PARK_PERMIT_UNPARKING,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire))
        return false;

    enum thread_state expected = atomic_load_explicit(&thread->state,
                                                       memory_order_acquire);
    if (expected == THREAD_NEW || expected == THREAD_RUNNABLE ||
        expected == THREAD_ZOMBIE || expected == THREAD_IDLE) {
        atomic_store_explicit(&thread->park_permit, PARK_PERMIT_NONE,
                              memory_order_release);
        return false;
    }
    if (expected != THREAD_BLOCKED) {
        atomic_store_explicit(&thread->park_permit, PARK_PERMIT_READY,
                              memory_order_release);
        return true;
    }

    if (atomic_compare_exchange_strong_explicit(&thread->state, &expected,
                                                 THREAD_RUNNABLE,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire)) {
        enqueue_new_thread(thread);
        atomic_store_explicit(&thread->park_permit, PARK_PERMIT_NONE,
                              memory_order_release);
        return true;
    }
    panic("blocked unpark tid=%llu changed state=%u under permit gate",
          (unsigned long long)thread->id, expected);
}

static struct thread *thread_create(const char *name, void (*entry)(void *), void *arg,
                                    struct process *process, uint32_t cpu,
                                    uint64_t affinity, uint32_t priority,
                                    enum latency_class latency) {
    if (cpu >= g_cpu_count || !(affinity & BIT(cpu)) || priority > 31 ||
        (!entry && !process))
        return NULL;
    if (!thread_object_reserve()) return NULL;

    struct thread *thread = kalloc(sizeof(*thread));
    if (!thread) {
        thread_object_release();
        return NULL;
    }
    memset(thread, 0, sizeof(*thread));
    thread->registry_slot = UINT32_MAX;
    if (!allocate_kernel_stack(thread)) {
        kfree(thread);
        thread_object_release();
        return NULL;
    }
    thread->id = atomic_fetch_add_explicit(&next_id, 1, memory_order_relaxed);
    thread->name = name;
    thread->entry = entry;
    thread->arg = arg;
    thread->process = process;
    if (process) {
        thread->flags = THREAD_FLAG_USER;
        thread->user_entry = process->entry;
        thread->user_stack = process->user_stack;
    }
    thread->affinity = affinity;
    thread->priority = priority;
    thread->cpu = thread->last_cpu = thread->preferred_cpu = cpu;
    thread->latency_class = latency;
    thread->sched_band = (uint8_t)thread_band(thread);
    atomic_init(&thread->park_permit, 0);
    atomic_init(&thread->state, THREAD_RUNNABLE);
    prepare_stack(thread);
    thread_registry_add(thread);
    if (process)
        atomic_fetch_add_explicit(&process->thread_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&thread_count, 1, memory_order_relaxed);
    enqueue_new_thread(thread);
    return thread;
}

struct thread *kthread_create(const char *name, void (*entry)(void *), void *arg,
                              uint32_t cpu, uint64_t affinity, uint32_t priority,
                              enum latency_class latency) {
    return thread_create(name, entry, arg, NULL, cpu, affinity, priority, latency);
}

struct thread *uthread_create(struct process *process, uint32_t cpu,
                              uint64_t affinity, uint32_t priority,
                              enum latency_class latency) {
    if (!process || atomic_load_explicit(&process->state, memory_order_acquire) !=
                    PROCESS_RUNNABLE)
        return NULL;
    return thread_create(process->name, NULL, NULL, process, cpu, affinity,
                         priority, latency);
}

static __attribute__((noinline)) void drain_remote_slow(struct cpu_local *cpu) {
    struct thread *thread;
    while (mpmc_pop(&cpu->sched.remote, (void **)&thread)) {
        if (thread->last_cpu != cpu->id) cpu->stats.migrations++;
        thread->cpu = cpu->id;
        if (thread->affinity == BIT(cpu->id)) {
            if (!rq_push(cpu, thread)) panic("runqueue overflow draining mailbox");
        } else if (!mpmc_push(&cpu->sched.stealable, thread))
            panic("stealable overflow draining mailbox");
    }
}

static inline __attribute__((always_inline)) void drain_remote(struct cpu_local *cpu) {
    /*
     * Keep the overwhelmingly common empty-mailbox test in the caller.
     * The cold MPMC drain is out-of-line, so sched_yield() pays only two
     * position loads + compare/branch when there is no remote work.
     *
     * A producer racing after the equality test is merely deferred until the
     * next scheduler entry; the queued thread remains published and the
     * enqueue path already sends the wakeup IPI.
     */
    uint64_t dequeue = atomic_load_explicit(&cpu->sched.remote.dequeue_pos,
                                            memory_order_relaxed);
    uint64_t enqueue = atomic_load_explicit(&cpu->sched.remote.enqueue_pos,
                                            memory_order_acquire);
    if (dequeue == enqueue) return;

    drain_remote_slow(cpu);
}

static void take_local_export(struct cpu_local *cpu) {
    struct thread *thread;
    if (mpmc_pop(&cpu->sched.stealable, (void **)&thread) && !rq_push(cpu, thread))
        panic("runqueue overflow taking exported work");
}

static bool try_direct_steal(struct cpu_local *cpu) {
    for (uint32_t offset = 1; offset < g_cpu_count; offset++) {
        uint32_t victim = (cpu->id + offset) % g_cpu_count;
        struct thread *thread;
        if (!mpmc_pop(&g_cpus[victim].sched.stealable, (void **)&thread)) continue;
        if ((thread->affinity & BIT(cpu->id)) == 0) {
            if (!mpmc_push(&g_cpus[victim].sched.stealable, thread))
                panic("failed to return affinity-rejected steal");
            continue;
        }
        thread->last_cpu = victim;
        thread->cpu = cpu->id;
        cpu->stats.steals++;
        cpu->stats.migrations++;
        if (!rq_push(cpu, thread)) panic("runqueue overflow after steal");
        return true;
    }
    return false;
}

static __attribute__((noinline)) void
service_steal_slow(struct cpu_local *cpu) {
    int32_t requester = atomic_exchange_explicit(&cpu->sched.steal_requester, -1,
                                                  memory_order_acq_rel);
    if (requester < 0 || (uint32_t)requester >= g_cpu_count ||
        requester == (int32_t)cpu->id)
        return;

    struct thread *thread = rq_pop(cpu);
    if (!thread) return;
    if ((thread->affinity & BIT((uint32_t)requester)) == 0) {
        rq_push(cpu, thread);
        return;
    }
    thread->last_cpu = cpu->id;
    if (!mpmc_push(&g_cpus[requester].sched.remote, thread)) {
        rq_push(cpu, thread);
        return;
    }
    cpu->stats.steals++;
    apic_send_ipi(g_cpus[requester].lapic_id, 240);
}

static inline __attribute__((always_inline)) void
service_steal(struct cpu_local *cpu) {
    /*
     * Keep the common "nobody asked me for work" case entirely in the caller.
     * The request cannot be lost if it races after this load: the requester
     * leaves steal_requester set and the next scheduler entry sees it.
     */
    int32_t requester = atomic_load_explicit(&cpu->sched.steal_requester,
                                             memory_order_acquire);
    if (requester < 0) return;

    service_steal_slow(cpu);
}

static uint64_t earliest_sleep_deadline(struct sched_local *sched) {
    uint64_t deadline = 0;
    spin_lock(&sched->sleep_lock);
    for (size_t i = 0; i < ARRAY_LEN(sched->sleepers); i++) {
        struct thread *thread = sched->sleepers[i];
        if (thread && (!deadline || thread->sleep_deadline_ns < deadline))
            deadline = thread->sleep_deadline_ns;
    }
    spin_unlock(&sched->sleep_lock);
    return deadline;
}

/* The local APIC exposes one hardware deadline.  Scheduler quantum and sleep
 * deadlines therefore share this small per-CPU arbiter. */
static void timer_rearm_local(struct cpu_local *cpu, uint64_t now) {
    uint64_t deadline = cpu->sched.quantum_deadline_ns;
    uint64_t sleep_deadline = earliest_sleep_deadline(&cpu->sched);
    if (sleep_deadline && (!deadline || sleep_deadline < deadline))
        deadline = sleep_deadline;
    if (!deadline) {
        timer_disarm();
        return;
    }
    timer_arm_ns(deadline > now ? deadline - now : 1);
}

static __attribute__((noinline)) void
switch_process_context(struct cpu_local *cpu, struct thread *current,
                       struct thread *next) {
    uint64_t cpu_bit = BIT(cpu->id);
    struct vmm_space *old_space = current->process
        ? &current->process->address_space : vmm_kernel_space();
    struct vmm_space *target = next->process
        ? &next->process->address_space : vmm_kernel_space();

    if (old_space != target) {
        /*
         * Publish the target conservatively before loading its CR3.  Keep the
         * old user space active until the CPU has physically stopped using it;
         * this is the ordering later targeted TLB shootdown relies on.
         */
        atomic_fetch_or_explicit(&target->active_cpus, cpu_bit, memory_order_acq_rel);
        vmm_space_activate(target);
        if (current->process)
            atomic_fetch_and_explicit(&old_space->active_cpus, ~cpu_bit,
                                      memory_order_release);
    }
    gdt_set_kernel_stack(next->kernel_stack_top);
    cpu->syscall_kernel_rsp = next->kernel_stack_top;
    uint64_t now = monotonic_ns();
    cpu->sched.quantum_deadline_ns = next->flags & THREAD_FLAG_USER
        ? now + SCHED_USER_QUANTUM_NS : 0;
    timer_rearm_local(cpu, now);
}

static void request_steal(struct cpu_local *cpu) {
    if (g_cpu_count < 2) return;
    uint32_t victim = (cpu->id + 1) % g_cpu_count;
    int32_t expected = -1;
    atomic_compare_exchange_strong_explicit(&g_cpus[victim].sched.steal_requester,
            &expected, (int32_t)cpu->id, memory_order_release, memory_order_relaxed);
    if (cpu_is_ready(victim)) apic_send_ipi(g_cpus[victim].lapic_id, 240);
}

static inline __attribute__((always_inline))
struct cpu_local *sched_cpu_current_fast(void) {
    struct cpu_local *cpu;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

bool sched_local_work_pending(void) {
    /*
     * This is an idle/control-path probe, not part of the normal context-switch
     * fast path.  The caller keeps IRQs disabled until either it loops back
     * into sched_yield() or executes the atomic sti;hlt idle sequence.
     */
    struct cpu_local *cpu = sched_cpu_current_fast();
    service_steal(cpu);
    drain_remote(cpu);
    if (!cpu->sched.runnable_count) take_local_export(cpu);
    return cpu->sched.runnable_count != 0;
}

/*
 * Compile two scheduler entry variants from one body.  The normal yield path
 * restores IF before returning; a timer IRQ must leave IF clear until IRET.
 * Both booleans are compile-time constants at their call sites, so Clang
 * removes the conditionals from the hot copies.
 */
static inline __attribute__((always_inline))
void sched_reschedule(bool enable_irqs_on_return, bool timer_preempt) {
    struct cpu_local *cpu = sched_cpu_current_fast();
    service_steal(cpu);
    drain_remote(cpu);
    if (!cpu->sched.runnable_count) take_local_export(cpu);
    struct thread *current = cpu->sched.current;
    enum thread_state state = atomic_load_explicit(&current->state, memory_order_relaxed);
    struct thread *next;

    if (state == THREAD_RUNNING) {
        /*
         * Common local-yield/preempt fast path.
         *
         * If nobody else is runnable after remote/steal housekeeping, keep the
         * current thread RUNNING and return directly.  Policy selection and
         * requeueing are paid only when a switch is actually possible.
         */
        struct sched_local *s = &cpu->sched;
        if (!s->runnable_count) {
            if (enable_irqs_on_return) irq_enable();
            return;
        }

        next = rq_pop(cpu);
        atomic_store_explicit(&current->state, THREAD_RUNNABLE, memory_order_relaxed);
        if (!rq_push(cpu, current)) panic("local policy queue full cpu=%u", cpu->id);
    } else {
        next = rq_pop(cpu);
    }
    if (!next && state != THREAD_RUNNING && state != THREAD_IDLE &&
        cpu->sched.idle && current != cpu->sched.idle)
        next = cpu->sched.idle;
    if (!next) {
        if (state == THREAD_PARKING)
            atomic_store_explicit(&current->state, THREAD_RUNNING,
                                  memory_order_release);
        if (state == THREAD_IDLE) request_steal(cpu);
        if (enable_irqs_on_return) irq_enable();
        return;
    }
    if (next == current) {
        if (state == THREAD_PARKING)
            panic("parking current tid=%llu was already queued",
                  (unsigned long long)current->id);
        atomic_store_explicit(&current->state, THREAD_RUNNING, memory_order_relaxed);
        if (enable_irqs_on_return) irq_enable();
        return;
    }
    if (next != cpu->sched.idle)
        atomic_store_explicit(&next->state, THREAD_RUNNING, memory_order_relaxed);
    next->last_cpu = cpu->id;
    cpu->sched.current = next;
    cpu->stats.context_switches++;
    if (timer_preempt) cpu->stats.preemptions++;
    next->switches++;
    /* Existing kernel-thread switches retain the old common path. */
    if (UNLIKELY((current->flags | next->flags) & THREAD_FLAG_USER))
        switch_process_context(cpu, current, next);
    if (UNLIKELY(state == THREAD_ZOMBIE)) {
        if (cpu->sched.pending_reap)
            panic("cpu%u already has pending reap tid=%llu", cpu->id,
                  (unsigned long long)cpu->sched.pending_reap->id);
        cpu->sched.pending_reap = current;
    }
    if (UNLIKELY(state == THREAD_PARKING)) {
        if (cpu->sched.pending_park)
            panic("cpu%u already has pending park tid=%llu", cpu->id,
                  (unsigned long long)cpu->sched.pending_park->id);
        cpu->sched.pending_park = current;
    }
    context_switch(&current->context, &next->context);
    /* Do not use the pre-switch cpu local here: this thread may have migrated. */
    finish_pending_park_local();
    reap_pending_local();
    if (enable_irqs_on_return) irq_enable();
}

void sched_yield(void) {
    irq_disable();
    sched_reschedule(true, false);
}

bool sched_park_current(void) {
    irq_disable();
    struct thread *thread = sched_cpu_current_fast()->sched.current;
    if (!thread)
        panic("parking with no current thread");
    enum thread_state state = atomic_load_explicit(&thread->state,
                                                    memory_order_acquire);
    if (state != THREAD_RUNNING)
        panic("parking tid=%llu from state=%u",
              (unsigned long long)thread->id, state);

    if (park_take_permit(thread)) {
        irq_enable();
        return false;
    }

    enum thread_state expected = THREAD_RUNNING;
    if (!atomic_compare_exchange_strong_explicit(&thread->state, &expected,
                                                  THREAD_PARKING,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire))
        panic("parking tid=%llu lost RUNNING state=%u",
              (unsigned long long)thread->id, expected);

    /* Close unpark racing the first permit check and PARKING publication. */
    if (park_take_permit(thread)) {
        atomic_store_explicit(&thread->state, THREAD_RUNNING,
                              memory_order_release);
        irq_enable();
        return false;
    }

    uint64_t switches = thread->switches;
    sched_reschedule(true, false);
    park_wait_unpark_complete(thread);
    return thread->switches != switches;
}

static bool sleep_register_local(struct thread *thread, uint64_t deadline) {
    struct cpu_local *cpu = sched_cpu_current_fast();
    struct sched_local *sched = &cpu->sched;
    bool inserted = false;

    spin_lock(&sched->sleep_lock);
    if (thread->sleep_registered)
        panic("double sleep registration tid=%llu",
              (unsigned long long)thread->id);
    for (size_t i = 0; i < ARRAY_LEN(sched->sleepers); i++) {
        if (sched->sleepers[i]) continue;
        thread->sleep_deadline_ns = deadline;
        thread->sleep_cpu = cpu->id;
        thread->sleep_registered = true;
        sched->sleepers[i] = thread;
        inserted = true;
        break;
    }
    spin_unlock(&sched->sleep_lock);
    if (inserted) timer_rearm_local(cpu, monotonic_ns());
    return inserted;
}

static bool sleep_cancel(struct thread *thread) {
    uint32_t owner_id = thread->sleep_cpu;
    if (owner_id >= g_cpu_count) return false;
    struct cpu_local *owner = &g_cpus[owner_id];
    bool removed = false;

    spin_lock(&owner->sched.sleep_lock);
    if (thread->sleep_registered) {
        for (size_t i = 0; i < ARRAY_LEN(owner->sched.sleepers); i++) {
            if (owner->sched.sleepers[i] != thread) continue;
            owner->sched.sleepers[i] = NULL;
            thread->sleep_registered = false;
            removed = true;
            break;
        }
        if (!removed)
            panic("registered sleeper tid=%llu missing from cpu%u",
                  (unsigned long long)thread->id, owner_id);
    }
    spin_unlock(&owner->sched.sleep_lock);

    /* A stale earlier deadline on a remote owner is harmless: its interrupt
     * will rescan and re-arm.  Only this CPU may program its local APIC. */
    if (removed && owner_id == cpu_id())
        timer_rearm_local(owner, monotonic_ns());
    return removed;
}

enum sched_park_deadline_result sched_park_current_until(uint64_t deadline_ns) {
    struct thread *thread = sched_current();
    if (!thread || atomic_load_explicit(&thread->state, memory_order_acquire) !=
                   THREAD_RUNNING)
        return SCHED_PARK_DEADLINE_ERROR;

    irq_disable();
    uint64_t now = monotonic_ns();
    if (now >= deadline_ns) {
        irq_enable();
        return SCHED_PARK_DEADLINE_TIMEOUT;
    }
    if (deadline_ns - now > SCHED_MAX_SLEEP_NS ||
        !sleep_register_local(thread, deadline_ns)) {
        irq_enable();
        return SCHED_PARK_DEADLINE_ERROR;
    }

    sched_park_current();
    irq_disable();
    bool event_won_registry = sleep_cancel(thread);
    now = monotonic_ns();
    irq_enable();
    return !event_won_registry || now >= deadline_ns
        ? SCHED_PARK_DEADLINE_TIMEOUT : SCHED_PARK_DEADLINE_EVENT;
}

int64_t sched_sleep_ns(uint64_t duration_ns) {
    if (!duration_ns) return 0;
    uint64_t now = monotonic_ns();
    if (duration_ns > SCHED_MAX_SLEEP_NS || duration_ns > UINT64_MAX - now)
        return -22;
    uint64_t deadline = now + duration_ns;
    struct thread *thread = sched_current();
    if (!thread || atomic_load_explicit(&thread->state, memory_order_acquire) !=
                   THREAD_RUNNING)
        return -22;
    bool blocked = false;

    for (;;) {
        irq_disable();
        now = monotonic_ns();
        if (now >= deadline) {
            irq_enable();
            return 0;
        }
        if (!sleep_register_local(thread, deadline)) {
            irq_enable();
            return -11;
        }

        /* A spurious permit may make park return immediately.  In that case
         * remove the timer registration and retry against the same absolute
         * deadline instead of turning sleep into a busy wait. */
        if (sched_park_current()) blocked = true;
        irq_disable();
        sleep_cancel(thread);
        now = monotonic_ns();
        irq_enable();
        if (now >= deadline) {
            if (thread->flags & THREAD_FLAG_USER)
                KINFO("sched", "tid=%llu sleep_ns=%llu blocked=%u",
                      (unsigned long long)thread->id,
                      (unsigned long long)duration_ns, blocked);
            return 0;
        }
    }
}

static void wake_expired_sleepers(struct cpu_local *cpu, uint64_t now) {
    spin_lock(&cpu->sched.sleep_lock);
    for (size_t i = 0; i < ARRAY_LEN(cpu->sched.sleepers); i++) {
        struct thread *thread = cpu->sched.sleepers[i];
        if (!thread || thread->sleep_deadline_ns > now) continue;
        cpu->sched.sleepers[i] = NULL;
        thread->sleep_registered = false;
        /* A concurrently completed wait cannot outlive this raw pointer:
         * its cancellation path must acquire sleep_lock before returning. */
        sched_unpark(thread);
    }
    spin_unlock(&cpu->sched.sleep_lock);
}

void sched_timer_interrupt(bool interrupted_user) {
    struct cpu_local *cpu = sched_cpu_current_fast();
    uint64_t now = monotonic_ns();
    wake_expired_sleepers(cpu, now);

    struct thread *current = cpu->sched.current;
    bool quantum_expired = cpu->sched.quantum_deadline_ns &&
                           now >= cpu->sched.quantum_deadline_ns;
    if (!current || !(current->flags & THREAD_FLAG_USER)) {
        cpu->sched.quantum_deadline_ns = 0;
        timer_rearm_local(cpu, now);
        return;
    }

    if (!quantum_expired) {
        timer_rearm_local(cpu, now);
        return;
    }

    /*
     * A quantum can expire while a userspace thread is transiently executing
     * a syscall in CPL0.  Do not preempt kernel code, but re-arm so that the
     * thread cannot return to CPL3 with no future deadline pending.
     */
    cpu->sched.quantum_deadline_ns = now + SCHED_USER_QUANTUM_NS;
    timer_rearm_local(cpu, now);
    if (!interrupted_user) return;

    /* Interrupt gates entered with IF clear; keep it clear until the ISR IRET. */
    sched_reschedule(false, true);
}

NORETURN void sched_cpu_loop(void) {
    for (;;) {
        irq_disable();
        struct cpu_local *cpu = cpu_current();
        service_steal(cpu);
        drain_remote(cpu);
        if (!cpu->sched.runnable_count && !try_direct_steal(cpu))
            take_local_export(cpu);
        if (cpu->sched.runnable_count) {
            irq_enable();
            sched_yield();
            continue;
        }
        request_steal(cpu);
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}

void sched_print(void) {
    for (uint32_t i = 0; i < g_cpu_count; i++) {
        struct cpu_local *cpu = &g_cpus[i];
        kprintf("cpu%u state=%u rq=%u current=%s switches=%llu steals=%llu remote=%llu\n",
                i, (unsigned)cpu_runtime_state_load(i), cpu->sched.runnable_count,
                cpu->sched.current ? cpu->sched.current->name : "none",
                (unsigned long long)cpu->stats.context_switches,
                (unsigned long long)cpu->stats.steals,
                (unsigned long long)cpu->stats.remote_enqueues);
    }
}

void sched_ps(void) {
    kprintf("tid pid mode cpu state prio latency switches name\n");
    spin_lock(&thread_table_lock);
    for (size_t i = 0; i < MANSON_MAX_THREADS; i++) if (thread_table[i]) {
        struct thread *t = thread_table[i];
        kprintf("%llu %llu %s %u %u %u %u %llu %s\n",
                (unsigned long long)t->id,
                (unsigned long long)(t->process ? t->process->id : 0),
                t->flags & THREAD_FLAG_USER ? "user" : "kernel", t->cpu,
                atomic_load_explicit(&t->state, memory_order_relaxed),
                t->priority, t->latency_class,
                (unsigned long long)t->switches, t->name);
    }
    spin_unlock(&thread_table_lock);
}

uint64_t sched_live_threads(void) {
    return atomic_load_explicit(&thread_count, memory_order_relaxed);
}

struct thread *sched_current(void) { return cpu_current()->sched.current; }

static NORETURN void terminate_current_user(void) {
    struct thread *thread = sched_current();
    park_seal_for_death(thread);
    atomic_store_explicit(&thread->state, THREAD_ZOMBIE, memory_order_release);
    atomic_fetch_sub_explicit(&thread_count, 1, memory_order_relaxed);
    for (;;) sched_yield();
}

NORETURN void sched_exit_current(int64_t status) {
    irq_disable();
    struct thread *thread = sched_current();
    if (!thread || !(thread->flags & THREAD_FLAG_USER) || !thread->process)
        panic("sched_exit_current outside a user thread");
    process_record_exit(thread->process, status);
    process_publish_termination(thread->process);
    KINFO("process", "pid=%llu exited status=%lld cpu=%u",
          (unsigned long long)thread->process->id, (long long)status, cpu_id());
    terminate_current_user();
}

NORETURN void sched_fault_current(const struct process_fault *fault) {
    irq_disable();
    struct thread *thread = sched_current();
    if (!thread || !(thread->flags & THREAD_FLAG_USER) || !thread->process || !fault)
        panic("sched_fault_current outside a user thread");
    process_record_fault(thread->process, fault);
    process_publish_termination(thread->process);
    KINFO("process",
          "pid=%llu fault vector=%llu error=%llx rip=%llx address=%llx%s cpu=%u",
          (unsigned long long)thread->process->id,
          (unsigned long long)fault->vector, (unsigned long long)fault->error,
          (unsigned long long)fault->rip, (unsigned long long)fault->address,
          fault->address_valid ? "" : " (n/a)", cpu_id());
    terminate_current_user();
}
