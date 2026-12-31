#ifndef MANSON_INPUT_H
#define MANSON_INPUT_H

#include <manson/types.h>
#include <manson/compiler.h>
#include <manson/input_abi.h>

#define MANSON_INPUT_READ_MAX 16U

struct input_event {
    uint16_t type;
    uint16_t code;
    uint16_t state;
    uint16_t reserved;
    uint32_t modifiers;
    int32_t x;
    int32_t y;
};

struct input_queue {
    ALIGNED(CACHE_LINE) _Atomic uint64_t head;
    ALIGNED(CACHE_LINE) _Atomic uint64_t tail;
    _Atomic uint64_t dropped;
    uint32_t mask;
    struct input_event *events;
};

struct process;

bool input_queue_init(struct input_queue *queue, struct input_event *storage,
                      uint32_t capacity);
bool input_queue_push(struct input_queue *queue,
                      const struct input_event *event);
bool input_queue_pop(struct input_queue *queue, struct input_event *event);
uint64_t input_queue_dropped(const struct input_queue *queue);

bool input_init(void);
/* Returns true when the event belonged to the native route.  A full native
 * queue still owns (and drops) the event; callers must not duplicate it into
 * a legacy route. */
bool input_publish(const struct input_event *event);
bool input_read_nonblock(struct process *process, struct input_event *event);
int64_t input_poll(struct process *process, struct input_event *events,
                   size_t capacity);
int64_t input_read(struct process *process, struct input_event *events,
                   size_t capacity);
int64_t input_acquire(struct process *process);
int64_t input_release(struct process *process);
void input_process_cleanup(struct process *process);
bool input_owner_active(void);
uint64_t input_event_count(void);
uint64_t input_pending_count(void);
uint64_t input_dropped_count(void);
void input_print_stats(void);

bool input_key_to_console_char(const struct input_event *event, char *out);
bool input_queue_selftest(void);
bool input_owner_selftest(void);
bool input_blocking_selftest(void);

#endif
