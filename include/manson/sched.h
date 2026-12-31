#ifndef MANSON_SCHED_H
#define MANSON_SCHED_H

#include <manson/types.h>
#include <manson/config.h>
#include <manson/compiler.h>

enum thread_state {
    THREAD_NEW, THREAD_RUNNABLE, THREAD_RUNNING, THREAD_PARKING, THREAD_BLOCKED,
    THREAD_ZOMBIE, THREAD_IDLE
};
enum latency_class { LATENCY_NORMAL, LATENCY_INTERACTIVE, LATENCY_BACKGROUND };
enum thread_flags { THREAD_FLAG_USER = BIT(0) };

struct thread_context { uint64_t rsp; };
struct process;
struct process_fault;

struct thread {
    struct thread_context context;
    uint64_t id;
    const char *name;
    void (*entry)(void *);
    void *arg;
    uint64_t stack_phys;
    uint64_t kernel_stack_top;
    uintptr_t user_entry;
    uintptr_t user_stack;
    struct process *process;
    void *fpu_state;
    uint32_t fpu_state_size;
    uint32_t flags;
    uint64_t affinity;
    uint64_t deadline;
    uint64_t switches;
    uint32_t priority;
    uint32_t cpu;
    uint32_t last_cpu;
    uint32_t preferred_cpu;
    uint32_t sleep_cpu;
    uint32_t registry_slot;
    uint64_t sleep_deadline_ns;
    bool sleep_registered;
    uint8_t sched_band;
    enum latency_class latency_class;
    _Atomic uint32_t park_permit;
    _Atomic enum thread_state state;
};

void sched_prepare_cpu(uint32_t cpu);
void sched_attach_bootstrap(bool idle);
struct thread *kthread_create(const char *name, void (*entry)(void *), void *arg,
                              uint32_t cpu, uint64_t affinity, uint32_t priority,
                              enum latency_class latency);
struct thread *uthread_create(struct process *process, uint32_t cpu,
                              uint64_t affinity, uint32_t priority,
                              enum latency_class latency);
void sched_yield(void);
/* Timer IRQ hook: kernel execution stays non-preemptible; CPL3 may rotate. */
void sched_timer_interrupt(bool interrupted_user);
/* Idle/control loops call this with IRQs disabled after sched_yield().  It
 * folds newly arrived remote/exported work into the local queue and reports
 * whether halting this CPU would strand runnable work. */
bool sched_local_work_pending(void);
/*
 * One-bit park permit semantics: unpark before park makes the next park return
 * without blocking.  Repeated unparks coalesce, and only BLOCKED -> RUNNABLE
 * owns an enqueue.  An internal bounded UNPARKING state also prevents a waiter
 * from outliving a remote caller that is still touching its thread object.
 * The return value reports whether a physical switch-away occurred, which is
 * useful to semantic tests but not required by wait loops.
 */
bool sched_park_current(void);
bool sched_unpark(struct thread *thread);
enum sched_park_deadline_result {
    SCHED_PARK_DEADLINE_ERROR = -1,
    SCHED_PARK_DEADLINE_EVENT = 0,
    SCHED_PARK_DEADLINE_TIMEOUT = 1,
};
enum sched_park_deadline_result sched_park_current_until(uint64_t deadline_ns);
int64_t sched_sleep_ns(uint64_t duration_ns);
NORETURN void sched_exit_current(int64_t status);
NORETURN void sched_fault_current(const struct process_fault *fault);
struct thread *sched_current(void);
NORETURN void sched_cpu_loop(void);
void sched_print(void);
void sched_ps(void);
uint64_t sched_live_threads(void);
void context_switch(struct thread_context *from, struct thread_context *to);

#endif
