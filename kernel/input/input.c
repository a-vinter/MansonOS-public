#include <manson/input.h>
#include <manson/interrupt.h>
#include <manson/print.h>
#include <manson/sched.h>
#include <manson/spinlock.h>
#include <manson/cpu.h>
#include <manson/time.h>

#define INPUT_INGRESS_CAP 256U

/* The first native-input backend has one logical producer CPU: keyboard and
 * mouse i8042 IRQs are both routed to CPU0 and interrupt-gate entry serializes
 * them.  The consumer may run on another CPU; input_queue provides the SPSC
 * release/acquire handoff without allocation or blocking in IRQ context. */
static struct input_event ingress_storage[INPUT_INGRESS_CAP];
static struct input_queue ingress_queue;
static _Atomic uint64_t ingress_events;
static _Atomic bool ingress_ready;
static _Atomic(struct process *) ingress_owner;
static _Atomic uint32_t ingress_route_gate;
static _Atomic(struct thread *) ingress_waiter;
static _Atomic bool ingress_reader_busy;
static spinlock_t ingress_owner_lock = SPINLOCK_INIT;

enum input_test_wait_phase {
    INPUT_TEST_WAIT_OFF,
    INPUT_TEST_WAIT_ARMED,
    INPUT_TEST_WAIT_PUBLISHED,
    INPUT_TEST_WAIT_PROCEED,
    INPUT_TEST_WAIT_TIMEOUT,
};

/* Used only by input_blocking_selftest() to hold the exact waiter-published
 * race window.  The production cost is one relaxed load on the empty path. */
static _Atomic uint32_t input_test_wait_phase;

#define INPUT_ROUTE_OPEN (UINT32_C(1) << 31)
#define INPUT_ROUTE_USERS_MASK (INPUT_ROUTE_OPEN - 1U)

/* The owner lock is control-plane only.  IRQ publication uses this bounded
 * gate instead: cleanup closes OPEN and waits for existing users before the
 * process lifetime may end. */
static bool route_enter(void) {
    uint32_t state = atomic_load_explicit(&ingress_route_gate,
                                           memory_order_acquire);
    for (;;) {
        if (!(state & INPUT_ROUTE_OPEN) ||
            (state & INPUT_ROUTE_USERS_MASK) == INPUT_ROUTE_USERS_MASK)
            return false;
        if (atomic_compare_exchange_weak_explicit(&ingress_route_gate, &state,
                                                   state + 1U,
                                                   memory_order_acq_rel,
                                                   memory_order_acquire))
            return true;
    }
}

static void route_leave(void) {
    uint32_t old = atomic_fetch_sub_explicit(&ingress_route_gate, 1U,
                                              memory_order_release);
    if (!(old & INPUT_ROUTE_USERS_MASK))
        panic("native input route gate underflow state=%x", old);
}

static void ingress_discard_pending(void) {
    uint64_t head = atomic_load_explicit(&ingress_queue.head,
                                         memory_order_acquire);
    atomic_store_explicit(&ingress_queue.tail, head, memory_order_release);
}

bool input_init(void) {
    atomic_init(&ingress_events, 0);
    atomic_init(&ingress_ready, false);
    atomic_init(&ingress_owner, NULL);
    atomic_init(&ingress_route_gate, 0);
    atomic_init(&ingress_waiter, NULL);
    atomic_init(&ingress_reader_busy, false);
    atomic_init(&input_test_wait_phase, INPUT_TEST_WAIT_OFF);
    if (!input_queue_init(&ingress_queue, ingress_storage,
                          ARRAY_LEN(ingress_storage)))
        return false;
    atomic_store_explicit(&ingress_ready, true, memory_order_release);
    return true;
}

bool input_publish(const struct input_event *event) {
    if (!event ||
        !atomic_load_explicit(&ingress_ready, memory_order_acquire))
        return false;

    atomic_fetch_add_explicit(&ingress_events, 1, memory_order_relaxed);
    if (!route_enter())
        return false;
    (void)input_queue_push(&ingress_queue, event);
    struct thread *waiter = atomic_exchange_explicit(&ingress_waiter, NULL,
                                                      memory_order_acq_rel);
    if (waiter) sched_unpark(waiter);
    route_leave();
    return true;
}

int64_t input_poll(struct process *process, struct input_event *events,
                   size_t capacity) {
    if (!process || (!events && capacity) || !capacity ||
        capacity > MANSON_INPUT_READ_MAX ||
        !atomic_load_explicit(&ingress_ready, memory_order_acquire))
        return -22;
    if (atomic_load_explicit(&ingress_owner, memory_order_acquire) != process)
        return -1;
    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&ingress_reader_busy, &expected,
                                                  true, memory_order_acq_rel,
                                                  memory_order_acquire))
        return -16;
    size_t count = 0;
    if (route_enter()) {
        if (atomic_load_explicit(&ingress_owner, memory_order_acquire) == process) {
            while (count < capacity &&
                   input_queue_pop(&ingress_queue, &events[count]))
                count++;
        }
        route_leave();
    }
    atomic_store_explicit(&ingress_reader_busy, false, memory_order_release);
    return (int64_t)count;
}

bool input_read_nonblock(struct process *process, struct input_event *event) {
    return input_poll(process, event, 1) == 1;
}

static void input_test_wait_barrier(void) {
    if (atomic_load_explicit(&input_test_wait_phase,
                             memory_order_relaxed) != INPUT_TEST_WAIT_ARMED)
        return;
    uint32_t expected = INPUT_TEST_WAIT_ARMED;
    if (!atomic_compare_exchange_strong_explicit(&input_test_wait_phase,
                                                  &expected,
                                                  INPUT_TEST_WAIT_PUBLISHED,
                                                  memory_order_acq_rel,
                                                  memory_order_relaxed))
        return;

    uint64_t deadline = cycles() + time_tsc_hz() * 5U;
    while (atomic_load_explicit(&input_test_wait_phase,
                                memory_order_acquire) ==
           INPUT_TEST_WAIT_PUBLISHED) {
        if (cycles() > deadline) {
            atomic_store_explicit(&input_test_wait_phase,
                                  INPUT_TEST_WAIT_TIMEOUT,
                                  memory_order_release);
            return;
        }
        cpu_pause();
    }
}

int64_t input_read(struct process *process, struct input_event *events,
                   size_t capacity) {
    if (!process || (!events && capacity)) return -22;
    if (!capacity) return 0;
    if (capacity > MANSON_INPUT_READ_MAX) return -22;
    if (atomic_load_explicit(&ingress_owner, memory_order_acquire) != process)
        return -1;

    bool expected_busy = false;
    if (!atomic_compare_exchange_strong_explicit(&ingress_reader_busy,
                                                  &expected_busy, true,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire))
        return -16;

    int64_t result = -32;
    for (;;) {
        if (atomic_load_explicit(&ingress_owner, memory_order_acquire) != process)
            break;
        if (!route_enter())
            break;
        if (atomic_load_explicit(&ingress_owner, memory_order_acquire) != process) {
            route_leave();
            break;
        }

        size_t count = 0;
        while (count < capacity && input_queue_pop(&ingress_queue,
                                                    &events[count]))
            count++;
        if (count) {
            route_leave();
            result = (int64_t)count;
            break;
        }

        struct thread *current = sched_current();
        if (!current) {
            route_leave();
            result = -18;
            break;
        }
        struct thread *expected_waiter = NULL;
        if (!atomic_compare_exchange_strong_explicit(&ingress_waiter,
                                                      &expected_waiter, current,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire)) {
            route_leave();
            result = -16;
            break;
        }

        input_test_wait_barrier();
        uint64_t tail = atomic_load_explicit(&ingress_queue.tail,
                                              memory_order_relaxed);
        uint64_t head = atomic_load_explicit(&ingress_queue.head,
                                              memory_order_acquire);
        bool available = tail != head;
        bool withdrew = false;
        if (available) {
            expected_waiter = current;
            withdrew = atomic_compare_exchange_strong_explicit(
                &ingress_waiter, &expected_waiter, NULL,
                memory_order_acq_rel, memory_order_acquire);
            if (!withdrew && expected_waiter != NULL)
                panic("native input waiter ownership changed tid=%llu",
                      (unsigned long long)current->id);
        }
        route_leave();

        /* If a producer already took the pointer, park consumes its permit or
         * completes the physical BLOCKED -> RUNNABLE transition. */
        if (!available || !withdrew) {
            sched_park_current();
            /* A generic/spurious permit does not own this wait condition.
             * Withdraw our still-published pointer before trying again. */
            expected_waiter = current;
            if (!atomic_compare_exchange_strong_explicit(
                    &ingress_waiter, &expected_waiter, NULL,
                    memory_order_acq_rel, memory_order_acquire) &&
                expected_waiter != NULL)
                panic("native input waiter changed after wake tid=%llu",
                      (unsigned long long)current->id);
        }
    }

    atomic_store_explicit(&ingress_reader_busy, false, memory_order_release);
    return result;
}

int64_t input_acquire(struct process *process) {
    if (!process) return -22;
    if (!atomic_load_explicit(&ingress_ready, memory_order_acquire)) return -5;

    spin_lock(&ingress_owner_lock);
    if (atomic_load_explicit(&ingress_owner, memory_order_relaxed)) {
        spin_unlock(&ingress_owner_lock);
        return -16;
    }
    if (atomic_load_explicit(&ingress_route_gate, memory_order_acquire) != 0)
        panic("opening native input route with active gate");
    ingress_discard_pending();
    atomic_store_explicit(&ingress_owner, process, memory_order_release);
    atomic_store_explicit(&ingress_route_gate, INPUT_ROUTE_OPEN,
                          memory_order_release);
    spin_unlock(&ingress_owner_lock);
    return 0;
}

static int64_t release_owner(struct process *process, bool cleanup) {
    if (!process) return cleanup ? 0 : -22;

    spin_lock(&ingress_owner_lock);
    struct process *owner = atomic_load_explicit(&ingress_owner,
                                                  memory_order_acquire);
    if (owner != process) {
        spin_unlock(&ingress_owner_lock);
        return cleanup ? 0 : -1;
    }

    uint32_t old = atomic_fetch_and_explicit(&ingress_route_gate,
                                              ~INPUT_ROUTE_OPEN,
                                              memory_order_acq_rel);
    if (!(old & INPUT_ROUTE_OPEN))
        panic("closing native input route twice");
    while (atomic_load_explicit(&ingress_route_gate,
                                memory_order_acquire) != 0)
        cpu_pause();

    atomic_store_explicit(&ingress_owner, NULL, memory_order_release);
    struct thread *waiter = atomic_exchange_explicit(&ingress_waiter, NULL,
                                                      memory_order_acq_rel);
    ingress_discard_pending();
    if (waiter) sched_unpark(waiter);
    spin_unlock(&ingress_owner_lock);
    return 0;
}

int64_t input_release(struct process *process) {
    return release_owner(process, false);
}

void input_process_cleanup(struct process *process) {
    (void)release_owner(process, true);
}

bool input_owner_active(void) {
    return atomic_load_explicit(&ingress_owner, memory_order_acquire) != NULL;
}

uint64_t input_event_count(void) {
    return atomic_load_explicit(&ingress_events, memory_order_relaxed);
}

uint64_t input_pending_count(void) {
    if (!atomic_load_explicit(&ingress_ready, memory_order_acquire))
        return 0;
    uint64_t tail = atomic_load_explicit(&ingress_queue.tail,
                                         memory_order_acquire);
    uint64_t head = atomic_load_explicit(&ingress_queue.head,
                                         memory_order_acquire);
    return head - tail;
}

uint64_t input_dropped_count(void) {
    if (!atomic_load_explicit(&ingress_ready, memory_order_acquire))
        return 0;
    return input_queue_dropped(&ingress_queue);
}

void input_print_stats(void) {
    kprintf("INPUT-STATS events=%llu pending=%llu dropped=%llu\n",
            (unsigned long long)input_event_count(),
            (unsigned long long)input_pending_count(),
            (unsigned long long)input_dropped_count());
}

bool input_queue_init(struct input_queue *queue, struct input_event *storage,
                      uint32_t capacity) {
    if (!queue || !storage || !capacity ||
        (capacity & (capacity - 1U)) != 0)
        return false;

    atomic_init(&queue->head, 0);
    atomic_init(&queue->tail, 0);
    atomic_init(&queue->dropped, 0);
    queue->mask = capacity - 1U;
    queue->events = storage;
    return true;
}

bool input_queue_push(struct input_queue *queue,
                      const struct input_event *event) {
    if (!queue || !event || !queue->events)
        return false;

    uint64_t head =
        atomic_load_explicit(&queue->head, memory_order_relaxed);
    uint64_t tail =
        atomic_load_explicit(&queue->tail, memory_order_acquire);
    uint64_t capacity = (uint64_t)queue->mask + 1U;

    if (head - tail >= capacity) {
        atomic_fetch_add_explicit(&queue->dropped, 1,
                                  memory_order_relaxed);
        return false;
    }

    queue->events[head & queue->mask] = *event;
    atomic_store_explicit(&queue->head, head + 1U,
                          memory_order_release);
    return true;
}

bool input_queue_pop(struct input_queue *queue, struct input_event *event) {
    if (!queue || !event || !queue->events)
        return false;

    uint64_t tail =
        atomic_load_explicit(&queue->tail, memory_order_relaxed);
    uint64_t head =
        atomic_load_explicit(&queue->head, memory_order_acquire);

    if (tail == head)
        return false;

    *event = queue->events[tail & queue->mask];
    atomic_store_explicit(&queue->tail, tail + 1U,
                          memory_order_release);
    return true;
}

uint64_t input_queue_dropped(const struct input_queue *queue) {
    if (!queue)
        return 0;

    return atomic_load_explicit(&queue->dropped,
                                memory_order_relaxed);
}

static bool event_equal(const struct input_event *left,
                        const struct input_event *right) {
    return left->type == right->type &&
           left->code == right->code &&
           left->state == right->state &&
           left->modifiers == right->modifiers &&
           left->x == right->x &&
           left->y == right->y;
}

bool input_queue_selftest(void) {
    struct input_queue queue;
    struct input_queue invalid;
    struct input_event storage[8];
    struct input_event out;

    if (input_queue_init(&invalid, storage, 3))
        return false;

    if (!input_queue_init(&queue, storage, ARRAY_LEN(storage)))
        return false;

    const struct input_event sequence[] = {
        {
            .type = INPUT_EVENT_KEY,
            .code = 10,
            .state = INPUT_SWITCH_PRESSED,
        },
        {
            .type = INPUT_EVENT_KEY,
            .code = 10,
            .state = INPUT_SWITCH_RELEASED,
        },
        {
            .type = INPUT_EVENT_KEY,
            .code = 11,
            .state = INPUT_SWITCH_PRESSED,
            .modifiers = INPUT_MOD_SHIFT,
        },
    };

    for (size_t i = 0; i < ARRAY_LEN(sequence); i++) {
        if (!input_queue_push(&queue, &sequence[i]))
            return false;
    }

    for (size_t i = 0; i < ARRAY_LEN(sequence); i++) {
        if (!input_queue_pop(&queue, &out) ||
            !event_equal(&out, &sequence[i]))
            return false;
    }

    if (input_queue_pop(&queue, &out))
        return false;

    if (!input_queue_init(&queue, storage, ARRAY_LEN(storage)))
        return false;

    for (uint16_t i = 0; i < ARRAY_LEN(storage); i++) {
        struct input_event event = {
            .type = INPUT_EVENT_KEY,
            .code = (uint16_t)(100U + i),
            .state = INPUT_SWITCH_PRESSED,
        };

        if (!input_queue_push(&queue, &event))
            return false;
    }

    struct input_event overflow = {
        .type = INPUT_EVENT_KEY,
        .code = 999,
        .state = INPUT_SWITCH_PRESSED,
    };

    if (input_queue_push(&queue, &overflow) ||
        input_queue_dropped(&queue) != 1)
        return false;

    for (uint16_t i = 0; i < ARRAY_LEN(storage); i++) {
        if (!input_queue_pop(&queue, &out) ||
            out.code != (uint16_t)(100U + i))
            return false;
    }

    for (uint16_t cycle = 0; cycle < 16; cycle++) {
        for (uint16_t i = 0; i < 4; i++) {
            struct input_event event = {
                .type = INPUT_EVENT_KEY,
                .code = (uint16_t)(cycle * 4U + i),
                .state = (i & 1U)
                    ? INPUT_SWITCH_RELEASED
                    : INPUT_SWITCH_PRESSED,
                .modifiers = (cycle & 1U)
                    ? INPUT_MOD_SHIFT
                    : 0,
            };

            if (!input_queue_push(&queue, &event))
                return false;
        }

        for (uint16_t i = 0; i < 4; i++) {
            if (!input_queue_pop(&queue, &out) ||
                out.code != (uint16_t)(cycle * 4U + i) ||
                out.state != ((i & 1U)
                    ? INPUT_SWITCH_RELEASED
                    : INPUT_SWITCH_PRESSED) ||
                out.modifiers != ((cycle & 1U)
                    ? INPUT_MOD_SHIFT
                    : 0))
                return false;
        }
    }

    kprintf("TEST-DIAG input.queue fifo=ok press_release=ok "
            "modifiers=ok overflow=drop-new dropped=1 wrap=ok\n");
    return true;
}

bool input_owner_selftest(void) {
    static uint8_t owner_cookie[2];
    struct process *first = (struct process *)(void *)&owner_cookie[0];
    struct process *second = (struct process *)(void *)&owner_cookie[1];
    struct input_event event = {
        .type = INPUT_EVENT_KEY,
        .code = INPUT_KEY_A,
        .state = INPUT_SWITCH_PRESSED,
    };
    struct input_event out;
    bool ok = false;

    if (input_owner_active() || input_acquire(NULL) != -22 ||
        input_acquire(first) != 0 || !input_owner_active())
        goto out;
    if (input_acquire(first) != -16 || input_acquire(second) != -16)
        goto out;
    if (!input_publish(&event) || input_read_nonblock(second, &out) ||
        !input_read_nonblock(first, &out) || !event_equal(&event, &out))
        goto out;
    input_process_cleanup(first);
    if (input_owner_active() || input_publish(&event) ||
        input_release(first) != -1 || input_acquire(second) != 0 ||
        input_release(first) != -1 || input_release(second) != 0)
        goto out;

    ok = !input_owner_active();
out:
    input_process_cleanup(first);
    input_process_cleanup(second);
    ingress_discard_pending();
    atomic_store_explicit(&ingress_events, 0, memory_order_relaxed);
    atomic_store_explicit(&ingress_queue.dropped, 0, memory_order_relaxed);
    if (ok)
        kprintf("TEST-DIAG input.owner exclusive=ok second=rejected "
                "cleanup=ok stale=closed routing=exclusive\n");
    return ok;
}

static _Atomic uint32_t input_blocking_done;
static _Atomic int64_t input_blocking_result;
static _Atomic uint16_t input_blocking_code;
static _Atomic(struct thread *) input_blocking_thread;
static struct process *input_blocking_owner;

static void input_blocking_reader(void *unused) {
    (void)unused;
    struct input_event event;
    int64_t result = input_read(input_blocking_owner, &event, 1);
    if (result == 1)
        atomic_store_explicit(&input_blocking_code, event.code,
                              memory_order_relaxed);
    atomic_store_explicit(&input_blocking_result, result, memory_order_relaxed);
    atomic_store_explicit(&input_blocking_done, 1, memory_order_release);
}

static bool input_wait_value(_Atomic uint32_t *value, uint32_t expected,
                             uint64_t deadline) {
    while (atomic_load_explicit(value, memory_order_acquire) != expected) {
        if (cycles() > deadline) return false;
        sched_yield();
    }
    return true;
}

static bool input_wait_for_waiter(uint64_t deadline) {
    while (!atomic_load_explicit(&ingress_waiter, memory_order_acquire)) {
        if (cycles() > deadline) return false;
        sched_yield();
    }
    return true;
}

static bool input_run_reader(uint32_t cpu, bool hold_wait_window,
                             uint64_t deadline) {
    atomic_store_explicit(&input_blocking_done, 0, memory_order_relaxed);
    atomic_store_explicit(&input_blocking_result, INT64_MIN,
                          memory_order_relaxed);
    atomic_store_explicit(&input_blocking_code, 0, memory_order_relaxed);
    atomic_store_explicit(&input_blocking_thread, NULL, memory_order_relaxed);
    atomic_store_explicit(&input_test_wait_phase,
                          hold_wait_window ? INPUT_TEST_WAIT_ARMED
                                           : INPUT_TEST_WAIT_OFF,
                          memory_order_release);
    struct thread *thread = kthread_create("input-reader", input_blocking_reader,
                                            NULL, cpu, BIT(cpu), 16,
                                            LATENCY_INTERACTIVE);
    atomic_store_explicit(&input_blocking_thread, thread, memory_order_release);
    return thread && (!hold_wait_window ||
                      input_wait_value(&input_test_wait_phase,
                                       INPUT_TEST_WAIT_PUBLISHED, deadline));
}

bool input_blocking_selftest(void) {
    static uint8_t owner_cookie;
    input_blocking_owner = (struct process *)(void *)&owner_cookie;
    uint32_t local_cpu = cpu_id();
    uint32_t reader_cpu = g_cpu_count > 1 ? (local_cpu + 1U) % g_cpu_count
                                          : local_cpu;
    uint64_t deadline = cycles() + time_tsc_hz() * 15U;
    struct input_event event = {
        .type = INPUT_EVENT_KEY,
        .code = INPUT_KEY_ENTER,
        .state = INPUT_SWITCH_PRESSED,
    };
    bool cross_cpu = g_cpu_count > 1;
    bool ok = false;

    if (input_acquire(input_blocking_owner) != 0)
        goto out;

    if (cross_cpu) {
        if (!input_run_reader(reader_cpu, true, deadline) ||
            !input_publish(&event))
            goto out;
        atomic_store_explicit(&input_test_wait_phase,
                              INPUT_TEST_WAIT_PROCEED,
                              memory_order_release);
    } else {
        if (!input_publish(&event) ||
            !input_run_reader(reader_cpu, false, deadline))
            goto out;
    }
    if (!input_wait_value(&input_blocking_done, 1, deadline) ||
        atomic_load_explicit(&input_blocking_result,
                             memory_order_relaxed) != 1 ||
        atomic_load_explicit(&input_blocking_code,
                             memory_order_relaxed) != INPUT_KEY_ENTER)
        goto out;

    if (!input_run_reader(reader_cpu, cross_cpu, deadline))
        goto out;
    if (cross_cpu) {
        struct thread *reader = atomic_load_explicit(&input_blocking_thread,
                                                      memory_order_acquire);
        if (!reader || !sched_unpark(reader))
            goto out;
        /* Release the first barrier while arming the next registration.  The
         * spurious permit must make the reader withdraw and republish itself. */
        atomic_store_explicit(&input_test_wait_phase, INPUT_TEST_WAIT_ARMED,
                              memory_order_release);
        if (!input_wait_value(&input_test_wait_phase,
                              INPUT_TEST_WAIT_PUBLISHED, deadline))
            goto out;
        atomic_store_explicit(&input_test_wait_phase,
                              INPUT_TEST_WAIT_PROCEED,
                              memory_order_release);
    }
    if (!input_wait_for_waiter(deadline) ||
        input_release(input_blocking_owner) != 0 ||
        !input_wait_value(&input_blocking_done, 1, deadline) ||
        atomic_load_explicit(&input_blocking_result,
                             memory_order_relaxed) != -32)
        goto out;

    ok = true;
out:
    atomic_store_explicit(&input_test_wait_phase, INPUT_TEST_WAIT_PROCEED,
                          memory_order_release);
    input_process_cleanup(input_blocking_owner);
    while (atomic_load_explicit(&input_blocking_done,
                                memory_order_acquire) == 0 &&
           cycles() <= deadline)
        sched_yield();
    ingress_discard_pending();
    atomic_store_explicit(&ingress_events, 0, memory_order_relaxed);
    atomic_store_explicit(&ingress_queue.dropped, 0, memory_order_relaxed);
    if (ok)
        kprintf("TEST-DIAG input.blocking wake_before_park=%s cross_cpu=%u "
                "spurious=%s teardown_wake=ok lost=0 duplicate=0 polling=none\n",
                cross_cpu ? "ok" : "na", cross_cpu,
                cross_cpu ? "ok" : "na");
    return ok;
}

bool input_key_to_console_char(const struct input_event *event, char *out) {
    if (!event || !out || event->type != INPUT_EVENT_KEY ||
        event->state != INPUT_SWITCH_PRESSED)
        return false;

    bool shift = (event->modifiers & INPUT_MOD_SHIFT) != 0;
    bool caps = (event->modifiers & INPUT_MOD_CAPS_LOCK) != 0;
    uint16_t code = event->code;

    if (code >= INPUT_KEY_A && code <= INPUT_KEY_Z) {
        static const char letters[] = "abcdefghijklmnopqrstuvwxyz";
        char c = letters[code - INPUT_KEY_A];
        *out = shift != caps ? (char)(c - 'a' + 'A') : c;
        return true;
    }

    if (code >= INPUT_KEY_1 && code <= INPUT_KEY_0) {
        static const char normal[] = "1234567890";
        static const char upper[] = "!@#$%^&*()";
        uint16_t index = code - INPUT_KEY_1;
        *out = shift ? upper[index] : normal[index];
        return true;
    }

    switch (code) {
        case INPUT_KEY_ENTER: *out = '\n'; return true;
        case INPUT_KEY_BACKSPACE: *out = '\b'; return true;
        case INPUT_KEY_TAB: *out = '\t'; return true;
        case INPUT_KEY_SPACE: *out = ' '; return true;
        case INPUT_KEY_MINUS: *out = shift ? '_' : '-'; return true;
        case INPUT_KEY_EQUAL: *out = shift ? '+' : '='; return true;
        case INPUT_KEY_LEFT_BRACKET: *out = shift ? '{' : '['; return true;
        case INPUT_KEY_RIGHT_BRACKET: *out = shift ? '}' : ']'; return true;
        case INPUT_KEY_BACKSLASH: *out = shift ? '|' : '\\'; return true;
        case INPUT_KEY_SEMICOLON: *out = shift ? ':' : ';'; return true;
        case INPUT_KEY_APOSTROPHE: *out = shift ? '"' : '\''; return true;
        case INPUT_KEY_GRAVE: *out = shift ? '~' : '`'; return true;
        case INPUT_KEY_COMMA: *out = shift ? '<' : ','; return true;
        case INPUT_KEY_PERIOD: *out = shift ? '>' : '.'; return true;
        case INPUT_KEY_SLASH: *out = shift ? '?' : '/'; return true;
        default: return false;
    }
}
