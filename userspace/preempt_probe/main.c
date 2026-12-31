#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum { SYS_SPAWN = 6, SYS_WAITPID = 7, SYS_WRITE = 8 };

static inline long manson_syscall3(long number, long arg0, long arg1, long arg2) {
    register long rax __asm__("rax") = number;
    register long rdi __asm__("rdi") = arg0;
    register long rsi __asm__("rsi") = arg1;
    register long rdx __asm__("rdx") = arg2;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(rdi), "S"(rsi), "d"(rdx)
                     : "rcx", "r11", "memory");
    return rax;
}

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static bool write_message(const char *message, size_t length) {
    return manson_syscall3(SYS_WRITE, 1, (long)(uintptr_t)message, (long)length) ==
           (long)length;
}

long preempt_probe_main(void) {
    static const char start_message[] = "PREEMPT spin start\n";
    static const char done_message[] = "PREEMPT spin done\n";
    static const char witness_path[] = "/bin/hello";
    if (!write_message(start_message, sizeof(start_message) - 1)) return 70;

    long witness = manson_syscall3(SYS_SPAWN,
                                   (long)(uintptr_t)witness_path, 0, 0);
    if (witness < 0) return 72;

    /* No syscall, yield, or blocking operation occurs inside this interval.
     * The witness was queued after start_message, so it can print before the
     * loop ends only if the timer preempts this CPL3 execution. */
    uint64_t start = rdtsc();
    while (rdtsc() - start < 100000000ULL)
        __asm__ volatile("pause");

    if (!write_message(done_message, sizeof(done_message) - 1)) return 71;
    int64_t status = -1;
    if (manson_syscall3(SYS_WAITPID, witness, (long)(uintptr_t)&status, 0) != witness ||
        status != 42)
        return 73;
    return 77;
}
