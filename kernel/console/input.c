#include <manson/console.h>
#include <manson/sched.h>
#include <manson/cpu.h>
#include <manson/interrupt.h>

#define CONSOLE_INPUT_CAP 256U

static char input_queue[CONSOLE_INPUT_CAP];
static _Atomic uint32_t input_head;
static _Atomic uint32_t input_tail;
static _Atomic(struct thread *) input_waiter;
static _Atomic bool userspace_owner;

static_assert((CONSOLE_INPUT_CAP & (CONSOLE_INPUT_CAP - 1)) == 0);

void console_claim_userspace(void) {
    uint32_t head = atomic_load_explicit(&input_head, memory_order_acquire);
    atomic_store_explicit(&input_tail, head, memory_order_release);
    atomic_store_explicit(&userspace_owner, true, memory_order_release);
}

void console_release_userspace(void) {
    struct thread *waiter = atomic_load_explicit(&input_waiter, memory_order_acquire);
    if (waiter)
        panic("releasing userspace console with blocked tid=%llu",
              (unsigned long long)waiter->id);
    atomic_store_explicit(&userspace_owner, false, memory_order_release);
}

bool console_userspace_active(void) {
    return atomic_load_explicit(&userspace_owner, memory_order_acquire);
}

void console_input_push(char c) {
    if (c == '\r') c = '\n';

    /* Keyboard and COM1 IRQs are both routed to CPU0 and interrupt gates keep
     * maskable IRQ producers non-nested, so this is one logical producer. */
    uint32_t head = atomic_load_explicit(&input_head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&input_tail, memory_order_acquire);
    if (head - tail < CONSOLE_INPUT_CAP) {
        input_queue[head & (CONSOLE_INPUT_CAP - 1)] = c;
        atomic_store_explicit(&input_head, head + 1, memory_order_release);
    }

    struct thread *waiter = atomic_exchange_explicit(&input_waiter, NULL,
                                                      memory_order_acq_rel);
    if (waiter) sched_unpark(waiter);
}

bool console_input_getc_nonblock(char *out) {
    if (!out) return false;
    uint32_t tail = atomic_load_explicit(&input_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&input_head, memory_order_acquire);
    if (tail == head) return false;
    *out = input_queue[tail & (CONSOLE_INPUT_CAP - 1)];
    atomic_store_explicit(&input_tail, tail + 1, memory_order_release);
    return true;
}

int64_t console_input_read(char *dst, size_t capacity) {
    if (!dst || capacity == 0) return capacity == 0 ? 0 : -22;
    if (!console_userspace_active()) return -5;

    struct thread *current = sched_current();
    if (!current) return -18;

    for (;;) {
        size_t count = 0;
        char c;
        while (count < capacity && console_input_getc_nonblock(&c)) {
            dst[count++] = c;
            if (c == '\n') break;
        }
        if (count) return (int64_t)count;

        struct thread *expected = NULL;
        if (!atomic_compare_exchange_strong_explicit(&input_waiter, &expected, current,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire))
            return -16;

        /* Cover input arriving after the empty observation but before waiter
         * publication.  If the producer already took the waiter, its unpark
         * permit makes sched_park_current() return instead of sleeping. */
        uint32_t tail = atomic_load_explicit(&input_tail, memory_order_relaxed);
        uint32_t head = atomic_load_explicit(&input_head, memory_order_acquire);
        if (tail != head) {
            expected = current;
            if (!atomic_compare_exchange_strong_explicit(&input_waiter, &expected,
                                                          NULL,
                                                          memory_order_acq_rel,
                                                          memory_order_acquire)) {
                /* The producer owns our pointer.  Do not leave this wait until
                 * its bounded unpark operation has finished touching it. */
                sched_park_current();
            }
            continue;
        }
        sched_park_current();
    }
}
