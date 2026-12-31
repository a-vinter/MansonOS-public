#include <manson/selftest.h>
#include <manson/print.h>
#include <manson/boot.h>
#include <manson/framebuffer.h>
#include <manson/early.h>
#include <manson/pmm.h>
#include <manson/heap.h>
#include <manson/ring.h>
#include <manson/vmm.h>
#include <manson/sched.h>
#include <manson/cpu.h>
#include <manson/smp.h>
#include <manson/time.h>
#include <manson/pci.h>
#include <manson/mmio.h>
#include <manson/dma.h>
#include <manson/msix.h>
#include <manson/msi.h>
#include <manson/completion.h>
#include <manson/virtio_rng.h>
#include <manson/virtio_blk.h>
#include <manson/ahci.h>
#include <manson/block.h>
#include <manson/block_registry.h>
#include <manson/volume.h>
#include <manson/gpt.h>
#include <manson/fat32.h>
#include <manson/storage.h>
#include <manson/io.h>
#include <manson/interrupt.h>
#include <manson/apic.h>
#include <manson/vfs.h>
#include <manson/process.h>
#include <manson/string.h>
#include <manson/input.h>
#include <manson/display.h>
#include <manson/syscall.h>
#include <limine.h>

static unsigned failures;
static unsigned skipped;

static void record_test_result(const char *name, enum selftest_result result) {
    const char *status;
    switch (result) {
        case SELFTEST_PASS:
            status = "PASS";
            break;
        case SELFTEST_SKIP:
            status = "SKIP";
            skipped++;
            break;
        default:
            status = "FAIL";
            failures++;
            break;
    }
    kprintf("TEST %s %s\n", name, status);
}

#define TEST(name, expression) do { \
    bool pass_ = (expression); \
    record_test_result(name, pass_ ? SELFTEST_PASS : SELFTEST_FAIL); \
} while (0)

#define TEST_RESULT(name, expression) do { \
    enum selftest_result result_ = (expression); \
    record_test_result(name, result_); \
} while (0)


static bool initramfs_test(void) {
    struct vfs_file init, fault, hello, shell, spin, input_probe, input_exit,
        doom_runtime, display_probe, doom, missing;
    static const uint8_t elf_magic[4] = { 0x7f, 'E', 'L', 'F' };
    return vfs_file_count() == 10 &&
           vfs_lookup("/init", &init) && init.size >= sizeof(elf_magic) &&
           memcmp(init.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/fault_probe", &fault) &&
           fault.size >= sizeof(elf_magic) &&
           memcmp(fault.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/hello", &hello) && hello.size >= sizeof(elf_magic) &&
           memcmp(hello.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/sh", &shell) && shell.size >= sizeof(elf_magic) &&
           memcmp(shell.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/spin_probe", &spin) && spin.size >= sizeof(elf_magic) &&
           memcmp(spin.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/input_probe", &input_probe) &&
           input_probe.size >= sizeof(elf_magic) &&
           memcmp(input_probe.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/input_exit_probe", &input_exit) &&
           input_exit.size >= sizeof(elf_magic) &&
           memcmp(input_exit.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/doom_runtime_probe", &doom_runtime) &&
           doom_runtime.size >= sizeof(elf_magic) &&
           memcmp(doom_runtime.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/display_probe", &display_probe) &&
           display_probe.size >= sizeof(elf_magic) &&
           memcmp(display_probe.data, elf_magic, sizeof(elf_magic)) == 0 &&
           vfs_lookup("/bin/doom", &doom) &&
           doom.size >= sizeof(elf_magic) &&
           memcmp(doom.data, elf_magic, sizeof(elf_magic)) == 0 &&
           !vfs_lookup("/does-not-exist", &missing);
}

static _Atomic uint64_t worker_seen;
static _Atomic uint32_t worker_done;
static _Atomic bool worker_alloc_failed;

static void scheduler_worker(void *arg) {
    uint32_t expected = (uint32_t)(uintptr_t)arg;
    uint32_t actual = cpu_id();
    if (actual == expected) atomic_fetch_or_explicit(&worker_seen, BIT(actual), memory_order_relaxed);
    uint64_t page = pmm_alloc_page();
    void *object = kalloc(64);
    if (!page || !object) atomic_store_explicit(&worker_alloc_failed, true, memory_order_relaxed);
    if (object) kfree(object);
    if (page) pmm_free_page(page);
    for (unsigned i = 0; i < 8; i++) sched_yield();
    atomic_fetch_add_explicit(&worker_done, 1, memory_order_release);
}

static bool scheduler_test(void) {
    atomic_store_explicit(&worker_seen, 0, memory_order_relaxed);
    atomic_store_explicit(&worker_done, 0, memory_order_relaxed);
    atomic_store_explicit(&worker_alloc_failed, false, memory_order_relaxed);
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++)
        if (!kthread_create("selftest", scheduler_worker, (void *)(uintptr_t)cpu,
                            cpu, BIT(cpu), 1, LATENCY_NORMAL)) return false;
    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (atomic_load_explicit(&worker_done, memory_order_acquire) != g_cpu_count) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    uint64_t expected = g_cpu_count == 64 ? UINT64_MAX : BIT(g_cpu_count) - 1;
    return atomic_load_explicit(&worker_seen, memory_order_relaxed) == expected &&
           !atomic_load_explicit(&worker_alloc_failed, memory_order_relaxed);
}

static _Atomic uint32_t capacity_done;

static void scheduler_capacity_worker(void *unused) {
    (void)unused;
    atomic_fetch_add_explicit(&capacity_done, 1, memory_order_release);
}

static bool scheduler_capacity_test(void) {
    uint32_t cpu = cpu_id();
    uintptr_t stacks[MANSON_MAX_THREADS];
    atomic_store_explicit(&capacity_done, 0, memory_order_relaxed);

    /* Kernel execution is non-preemptible, so these pinned workers cannot run
     * until this creator yields.  This deterministically fills both the global
     * physical-thread admission budget and one local scheduler queue. */
    for (uint32_t i = 0; i < MANSON_MAX_THREADS; i++) {
        struct thread *thread = kthread_create("capacity", scheduler_capacity_worker,
                                               NULL, cpu, BIT(cpu), 16,
                                               LATENCY_NORMAL);
        if (!thread) return false;
        stacks[i] = thread->kernel_stack_top - PAGE_SIZE;
    }
    if (kthread_create("capacity-overflow", scheduler_capacity_worker, NULL,
                       cpu, BIT(cpu), 16, LATENCY_NORMAL))
        return false;

    uint64_t deadline = cycles() + time_tsc_hz() * 20;
    while (atomic_load_explicit(&capacity_done, memory_order_acquire) !=
           MANSON_MAX_THREADS) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    uint64_t phys;
    for (size_t i = 0; i < ARRAY_LEN(stacks); i++) {
        while (vmm_translate(stacks[i], &phys, NULL)) {
            sched_yield();
            if (cycles() > deadline) return false;
        }
    }

    /* Reaping, not logical exit, releases admission.  A new object must become
     * creatable only after the full first wave has physically disappeared. */
    struct thread *reuse = kthread_create("capacity-reuse", scheduler_capacity_worker,
                                           NULL, cpu, BIT(cpu), 16,
                                           LATENCY_NORMAL);
    if (!reuse) return false;
    uintptr_t reuse_stack = reuse->kernel_stack_top - PAGE_SIZE;
    while (atomic_load_explicit(&capacity_done, memory_order_acquire) !=
           MANSON_MAX_THREADS + 1U) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    while (vmm_translate(reuse_stack, &phys, NULL)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    kprintf("TEST-DIAG scheduler.capacity admitted=%u overflow=rejected reuse=ok\n",
            MANSON_MAX_THREADS);
    return true;
}

#define KSTACK_REUSE_ITERATIONS 64U
static _Atomic uint32_t kstack_reuse_done;

static void kstack_reuse_worker(void *unused) {
    (void)unused;
    atomic_fetch_add_explicit(&kstack_reuse_done, 1, memory_order_release);
}

static bool kernel_stack_reuse_test(void) {
    uint32_t cpu = cpu_id();
    uintptr_t first_stack = 0;
    atomic_store_explicit(&kstack_reuse_done, 0, memory_order_relaxed);
    uint64_t deadline = cycles() + time_tsc_hz() * 20;

    for (uint32_t iteration = 0; iteration < KSTACK_REUSE_ITERATIONS; iteration++) {
        struct thread *thread = kthread_create("stack-reuse", kstack_reuse_worker,
                                               NULL, cpu, BIT(cpu), 1,
                                               LATENCY_NORMAL);
        if (!thread) return false;

        uintptr_t stack = thread->kernel_stack_top - PAGE_SIZE;
        if (!first_stack) first_stack = stack;
        else if (stack != first_stack) return false;

        uint32_t target = iteration + 1;
        while (atomic_load_explicit(&kstack_reuse_done, memory_order_acquire) <
               target) {
            sched_yield();
            if (cycles() > deadline) return false;
        }

        uint64_t phys;
        while (vmm_translate(stack, &phys, NULL)) {
            sched_yield();
            if (cycles() > deadline) return false;
        }
    }

    kprintf("TEST-DIAG scheduler.stack_reuse iterations=%u stack=%llx reuse=ok\n",
            KSTACK_REUSE_ITERATIONS, (unsigned long long)first_stack);
    return true;
}

static _Atomic bool guarded_stack_done;

static void guarded_stack_worker(void *unused) {
    (void)unused;
    atomic_store_explicit(&guarded_stack_done, true, memory_order_release);
}

static bool guarded_stack_test(void) {
    uint32_t cpu = cpu_id();
    atomic_store_explicit(&guarded_stack_done, false, memory_order_relaxed);
    struct thread *thread = kthread_create("guard-stack", guarded_stack_worker, NULL,
                                           cpu, BIT(cpu), 1, LATENCY_NORMAL);
    if (!thread) return false;

    uintptr_t stack = thread->kernel_stack_top - PAGE_SIZE;
    uintptr_t guard = stack - PAGE_SIZE;
    uint64_t phys, flags;
    bool layout = !vmm_translate(guard, &phys, NULL) &&
                  vmm_translate(stack, &phys, &flags) &&
                  phys == thread->stack_phys &&
                  (flags & (VMM_WRITE | VMM_NX | VMM_USER)) ==
                      (VMM_WRITE | VMM_NX);

    uint64_t deadline = cycles() + time_tsc_hz();
    while (!atomic_load_explicit(&guarded_stack_done, memory_order_acquire)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    /* Same-CPU zombie return passes through the deferred reaper before here. */
    bool unmapped_after_reap = !vmm_translate(stack, &phys, NULL);
    return layout && unmapped_after_reap;
}

static _Atomic bool remote_free_done;
static void *remote_free_object;

static void remote_free_worker(void *unused) {
    (void)unused;
    kfree(remote_free_object);
    atomic_store_explicit(&remote_free_done, true, memory_order_release);
}

static bool heap_remote_test(void) {
    if (g_cpu_count < 2) return true;
    remote_free_object = kalloc(64);
    if (!remote_free_object) return false;
    atomic_store_explicit(&remote_free_done, false, memory_order_relaxed);
    if (!kthread_create("heap-remote", remote_free_worker, NULL, 1, BIT(1), 1,
                        LATENCY_NORMAL)) return false;
    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (!atomic_load_explicit(&remote_free_done, memory_order_acquire)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    void *reused = kalloc(64);
    bool ok = reused == remote_free_object;
    if (reused) kfree(reused);
    return ok;
}

static _Atomic uint32_t steal_done;
static _Atomic uint64_t steal_seen;
static void steal_worker(void *unused) {
    (void)unused;
    atomic_fetch_or_explicit(&steal_seen, BIT(cpu_id()), memory_order_relaxed);
    atomic_fetch_add_explicit(&steal_done, 1, memory_order_release);
}

static bool scheduler_steal_test(void) {
    if (g_cpu_count < 2) return true;
    atomic_store_explicit(&steal_done, 0, memory_order_relaxed);
    atomic_store_explicit(&steal_seen, 0, memory_order_relaxed);
    uint64_t affinity = g_cpu_count == 64 ? UINT64_MAX : BIT(g_cpu_count) - 1;
    for (unsigned i = 0; i < 16; i++)
        if (!kthread_create("stealable", steal_worker, NULL, 0, affinity, 0,
                            LATENCY_BACKGROUND)) return false;
    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (atomic_load_explicit(&steal_done, memory_order_acquire) != 16) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    uint64_t seen = atomic_load_explicit(&steal_seen, memory_order_relaxed);
    uint64_t steals = 0;
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) steals += g_cpus[cpu].stats.steals;
    kprintf("TEST-DIAG scheduler.steal cpu_mask=%llx steals=%llu\n",
            (unsigned long long)seen, (unsigned long long)steals);
    return (seen & (seen - 1)) != 0 && steals > 0;
}

#define PARK_RACE_ITERATIONS 256U
static _Atomic(struct thread *) park_race_target;
static _Atomic uint32_t park_race_phase;
static _Atomic uint32_t park_race_ack;
static _Atomic uint32_t park_race_done;
static _Atomic bool park_race_failed;
static _Atomic uintptr_t park_race_stacks[2];

static bool park_race_wait_u32(_Atomic uint32_t *value, uint32_t target) {
    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (atomic_load_explicit(value, memory_order_acquire) < target) {
        cpu_pause();
        if (cycles() > deadline) return false;
    }
    return true;
}

static void park_race_parker(void *unused) {
    (void)unused;
    struct thread *current = sched_current();
    atomic_store_explicit(&park_race_stacks[0],
                          current->kernel_stack_top - PAGE_SIZE,
                          memory_order_relaxed);
    atomic_store_explicit(&park_race_target, current, memory_order_release);

    for (uint32_t iteration = 1; iteration <= PARK_RACE_ITERATIONS; iteration++) {
        atomic_store_explicit(&park_race_phase, iteration, memory_order_release);
        if (iteration & 1U) {
            /* CPU1 deposits and coalesces a permit while we are still RUNNING. */
            if (!park_race_wait_u32(&park_race_ack, iteration) ||
                sched_park_current()) {
                atomic_store_explicit(&park_race_failed, true,
                                      memory_order_relaxed);
                break;
            }
        } else {
            /* CPU1 waits until the incoming context has finalized BLOCKED. */
            if (!sched_park_current() ||
                !park_race_wait_u32(&park_race_ack, iteration)) {
                atomic_store_explicit(&park_race_failed, true,
                                      memory_order_relaxed);
                break;
            }
        }
    }
    atomic_fetch_add_explicit(&park_race_done, 1, memory_order_release);
}

static void park_race_waker(void *unused) {
    (void)unused;
    struct thread *current = sched_current();
    atomic_store_explicit(&park_race_stacks[1],
                          current->kernel_stack_top - PAGE_SIZE,
                          memory_order_relaxed);
    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    struct thread *target;
    while (!(target = atomic_load_explicit(&park_race_target,
                                            memory_order_acquire))) {
        cpu_pause();
        if (cycles() > deadline) goto failed;
    }

    for (uint32_t iteration = 1; iteration <= PARK_RACE_ITERATIONS; iteration++) {
        if (!park_race_wait_u32(&park_race_phase, iteration)) goto failed;
        if (iteration & 1U) {
            bool first = sched_unpark(target);
            bool duplicate = sched_unpark(target);
            if (!first || duplicate) goto failed;
        } else {
            deadline = cycles() + time_tsc_hz() * 10;
            while (atomic_load_explicit(&target->state,
                                        memory_order_acquire) != THREAD_BLOCKED) {
                cpu_pause();
                if (cycles() > deadline) goto failed;
            }
            if (!sched_unpark(target)) goto failed;
        }
        atomic_store_explicit(&park_race_ack, iteration, memory_order_release);
    }
    atomic_fetch_add_explicit(&park_race_done, 1, memory_order_release);
    return;

failed:
    atomic_store_explicit(&park_race_failed, true, memory_order_relaxed);
    /* Do not strand the parker if this side diagnosed a failed interleaving. */
    target = atomic_load_explicit(&park_race_target, memory_order_acquire);
    if (target) sched_unpark(target);
    atomic_store_explicit(&park_race_ack, UINT32_MAX, memory_order_release);
    atomic_fetch_add_explicit(&park_race_done, 1, memory_order_release);
}

static bool scheduler_park_unpark_test(void) {
    if (g_cpu_count < 2) return true;
    uint32_t park_cpu = cpu_id();
    uint32_t wake_cpu = (park_cpu + 1) % g_cpu_count;
    atomic_store_explicit(&park_race_target, NULL, memory_order_relaxed);
    atomic_store_explicit(&park_race_phase, 0, memory_order_relaxed);
    atomic_store_explicit(&park_race_ack, 0, memory_order_relaxed);
    atomic_store_explicit(&park_race_done, 0, memory_order_relaxed);
    atomic_store_explicit(&park_race_failed, false, memory_order_relaxed);
    atomic_store_explicit(&park_race_stacks[0], 0, memory_order_relaxed);
    atomic_store_explicit(&park_race_stacks[1], 0, memory_order_relaxed);

    if (!kthread_create("park-waker", park_race_waker, NULL, wake_cpu,
                        BIT(wake_cpu), 1, LATENCY_NORMAL) ||
        !kthread_create("park-parker", park_race_parker, NULL, park_cpu,
                        BIT(park_cpu), 1, LATENCY_NORMAL))
        return false;

    uint64_t deadline = cycles() + time_tsc_hz() * 20;
    while (atomic_load_explicit(&park_race_done, memory_order_acquire) != 2) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    uintptr_t parker_stack = atomic_load_explicit(&park_race_stacks[0],
                                                   memory_order_relaxed);
    uintptr_t waker_stack = atomic_load_explicit(&park_race_stacks[1],
                                                  memory_order_relaxed);
    uint64_t phys;
    while ((parker_stack && vmm_translate(parker_stack, &phys, NULL)) ||
           (waker_stack && vmm_translate(waker_stack, &phys, NULL))) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    kprintf("TEST-DIAG scheduler.park_unpark iterations=%u park_cpu=%u wake_cpu=%u\n",
            PARK_RACE_ITERATIONS, park_cpu, wake_cpu);
    return !atomic_load_explicit(&park_race_failed, memory_order_relaxed) &&
           atomic_load_explicit(&park_race_phase, memory_order_relaxed) ==
               PARK_RACE_ITERATIONS &&
           atomic_load_explicit(&park_race_ack, memory_order_relaxed) ==
               PARK_RACE_ITERATIONS;
}

static _Atomic bool sleep_worker_done;
static _Atomic bool sleep_worker_failed;
static _Atomic uint64_t sleep_worker_elapsed;

static void scheduler_sleep_worker(void *unused) {
    (void)unused;
    uint64_t start = monotonic_ns();
    int64_t result = sched_sleep_ns(2000000);
    uint64_t elapsed = monotonic_ns() - start;
    atomic_store_explicit(&sleep_worker_elapsed, elapsed, memory_order_relaxed);
    if (result != 0 || elapsed < 2000000)
        atomic_store_explicit(&sleep_worker_failed, true, memory_order_relaxed);
    atomic_store_explicit(&sleep_worker_done, true, memory_order_release);
}

static bool scheduler_sleep_test(void) {
    uint32_t sleep_cpu = g_cpu_count > 1 ? 1 : 0;
    atomic_store_explicit(&sleep_worker_done, false, memory_order_relaxed);
    atomic_store_explicit(&sleep_worker_failed, false, memory_order_relaxed);
    atomic_store_explicit(&sleep_worker_elapsed, 0, memory_order_relaxed);
    struct thread *thread = kthread_create("sleep-test", scheduler_sleep_worker,
                                           NULL, sleep_cpu, BIT(sleep_cpu), 1,
                                           LATENCY_NORMAL);
    if (!thread) return false;
    uintptr_t stack = thread->kernel_stack_top - PAGE_SIZE;
    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (!atomic_load_explicit(&sleep_worker_done, memory_order_acquire)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    uint64_t phys;
    while (vmm_translate(stack, &phys, NULL)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    kprintf("TEST-DIAG scheduler.sleep cpu=%u elapsed_ns=%llu\n", sleep_cpu,
            (unsigned long long)atomic_load_explicit(&sleep_worker_elapsed,
                                                     memory_order_relaxed));
    return !atomic_load_explicit(&sleep_worker_failed, memory_order_relaxed);
}

enum { POLICY_CLASSIFY_CASES = 7 };
static _Atomic uint32_t policy_classify_done;

static void scheduler_policy_classify_worker(void *unused) {
    (void)unused;
    atomic_fetch_add_explicit(&policy_classify_done, 1, memory_order_release);
}

static bool scheduler_policy_classify_test(void) {
    static const struct {
        uint32_t priority;
        enum latency_class latency;
    } cases[POLICY_CLASSIFY_CASES] = {
        { 16, LATENCY_NORMAL },
        { 16, LATENCY_INTERACTIVE },
        { 16, LATENCY_BACKGROUND },
        { 31, LATENCY_NORMAL },
        {  0, LATENCY_NORMAL },
        {  0, LATENCY_INTERACTIVE },
        { 31, LATENCY_BACKGROUND },
    };

    uint32_t cpu = cpu_id();
    struct thread *threads[POLICY_CLASSIFY_CASES];
    uintptr_t stacks[POLICY_CLASSIFY_CASES];
    size_t created = 0;
    bool ok = true;
    atomic_store_explicit(&policy_classify_done, 0, memory_order_relaxed);

    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        threads[i] = kthread_create("policy-classify",
                                    scheduler_policy_classify_worker, NULL,
                                    cpu, BIT(cpu), cases[i].priority,
                                    cases[i].latency);
        if (!threads[i]) {
            ok = false;
            break;
        }
        stacks[i] = threads[i]->kernel_stack_top - PAGE_SIZE;
        created++;
    }

    if (created == ARRAY_LEN(cases)) {
        uint8_t normal = threads[0]->sched_band;
        uint8_t interactive = threads[1]->sched_band;
        uint8_t background = threads[2]->sched_band;
        ok = ok && normal != interactive && normal != background &&
             interactive != background;
        ok = ok && threads[3]->sched_band == interactive &&
             threads[4]->sched_band == background &&
             threads[5]->sched_band == interactive &&
             threads[6]->sched_band == background;
    } else {
        ok = false;
    }

    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (atomic_load_explicit(&policy_classify_done, memory_order_acquire) !=
           created) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    uint64_t phys;
    for (size_t i = 0; i < created; i++) {
        while (vmm_translate(stacks[i], &phys, NULL)) {
            sched_yield();
            if (cycles() > deadline) return false;
        }
    }

    if (ok)
        kprintf("TEST-DIAG scheduler.policy_classify cases=%u explicit_override=ok normal_extremes=ok\n",
                POLICY_CLASSIFY_CASES);
    return ok;
}

enum { POLICY_TRACE_LENGTH = 49, POLICY_WORKERS = 6 };
static _Atomic uint32_t policy_trace_pos;
static _Atomic uint32_t policy_workers_done;
static uint8_t policy_trace[POLICY_TRACE_LENGTH];
static struct thread *policy_waiter;

static void scheduler_policy_worker(void *arg) {
    uint8_t band = (uint8_t)(uintptr_t)arg;
    for (unsigned i = 0; i < 70; i++) {
        uint32_t pos = atomic_fetch_add_explicit(&policy_trace_pos, 1,
                                                 memory_order_relaxed);
        if (pos < ARRAY_LEN(policy_trace)) policy_trace[pos] = band;
        sched_yield();
    }
    if (atomic_fetch_add_explicit(&policy_workers_done, 1,
                                  memory_order_acq_rel) + 1 == POLICY_WORKERS)
        sched_unpark(policy_waiter);
}

static bool scheduler_policy_test(void) {
    enum { NORMAL = 0, INTERACTIVE = 1, BACKGROUND = 2 };
    uint32_t cpu = cpu_id();
    atomic_store_explicit(&policy_trace_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&policy_workers_done, 0, memory_order_relaxed);
    memset(policy_trace, 0xff, sizeof(policy_trace));
    policy_waiter = sched_current();

    struct thread *threads[POLICY_WORKERS];
    threads[0] = kthread_create("policy-normal", scheduler_policy_worker,
                                (void *)(uintptr_t)NORMAL, cpu, BIT(cpu), 16,
                                LATENCY_NORMAL);
    threads[1] = kthread_create("policy-interactive", scheduler_policy_worker,
                                (void *)(uintptr_t)INTERACTIVE, cpu, BIT(cpu), 16,
                                LATENCY_INTERACTIVE);
    threads[2] = kthread_create("policy-background", scheduler_policy_worker,
                                (void *)(uintptr_t)BACKGROUND, cpu, BIT(cpu), 16,
                                LATENCY_BACKGROUND);
    /* A high priority normal thread is promoted into the interactive band. */
    threads[3] = kthread_create("policy-priority", scheduler_policy_worker,
                                (void *)(uintptr_t)INTERACTIVE, cpu, BIT(cpu), 31,
                                LATENCY_NORMAL);
    threads[4] = kthread_create("policy-normal-2", scheduler_policy_worker,
                                (void *)(uintptr_t)NORMAL, cpu, BIT(cpu), 16,
                                LATENCY_NORMAL);
    threads[5] = kthread_create("policy-background-2", scheduler_policy_worker,
                                (void *)(uintptr_t)BACKGROUND, cpu, BIT(cpu), 16,
                                LATENCY_BACKGROUND);
    for (size_t i = 0; i < ARRAY_LEN(threads); i++) if (!threads[i]) return false;

    uintptr_t stacks[POLICY_WORKERS];
    for (size_t i = 0; i < ARRAY_LEN(threads); i++)
        stacks[i] = threads[i]->kernel_stack_top - PAGE_SIZE;
    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (atomic_load_explicit(&policy_workers_done, memory_order_acquire) !=
           POLICY_WORKERS) {
        sched_park_current();
        if (cycles() > deadline) return false;
    }

    uint64_t phys;
    for (size_t i = 0; i < ARRAY_LEN(stacks); i++) {
        while (vmm_translate(stacks[i], &phys, NULL)) {
            sched_yield();
            if (cycles() > deadline) return false;
        }
    }

    uint32_t counts[3] = {0};
    for (size_t i = 0; i < ARRAY_LEN(policy_trace); i++) {
        if (policy_trace[i] >= ARRAY_LEN(counts)) return false;
        counts[policy_trace[i]]++;
    }
    kprintf("TEST-DIAG scheduler.policy window=%u interactive=%u normal=%u background=%u\n",
            POLICY_TRACE_LENGTH, counts[INTERACTIVE], counts[NORMAL],
            counts[BACKGROUND]);
    return counts[INTERACTIVE] == 28 && counts[NORMAL] == 14 &&
           counts[BACKGROUND] == 7;
}

static _Atomic uint32_t tlb_shootdown_phase;
static _Atomic uint64_t tlb_shootdown_first;
static _Atomic uint64_t tlb_shootdown_second;

#define TLB_SHOOTDOWN_TEST_VA 0xffffff0000001000ULL
#define TLB_SHOOTDOWN_VALUE_A 0x1122334455667788ULL
#define TLB_SHOOTDOWN_VALUE_B 0x8877665544332211ULL

static void tlb_shootdown_worker(void *unused) {
    (void)unused;
    while (atomic_load_explicit(&tlb_shootdown_phase,
                                memory_order_acquire) < 1)
        cpu_pause();

    uint64_t first = *(volatile uint64_t *)TLB_SHOOTDOWN_TEST_VA;
    atomic_store_explicit(&tlb_shootdown_first, first, memory_order_relaxed);
    atomic_store_explicit(&tlb_shootdown_phase, 2, memory_order_release);

    while (atomic_load_explicit(&tlb_shootdown_phase,
                                memory_order_acquire) < 3)
        cpu_pause();

    uint64_t second = *(volatile uint64_t *)TLB_SHOOTDOWN_TEST_VA;
    atomic_store_explicit(&tlb_shootdown_second, second, memory_order_relaxed);
    atomic_store_explicit(&tlb_shootdown_phase, 4, memory_order_release);
}

static bool tlb_shootdown_test(void) {
    if (g_cpu_count < 2) return true;

    uint64_t first_phys = pmm_alloc_page();
    uint64_t second_phys = pmm_alloc_page();
    if (!first_phys || !second_phys) {
        if (first_phys) pmm_free_page(first_phys);
        if (second_phys) pmm_free_page(second_phys);
        return false;
    }

    *(uint64_t *)phys_to_hhdm(first_phys) = TLB_SHOOTDOWN_VALUE_A;
    *(uint64_t *)phys_to_hhdm(second_phys) = TLB_SHOOTDOWN_VALUE_B;
    atomic_store_explicit(&tlb_shootdown_phase, 0, memory_order_relaxed);
    atomic_store_explicit(&tlb_shootdown_first, 0, memory_order_relaxed);
    atomic_store_explicit(&tlb_shootdown_second, 0, memory_order_relaxed);

    bool mapped = vmm_map4k(TLB_SHOOTDOWN_TEST_VA, first_phys,
                            VMM_WRITE | VMM_NX);
    if (!mapped) {
        pmm_free_page(first_phys);
        pmm_free_page(second_phys);
        return false;
    }

    struct thread *worker = kthread_create("tlb-shootdown",
                                            tlb_shootdown_worker, NULL,
                                            1, BIT(1), 16, LATENCY_NORMAL);
    if (!worker) {
        vmm_unmap(TLB_SHOOTDOWN_TEST_VA);
        pmm_free_page(first_phys);
        pmm_free_page(second_phys);
        return false;
    }
    uintptr_t worker_stack = worker->kernel_stack_top - PAGE_SIZE;
    atomic_store_explicit(&tlb_shootdown_phase, 1, memory_order_release);

    uint64_t deadline = cycles() + time_tsc_hz() * 10;
    while (atomic_load_explicit(&tlb_shootdown_phase,
                                memory_order_acquire) < 2) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    bool ok = atomic_load_explicit(&tlb_shootdown_first, memory_order_relaxed) ==
              TLB_SHOOTDOWN_VALUE_A;
    ok = ok && vmm_unmap(TLB_SHOOTDOWN_TEST_VA);
    ok = ok && vmm_map4k(TLB_SHOOTDOWN_TEST_VA, second_phys,
                         VMM_WRITE | VMM_NX);
    atomic_store_explicit(&tlb_shootdown_phase, 3, memory_order_release);

    while (atomic_load_explicit(&tlb_shootdown_phase,
                                memory_order_acquire) < 4) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    ok = ok && atomic_load_explicit(&tlb_shootdown_second,
                                    memory_order_relaxed) ==
               TLB_SHOOTDOWN_VALUE_B;

    if (!vmm_unmap(TLB_SHOOTDOWN_TEST_VA)) ok = false;
    pmm_free_page(first_phys);
    pmm_free_page(second_phys);

    uint64_t translated;
    while (vmm_translate(worker_stack, &translated, NULL)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    if (ok)
        kprintf("TEST-DIAG memory.tlb_shootdown remote_cpu=1 stale_translation=cleared reuse=ok\n");
    return ok;
}

static bool time_scale_test(void) {
    bool ok = time_ns_to_ticks_ceil(0, 3000000000ULL) == 0 &&
              time_ns_to_ticks_ceil(1, 1) == 1 &&
              time_ns_to_ticks_ceil(1, 3000000000ULL) == 3 &&
              time_ns_to_ticks_ceil(1000000000ULL, 1) == 1 &&
              time_ns_to_ticks_ceil(1000000000ULL, 3000000000ULL) ==
                  3000000000ULL &&
              time_ns_to_ticks_ceil(333333333ULL, 3) == 1 &&
              time_ns_to_ticks_ceil(333333334ULL, 3) == 2 &&
              time_ns_to_ticks_ceil(500000000ULL, 2500000000ULL) ==
                  1250000000ULL &&
              time_ns_to_ticks_ceil(UINT64_MAX, UINT64_MAX) == UINT64_MAX;
    if (ok)
        kprintf("TEST-DIAG timer.scale ceil=ok sub_us=ok saturation=ok\n");
    return ok;
}

static bool time_tsc_sync_test(void) {
    bool ok = time_tsc_synchronized();
    if (ok)
        kprintf("TEST-DIAG time.tsc_sync cpus=%u max_error_ns=%llu best_rtt_ns=%llu invariant=%u\n",
                g_cpu_count, (unsigned long long)time_tsc_max_error_ns(),
                (unsigned long long)time_tsc_max_rtt_ns(),
                g_cpu_features.invariant_tsc);
    return ok;
}

static bool timer_test(void) {
    uint64_t before = cpu_current()->stats.timer_events;
    timer_arm_ns(1000000);
    uint64_t deadline = cycles() + time_tsc_hz();
    while (cpu_current()->stats.timer_events == before) {
        irq_enable(); cpu_pause();
        if (cycles() > deadline) return false;
    }
    return true;
}

static bool vmm_test(void) {
    uint64_t phys = pmm_alloc_page(), translated, flags;
    if (!phys) return false;
    uintptr_t virt = 0xffffc00000000000ULL;
    bool ok = vmm_map4k(virt, phys, VMM_WRITE | VMM_NX) &&
              vmm_translate(virt, &translated, &flags) && translated == phys &&
              (flags & VMM_NX) && vmm_protect(virt, VMM_NX) && vmm_unmap(virt) &&
              !vmm_translate(virt, &translated, &flags);
    pmm_free_page(phys);
    uintptr_t huge_virt = 0xffffc00000200000ULL;
    ok = ok && vmm_map2m(huge_virt, 2 * MiB, VMM_WRITE | VMM_NX) &&
         vmm_translate(huge_virt + 0x1234, &translated, &flags) &&
         translated == 2 * MiB + 0x1234 && (flags & VMM_HUGE) &&
         vmm_protect(huge_virt, VMM_NX) && vmm_unmap(huge_virt) &&
         !vmm_translate(huge_virt, &translated, &flags);
    return ok;
}

static bool address_space_test(void) {
    struct vmm_space space;
    if (!vmm_space_create_user(&space)) return false;
    uint64_t phys = pmm_alloc_page(), translated, flags;
    if (!phys) { vmm_space_destroy(&space); return false; }
    uintptr_t user = 0x400000;
    bool ok = !vmm_space_translate(&space, user, &translated, &flags) &&
              vmm_space_map4k(&space, user, phys, VMM_USER | VMM_WRITE | VMM_NX) &&
              vmm_space_translate(&space, user, &translated, &flags) &&
              translated == phys && (flags & (VMM_USER | VMM_WRITE | VMM_NX)) ==
                                    (VMM_USER | VMM_WRITE | VMM_NX);
    uint64_t kernel_phys, user_space_kernel_phys;
    ok = ok && vmm_translate((uintptr_t)vmm_test, &kernel_phys, NULL) &&
         vmm_space_translate(&space, (uintptr_t)vmm_test,
                             &user_space_kernel_phys, NULL) &&
         kernel_phys == user_space_kernel_phys;
    if (vmm_space_translate(&space, user, &translated, &flags))
        vmm_space_unmap(&space, user);
    pmm_free_page(phys);
    vmm_space_destroy(&space);
    return ok;
}

bool selftest_run(void) {
    failures = 0;
    skipped = 0;
    kprintf("\nSELFTEST BEGIN\n");
    TEST("boot.memmap", g_boot.memmap && g_boot.memmap->entry_count > 0);
    TEST("boot.hhdm_range", boot_hhdm_range_selftest());
    TEST("boot.framebuffer", fb_available());
    TEST("display.owner", display_selftest());
    TEST("arch.smp_topology", smp_topology_selftest());
    TEST("arch.ist_paranoid", interrupt_ist_selftest());
    TEST("interrupt.dynamic", irq_registration_selftest());
    TEST("arch.ioapic", ioapic_platform_selftest());
    TEST("input.ps2_set1", keyboard_selftest());
    TEST("input.ps2_mouse", ps2_mouse_selftest());
    TEST("vfs.initramfs", initramfs_test());
    TEST("vfs.pathname", vfs_path_selftest());
    void *early = early_alloc(257, 64);
    TEST("memory.early", early && ((uintptr_t)early & 63) == 0);
    TEST("memory.pmm", pmm_selftest());
    TEST("memory.heap", heap_selftest());
    TEST("memory.vmm", vmm_test());
    TEST("memory.mmio", mmio_selftest());
    TEST("memory.dma", dma_selftest());
    TEST("memory.address_space", address_space_test());
    TEST("process.elf_overlap", process_elf_selftest());
    TEST("process.user_copy", process_user_copy_selftest());
    TEST("process.file_random_access", process_file_random_access_selftest());
    TEST("process.vm", process_vm_selftest());
    TEST("ring.spsc", ring_selftest());
    TEST("input.queue", input_queue_selftest());
    TEST("input.owner", input_owner_selftest());
    TEST("ring.mpmc", mpmc_selftest());
    TEST("scheduler.capacity", scheduler_capacity_test());
    TEST("scheduler.per_cpu", scheduler_test());
    TEST("memory.tlb_shootdown", tlb_shootdown_test());
    TEST("scheduler.stack_reuse", kernel_stack_reuse_test());
    TEST("scheduler.guard_stack", guarded_stack_test());
    TEST("memory.heap_remote", heap_remote_test());
    TEST("scheduler.steal", scheduler_steal_test());
    TEST("scheduler.park_unpark", scheduler_park_unpark_test());
    TEST("input.blocking", input_blocking_selftest());
    TEST("input.syscall", syscall_input_selftest());
    TEST("scheduler.sleep", scheduler_sleep_test());
    TEST("driver.completion", completion_selftest());
    TEST("scheduler.policy_classify", scheduler_policy_classify_test());
    TEST("scheduler.policy", scheduler_policy_test());
    TEST("timer.scale", time_scale_test());
    TEST("time.tsc_sync", time_tsc_sync_test());
    TEST("timer.event", timer_test());
    TEST("arch.pci_config", pci_platform_selftest());
    TEST_RESULT("pci.driver_substrate", pci_driver_substrate_selftest());
    TEST_RESULT("pci.msix", pci_msix_selftest());
    TEST("pci.msi", pci_msi_selftest());
    bool virtio_applicable = pci_virtio_count() != 0;
    TEST_RESULT("driver.virtio_rng",
                virtio_applicable ?
                    (virtio_rng_selftest() ? SELFTEST_PASS : SELFTEST_FAIL) :
                    SELFTEST_SKIP);
    TEST("block.core", block_selftest());
    TEST("block.registry", block_registry_selftest());
    TEST("volume.registry", volume_registry_selftest());
    TEST("gpt.parser", gpt_selftest());
    TEST("fat32.parser", fat32_selftest());
    TEST("fat32.read", fat32_read_selftest());
    TEST("fat32.write", fat32_write_selftest());
    TEST_RESULT("driver.virtio_blk",
                virtio_applicable ?
                    (virtio_blk_selftest() ? SELFTEST_PASS : SELFTEST_FAIL) :
                    SELFTEST_SKIP);
    TEST_RESULT("block.virtio",
                virtio_applicable ?
                    (virtio_blk_block_selftest() ? SELFTEST_PASS : SELFTEST_FAIL) :
                    SELFTEST_SKIP);
    TEST_RESULT("driver.ahci", ahci_selftest());
    TEST_RESULT("block.ahci", ahci_block_selftest());
    bool storage_ready = storage_init();
    TEST("block.publication", storage_ready && storage_selftest());
    enum vfs_storage_mount_result fat_mount = storage_ready
        ? vfs_mount_storage() : VFS_STORAGE_ERROR;
    TEST_RESULT("fat32.vfs",
                fat_mount == VFS_STORAGE_MOUNTED
                    ? (vfs_fat32_selftest() ? SELFTEST_PASS : SELFTEST_FAIL)
                    : fat_mount == VFS_STORAGE_NOT_FOUND
                        ? SELFTEST_SKIP : SELFTEST_FAIL);
    TEST("pci.present", pci_device_count() > 0);
    TEST_RESULT("pci.virtio",
                virtio_applicable ? SELFTEST_PASS : SELFTEST_SKIP);
    bool all_cpus_ready = smp_online_count() == g_cpu_count;
    for (uint32_t i = 0; i < g_cpu_count && all_cpus_ready; i++)
        all_cpus_ready = cpu_is_ready(i);
    TEST("smp.online", g_cpu_count > 0 && all_cpus_ready);
    kprintf("TEST RESULT %s failures=%u skipped=%u\n\n",
            failures ? "FAIL" : "PASS", failures, skipped);
    return failures == 0;
}
