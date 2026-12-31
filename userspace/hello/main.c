#include <stdint.h>
#include <stddef.h>

enum { SYS_WRITE = 8 };

static inline long manson_syscall3(long number, long arg0, long arg1, long arg2) {
    register long rax __asm__("rax") = number;
    register long rdi __asm__("rdi") = arg0;
    register long rsi __asm__("rsi") = arg1;
    register long rdx __asm__("rdx") = arg2;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(rdi), "S"(rsi), "d"(rdx)
                     : "rcx", "r11", "memory");
    return rax;
}

long hello_main(void) {
    static const char message[] = "hello from MansonOS userspace\n";
    long written = manson_syscall3(SYS_WRITE, 1, (long)(uintptr_t)message,
                                   sizeof(message) - 1);
    return written == (long)(sizeof(message) - 1) ? 42 : 41;
}
