#include <manson/completion.h>
#include <manson/sched.h>
#include <manson/time.h>
#include <manson/io.h>
#include <manson/cpu.h>
#include <manson/vmm.h>
#include <manson/print.h>

#define COMPLETION_WAITER_NONE 0U
#define COMPLETION_WAITER_CLAIMED 1U
#define COMPLETION_TEST_ITERATIONS 128U
#define COMPLETION_TEST_TIMEOUT_NS 1000000000ULL

void completion_init(struct completion *completion) {
    if (!completion) return;
    atomic_init(&completion->tokens, 0);
    atomic_init(&completion->waiter, COMPLETION_WAITER_NONE);
}

static bool token_take(struct completion *completion) {
    uint32_t tokens = atomic_load_explicit(&completion->tokens,
                                           memory_order_acquire);
    while (tokens) {
        if (atomic_compare_exchange_weak_explicit(
                &completion->tokens, &tokens, tokens - 1U,
                memory_order_acq_rel, memory_order_acquire))
            return true;
    }
    return false;
}

static void waiter_claim_wait(struct completion *completion) {
    while (atomic_load_explicit(&completion->waiter, memory_order_acquire) ==
           COMPLETION_WAITER_CLAIMED)
        cpu_pause();
}

bool completion_complete(struct completion *completion) {
    if (!completion) return false;
    uint32_t tokens = atomic_load_explicit(&completion->tokens,
                                           memory_order_relaxed);
    for (;;) {
        if (tokens == UINT32_MAX) return false;
        if (atomic_compare_exchange_weak_explicit(
                &completion->tokens, &tokens, tokens + 1U,
                memory_order_release, memory_order_relaxed))
            break;
    }

    uintptr_t waiter = atomic_load_explicit(&completion->waiter,
                                             memory_order_acquire);
    while (waiter > COMPLETION_WAITER_CLAIMED) {
        if (!atomic_compare_exchange_weak_explicit(
                &completion->waiter, &waiter, COMPLETION_WAITER_CLAIMED,
                memory_order_acq_rel, memory_order_acquire))
            continue;
        sched_unpark((struct thread *)waiter);
        atomic_store_explicit(&completion->waiter, COMPLETION_WAITER_NONE,
                              memory_order_release);
        break;
    }
    return true;
}

int completion_wait_timeout(struct completion *completion, uint64_t timeout_ns) {
    if (!completion) return COMPLETION_INVALID;
    if (token_take(completion)) return COMPLETION_OK;
    if (!timeout_ns) return COMPLETION_TIMEOUT;
    uint64_t now = monotonic_ns();
    if (timeout_ns > UINT64_MAX - now) return COMPLETION_INVALID;
    uint64_t deadline = now + timeout_ns;
    struct thread *current = sched_current();
    if (!current) return COMPLETION_INVALID;
    uintptr_t self = (uintptr_t)current;
    if (self <= COMPLETION_WAITER_CLAIMED) return COMPLETION_INVALID;

    for (;;) {
        uintptr_t expected = COMPLETION_WAITER_NONE;
        if (!atomic_compare_exchange_strong_explicit(
                &completion->waiter, &expected, self, memory_order_acq_rel,
                memory_order_acquire)) {
            if (expected == COMPLETION_WAITER_CLAIMED) {
                waiter_claim_wait(completion);
                if (token_take(completion)) return COMPLETION_OK;
                continue;
            }
            return COMPLETION_BUSY;
        }

        if (token_take(completion)) {
            expected = self;
            if (!atomic_compare_exchange_strong_explicit(
                    &completion->waiter, &expected, COMPLETION_WAITER_NONE,
                    memory_order_acq_rel, memory_order_acquire))
                waiter_claim_wait(completion);
            return COMPLETION_OK;
        }

        enum sched_park_deadline_result wake =
            sched_park_current_until(deadline);
        expected = self;
        if (!atomic_compare_exchange_strong_explicit(
                &completion->waiter, &expected, COMPLETION_WAITER_NONE,
                memory_order_acq_rel, memory_order_acquire)) {
            if (expected == COMPLETION_WAITER_CLAIMED)
                waiter_claim_wait(completion);
            if (token_take(completion)) return COMPLETION_OK;
        } else if (token_take(completion)) {
            return COMPLETION_OK;
        }
        if (wake == SCHED_PARK_DEADLINE_TIMEOUT || monotonic_ns() >= deadline)
            return COMPLETION_TIMEOUT;
        if (wake == SCHED_PARK_DEADLINE_ERROR) return COMPLETION_INVALID;
    }
}

static struct completion test_completion;
static _Atomic uint32_t test_phase;
static _Atomic uint32_t test_ack;
static _Atomic bool test_failed;
static _Atomic bool test_done;

static void completion_test_worker(void *unused) {
    (void)unused;
    for (uint32_t iteration = 1; iteration <= COMPLETION_TEST_ITERATIONS;
         iteration++) {
        atomic_store_explicit(&test_phase, iteration, memory_order_release);
        if (completion_wait_timeout(&test_completion,
                                    COMPLETION_TEST_TIMEOUT_NS) != COMPLETION_OK) {
            atomic_store_explicit(&test_failed, true, memory_order_relaxed);
            break;
        }
        atomic_store_explicit(&test_ack, iteration, memory_order_release);
    }
    atomic_store_explicit(&test_done, true, memory_order_release);
}

static bool wait_counter(_Atomic uint32_t *counter, uint32_t value,
                         uint64_t deadline) {
    while (atomic_load_explicit(counter, memory_order_acquire) < value) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    return true;
}

bool completion_selftest(void) {
    struct completion immediate;
    completion_init(&immediate);
    if (!completion_complete(&immediate) ||
        completion_wait_timeout(&immediate, 0) != COMPLETION_OK ||
        completion_wait_timeout(&immediate, 0) != COMPLETION_TIMEOUT)
        return false;

    completion_init(&test_completion);
    atomic_store_explicit(&test_phase, 0, memory_order_relaxed);
    atomic_store_explicit(&test_ack, 0, memory_order_relaxed);
    atomic_store_explicit(&test_failed, false, memory_order_relaxed);
    atomic_store_explicit(&test_done, false, memory_order_relaxed);
    uint32_t worker_cpu = g_cpu_count > 1 ? 1 : 0;
    struct thread *worker = kthread_create(
        "completion", completion_test_worker, NULL, worker_cpu, BIT(worker_cpu),
        1, LATENCY_NORMAL);
    if (!worker) return false;
    uintptr_t worker_stack = worker->kernel_stack_top - PAGE_SIZE;
    uint64_t deadline = cycles() + time_tsc_hz() * 10U;
    for (uint32_t iteration = 1; iteration <= COMPLETION_TEST_ITERATIONS;
         iteration++) {
        if (!wait_counter(&test_phase, iteration, deadline)) return false;
        if (!(iteration & 1U)) {
            while (atomic_load_explicit(&test_completion.waiter,
                                        memory_order_acquire) <=
                   COMPLETION_WAITER_CLAIMED) {
                sched_yield();
                if (cycles() > deadline) return false;
            }
        }
        if (!completion_complete(&test_completion) ||
            !wait_counter(&test_ack, iteration, deadline))
            return false;
    }
    while (!atomic_load_explicit(&test_done, memory_order_acquire)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }
    uint64_t phys;
    while (vmm_translate(worker_stack, &phys, NULL)) {
        sched_yield();
        if (cycles() > deadline) return false;
    }

    struct completion timeout;
    completion_init(&timeout);
    uint64_t start = monotonic_ns();
    bool timed_out = completion_wait_timeout(&timeout, 2000000U) ==
                     COMPLETION_TIMEOUT;
    uint64_t elapsed = monotonic_ns() - start;
    kprintf("TEST-DIAG driver.completion iterations=%u cross_cpu=%u "
            "timeout_elapsed_ns=%llu\n", COMPLETION_TEST_ITERATIONS,
            worker_cpu != cpu_id(), (unsigned long long)elapsed);
    return timed_out && elapsed >= 2000000U &&
           !atomic_load_explicit(&test_failed, memory_order_relaxed);
}
