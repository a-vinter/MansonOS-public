#include <stdint.h>
#include <stddef.h>

enum {
    SYS_DEBUG_WRITE = 0, SYS_EXIT = 1, SYS_YIELD = 2,
    SYS_OPEN = 3, SYS_READ = 4, SYS_CLOSE = 5,
    SYS_SPAWN = 6, SYS_WAITPID = 7, SYS_WRITE = 8,
    SYS_CONSOLE_RELEASE = 9,
    SYS_SLEEP_NS = 11,
};
static volatile uint64_t bss_probe;

static inline long manson_syscall3(long number, long arg0, long arg1, long arg2) {
    register long rax __asm__("rax") = number;
    register long rdi __asm__("rdi") = arg0;
    register long rsi __asm__("rsi") = arg1;
    register long rdx __asm__("rdx") = arg2;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(rdi), "S"(rsi), "d"(rdx)
                     : "rcx", "r11", "memory");
    return rax;
}

long init_main(void) {
    static const char message[] = "USERSPACE hello from ring3 via native syscall";
    static const char fs_message[] = "USERSPACE fs open/read/close ok";
    static const char disk_path[] = "/disk/HELLO.TXT";
    static const char disk_expected[] = "Hello from MansonOS FAT32!\n";
    static const char disk_message[] = "USERSPACE FAT32 disk read ok";
    static const char disk_write_path[] = "/disk/CHAIN.BIN";
    static const char disk_write_message[] =
        "USERSPACE FAT32 disk write/reopen/readback ok";
    static const char disk_append_message[] =
        "USERSPACE FAT32 tail append/reopen/readback ok";
    static const char disk_alloc_message[] =
        "USERSPACE FAT32 one-cluster allocation/reopen/readback ok";
    static const char disk_multi_message[] =
        "USERSPACE FAT32 multi-cluster allocation/reopen/readback ok";
    static const char missing[] = "/no/such/file";
    static const char probe[] = "/bin/fault_probe";
    static const char hello[] = "/bin/hello";
    static const char proc_message[] = "USERSPACE spawn/wait child exit=42 ok";
    static const char sleep_start[] = "USERSPACE sleep start";
    static const char sleep_done[] = "USERSPACE sleep done";
    static const char sleep_message[] = "USERSPACE sleep blocking/witness ok";
    static const char spin_probe[] = "/bin/spin_probe";
    static const char preempt_message[] = "USERSPACE timer preemption spin/witness ok";
    static const char doom_runtime_probe[] = "/bin/doom_runtime_probe";
    static const char shell[] = "/bin/sh";
    static const char shell_done[] = "USERSPACE shell exited status=0";
    unsigned char ident[7];

    if (bss_probe != 0) return 3;
    bss_probe = 0x4d414e534f4eULL;
    if (manson_syscall3(SYS_DEBUG_WRITE, 0, 1, 0) != -14) return 4;
    if (manson_syscall3(0x7fff, 0, 0, 0) != -38) return 5;
    long written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)message,
                                   sizeof(message) - 1, 0);
    if (written != (long)(sizeof(message) - 1)) return 2;

    if (manson_syscall3(SYS_OPEN, (long)(uintptr_t)missing, 0, 0) != -2) return 7;
    long fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)probe, 0, 0);
    if (fd < 3) return 8;
    if (manson_syscall3(SYS_READ, fd, 0, 1) != -14) return 9;
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)ident, 4) != 4) return 10;
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)(ident + 4), 3) != 3) return 11;
    if (ident[0] != 0x7f || ident[1] != 'E' || ident[2] != 'L' || ident[3] != 'F' ||
        ident[4] != 2 || ident[5] != 1 || ident[6] != 1) return 12;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 13;

    written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)fs_message,
                              sizeof(fs_message) - 1, 0);
    if (written != (long)(sizeof(fs_message) - 1)) return 14;

    unsigned char disk_data[sizeof(disk_expected) - 1U];
    fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)disk_path, 0, 0);
    if (fd < 3) return 38;
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)disk_data,
                        sizeof(disk_data)) != (long)sizeof(disk_data))
        return 39;
    for (size_t i = 0; i < sizeof(disk_data); i++)
        if (disk_data[i] != (unsigned char)disk_expected[i]) return 40;
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)disk_data, 1) != 0)
        return 41;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 42;
    written = manson_syscall3(SYS_DEBUG_WRITE,
                              (long)(uintptr_t)disk_message,
                              sizeof(disk_message) - 1U, 0);
    if (written != (long)(sizeof(disk_message) - 1U)) return 43;

    /* Existing-allocation write proof: advance to byte 500 without seek,
     * overwrite 40 bytes across the 512-byte cluster boundary, close, reopen,
     * and verify both the payload and adjacent bytes. */
    unsigned char discard[128];
    unsigned char write_pattern[40];
    unsigned char verify[42];
    for (size_t i = 0; i < sizeof(write_pattern); i++)
        write_pattern[i] = (unsigned char)(0xa0U + i);
    fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)disk_write_path, 0, 0);
    if (fd < 3) return 44;
    size_t advanced = 0;
    while (advanced < 500U) {
        size_t chunk = 500U - advanced;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 45;
        advanced += chunk;
    }
    if (manson_syscall3(SYS_WRITE, fd, (long)(uintptr_t)write_pattern,
                        sizeof(write_pattern)) != (long)sizeof(write_pattern))
        return 46;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 47;

    fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)disk_write_path, 0, 0);
    if (fd < 3) return 48;
    advanced = 0;
    while (advanced < 499U) {
        size_t chunk = 499U - advanced;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 49;
        advanced += chunk;
    }
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)verify,
                        sizeof(verify)) != (long)sizeof(verify)) return 50;
    if (verify[0] != (unsigned char)(7U + 499U * 13U)) return 51;
    for (size_t i = 0; i < sizeof(write_pattern); i++)
        if (verify[i + 1U] != write_pattern[i]) return 52;
    if (verify[41] != (unsigned char)(7U + 540U * 13U)) return 53;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 54;
    written = manson_syscall3(SYS_DEBUG_WRITE,
                              (long)(uintptr_t)disk_write_message,
                              sizeof(disk_write_message) - 1U, 0);
    if (written != (long)(sizeof(disk_write_message) - 1U)) return 55;

    /* Grow through the userspace fd path in two steps: consume the existing
     * tail capacity, then cross the next cluster boundary and force one FAT
     * allocation.  Close/reopen proves both payloads and the new size. */
    unsigned char append_pattern[100];
    unsigned char append_verify[100];
    unsigned char allocation_probe[225];
    for (size_t i = 0; i < sizeof(append_pattern); i++)
        append_pattern[i] = (unsigned char)(0x40U + i);
    for (size_t i = 0; i < sizeof(allocation_probe); i++)
        allocation_probe[i] = (unsigned char)(0xd0U + i);

    fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)disk_write_path, 0, 0);
    if (fd < 3) return 56;
    advanced = 0;
    while (advanced < 700U) {
        size_t chunk = 700U - advanced;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 57;
        advanced += chunk;
    }
    if (manson_syscall3(SYS_WRITE, fd, (long)(uintptr_t)append_pattern,
                        sizeof(append_pattern)) != (long)sizeof(append_pattern))
        return 58;
    if (manson_syscall3(SYS_WRITE, fd, (long)(uintptr_t)allocation_probe,
                        sizeof(allocation_probe)) !=
            (long)sizeof(allocation_probe))
        return 59;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 60;

    fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)disk_write_path, 0, 0);
    if (fd < 3) return 61;
    advanced = 0;
    while (advanced < 700U) {
        size_t chunk = 700U - advanced;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 62;
        advanced += chunk;
    }
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)append_verify,
                        sizeof(append_verify)) != (long)sizeof(append_verify))
        return 63;
    for (size_t i = 0; i < sizeof(append_verify); i++)
        if (append_verify[i] != append_pattern[i]) return 64;
    size_t allocation_read = 0;
    while (allocation_read < sizeof(allocation_probe)) {
        size_t chunk = sizeof(allocation_probe) - allocation_read;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 65;
        for (size_t i = 0; i < chunk; i++)
            if (discard[i] != (unsigned char)(0xd0U + allocation_read + i))
                return 68;
        allocation_read += chunk;
    }
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, 1) != 0)
        return 69;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 66;
    written = manson_syscall3(SYS_DEBUG_WRITE,
                              (long)(uintptr_t)disk_append_message,
                              sizeof(disk_append_message) - 1U, 0);
    if (written != (long)(sizeof(disk_append_message) - 1U)) return 67;
    written = manson_syscall3(SYS_DEBUG_WRITE,
                              (long)(uintptr_t)disk_alloc_message,
                              sizeof(disk_alloc_message) - 1U, 0);
    if (written != (long)(sizeof(disk_alloc_message) - 1U)) return 70;

    /* One syscall must now grow across two fresh clusters. */
    unsigned char multi_pattern[1024];
    for (size_t i = 0; i < sizeof(multi_pattern); i++)
        multi_pattern[i] = (unsigned char)(0x31U + i * 7U);

    fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)disk_write_path, 0, 0);
    if (fd < 3) return 71;
    advanced = 0;
    while (advanced < 1025U) {
        size_t chunk = 1025U - advanced;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 72;
        advanced += chunk;
    }
    if (manson_syscall3(SYS_WRITE, fd, (long)(uintptr_t)multi_pattern,
                        sizeof(multi_pattern)) !=
            (long)sizeof(multi_pattern))
        return 73;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 74;

    fd = manson_syscall3(SYS_OPEN, (long)(uintptr_t)disk_write_path, 0, 0);
    if (fd < 3) return 75;
    advanced = 0;
    while (advanced < 1025U) {
        size_t chunk = 1025U - advanced;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 76;
        advanced += chunk;
    }
    size_t multi_read = 0;
    while (multi_read < sizeof(multi_pattern)) {
        size_t chunk = sizeof(multi_pattern) - multi_read;
        if (chunk > sizeof(discard)) chunk = sizeof(discard);
        if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, chunk) !=
            (long)chunk) return 77;
        for (size_t i = 0; i < chunk; i++)
            if (discard[i] != (unsigned char)(0x31U + (multi_read + i) * 7U))
                return 78;
        multi_read += chunk;
    }
    if (manson_syscall3(SYS_READ, fd, (long)(uintptr_t)discard, 1) != 0)
        return 79;
    if (manson_syscall3(SYS_CLOSE, fd, 0, 0) != 0) return 80;
    written = manson_syscall3(SYS_DEBUG_WRITE,
                              (long)(uintptr_t)disk_multi_message,
                              sizeof(disk_multi_message) - 1U, 0);
    if (written != (long)(sizeof(disk_multi_message) - 1U)) return 81;

    long runtime_probe = manson_syscall3(
        SYS_SPAWN, (long)(uintptr_t)doom_runtime_probe, 0, 0);
    if (runtime_probe < 3) return 82;
    int64_t runtime_status = -1;
    if (manson_syscall3(SYS_WAITPID, runtime_probe,
                        (long)(uintptr_t)&runtime_status, 0) != runtime_probe)
        return 83;
    if (runtime_status != 0) return 84;

    if (manson_syscall3(SYS_YIELD, 0, 0, 0) != 0) return 15;

    long child = manson_syscall3(SYS_SPAWN, (long)(uintptr_t)hello, 0, 0);
    if (child < 3) return 16;
    int64_t child_status = -1;
    if (manson_syscall3(SYS_WAITPID, child, (long)(uintptr_t)&child_status, 0) != child)
        return 17;
    if (child_status != 42) return 18;
    written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)proc_message,
                              sizeof(proc_message) - 1, 0);
    if (written != (long)(sizeof(proc_message) - 1)) return 19;

    /* The witness is queued on this CPU before init enters SLEEP_NS.  Because
     * kernel execution is non-preemptible, it can print before sleep_done only
     * if SLEEP_NS really parks init instead of spinning in the syscall. */
    written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)sleep_start,
                              sizeof(sleep_start) - 1, 0);
    if (written != (long)(sizeof(sleep_start) - 1)) return 20;
    long sleep_witness = manson_syscall3(SYS_SPAWN,
                                         (long)(uintptr_t)hello, 0, 0);
    if (sleep_witness < 3) return 21;
    if (manson_syscall3(SYS_SLEEP_NS, 0, 0, 0) != 0) return 22;
    if (manson_syscall3(SYS_SLEEP_NS, -1, 0, 0) != -22) return 23;
    if (manson_syscall3(SYS_SLEEP_NS, 20000000, 0, 0) != 0) return 24;
    written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)sleep_done,
                              sizeof(sleep_done) - 1, 0);
    if (written != (long)(sizeof(sleep_done) - 1)) return 25;
    int64_t sleep_witness_status = -1;
    if (manson_syscall3(SYS_WAITPID, sleep_witness,
                        (long)(uintptr_t)&sleep_witness_status, 0) != sleep_witness)
        return 26;
    if (sleep_witness_status != 42) return 27;
    written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)sleep_message,
                              sizeof(sleep_message) - 1, 0);
    if (written != (long)(sizeof(sleep_message) - 1)) return 28;

    /*
     * The same-CPU spinner queues its own witness, then makes no syscall/yield
     * for 100M TSC ticks.  The witness can therefore run before the spinner
     * finishes only if the local timer preempts CPL3.
     */
    long spinner = manson_syscall3(SYS_SPAWN, (long)(uintptr_t)spin_probe, 0, 0);
    if (spinner < 3) return 29;
    int64_t spin_status = -1;
    if (manson_syscall3(SYS_WAITPID, spinner, (long)(uintptr_t)&spin_status, 0) !=
        spinner) return 30;
    if (spin_status != 77) return 31;
    written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)preempt_message,
                              sizeof(preempt_message) - 1, 0);
    if (written != (long)(sizeof(preempt_message) - 1)) return 32;

    long shell_pid = manson_syscall3(SYS_SPAWN, (long)(uintptr_t)shell, 0, 0);
    if (shell_pid < 3) return 33;
    int64_t shell_status = -1;
    if (manson_syscall3(SYS_WAITPID, shell_pid, (long)(uintptr_t)&shell_status, 0) !=
        shell_pid) return 34;
    if (shell_status != 0) return 35;
    written = manson_syscall3(SYS_DEBUG_WRITE, (long)(uintptr_t)shell_done,
                              sizeof(shell_done) - 1, 0);
    if (written != (long)(sizeof(shell_done) - 1)) return 36;
    if (manson_syscall3(SYS_CONSOLE_RELEASE, 0, 0, 0) != 0) return 37;
    return 0;
}
