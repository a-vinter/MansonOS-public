#include <stdint.h>
#include <stddef.h>

enum {
    SYS_DEBUG_WRITE = 0,
    SYS_INPUT_ACQUIRE = 12,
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

long input_exit_probe_main(void) {
    static const char witness[] =
        "USERSPACE INPUT owner-exit acquired release=implicit";
    if (manson_syscall3(SYS_INPUT_ACQUIRE, 0, 0, 0) != 0)
        return 30;
    if (manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)witness,
                        sizeof(witness) - 1U, 0) !=
        (long)(sizeof(witness) - 1U))
        return 31;

    /* Intentionally no INPUT_RELEASE: process exit must revoke ownership. */
    return 0;
}
