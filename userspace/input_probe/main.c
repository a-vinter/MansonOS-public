#include <manson/input_abi.h>
#include <stdint.h>
#include <stddef.h>

enum {
    SYS_DEBUG_WRITE = 0,
    SYS_INPUT_ACQUIRE = 12,
    SYS_INPUT_READ = 13,
    SYS_INPUT_RELEASE = 14,
};

static inline long manson_syscall3(long number, long arg0, long arg1,
                                   long arg2) {
    register long rax __asm__("rax") = number;
    register long rdi __asm__("rdi") = arg0;
    register long rsi __asm__("rsi") = arg1;
    register long rdx __asm__("rdx") = arg2;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(rdi), "S"(rsi), "d"(rdx)
                     : "rcx", "r11", "memory");
    return rax;
}

static bool debug_write(const char *text, size_t length) {
    return manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)text,
                           (long)length, 0) == (long)length;
}

#define DEBUG_LITERAL(text) debug_write((text), sizeof(text) - 1U)

static bool event_is(const struct manson_input_event *event, uint16_t code,
                     uint16_t state, uint32_t modifiers) {
    return event->type == INPUT_EVENT_KEY && event->code == code &&
           event->state == state && event->reserved == 0 &&
           event->modifiers == modifiers && event->x == 0 && event->y == 0;
}

long input_probe_main(void) {
    struct manson_input_event events[4];
    size_t count = 0;

    if (manson_syscall3(SYS_INPUT_ACQUIRE, 0, 0, 0) != 0) {
        (void)DEBUG_LITERAL("USERSPACE INPUT semantic acquire failed");
        return 20;
    }
    if (!DEBUG_LITERAL("USERSPACE INPUT semantic ready blocking=1")) {
        (void)manson_syscall3(SYS_INPUT_RELEASE, 0, 0, 0);
        return 21;
    }

    while (count < sizeof(events) / sizeof(events[0])) {
        long got = manson_syscall3(
            SYS_INPUT_READ, (long)(uintptr_t)&events[count],
            (long)(sizeof(events) / sizeof(events[0]) - count), 0);
        if (got <= 0 || (size_t)got >
                            sizeof(events) / sizeof(events[0]) - count) {
            (void)manson_syscall3(SYS_INPUT_RELEASE, 0, 0, 0);
            (void)DEBUG_LITERAL("USERSPACE INPUT semantic read failed");
            return 22;
        }
        count += (size_t)got;
    }

    bool valid =
        event_is(&events[0], INPUT_KEY_A, INPUT_SWITCH_PRESSED, 0) &&
        event_is(&events[1], INPUT_KEY_A, INPUT_SWITCH_RELEASED, 0) &&
        event_is(&events[2], INPUT_KEY_LEFT_SHIFT, INPUT_SWITCH_PRESSED,
                 INPUT_MOD_SHIFT) &&
        event_is(&events[3], INPUT_KEY_LEFT_SHIFT, INPUT_SWITCH_RELEASED, 0);
    if (!valid) {
        (void)manson_syscall3(SYS_INPUT_RELEASE, 0, 0, 0);
        (void)DEBUG_LITERAL("USERSPACE INPUT semantic mismatch");
        return 23;
    }
    if (manson_syscall3(SYS_INPUT_RELEASE, 0, 0, 0) != 0) {
        (void)DEBUG_LITERAL("USERSPACE INPUT semantic release failed");
        return 24;
    }
    if (!DEBUG_LITERAL("USERSPACE INPUT semantic code=ok state=ok modifiers=ok release=ok"))
        return 25;
    return 0;
}
