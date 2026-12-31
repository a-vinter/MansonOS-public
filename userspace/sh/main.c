#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum {
    SYS_EXIT = 1,
    SYS_READ = 4,
    SYS_SPAWN = 6,
    SYS_WAITPID = 7,
    SYS_WRITE = 8,
    SYS_READDIR = 10,
};

static inline long manson_syscall3(long number, long arg0, long arg1, long arg2) {
    register long rax __asm__("rax") = number;
    register long rdi __asm__("rdi") = arg0;
    register long rsi __asm__("rsi") = arg1;
    register long rdx __asm__("rdx") = arg2;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(rdi), "S"(rsi), "d"(rdx)
                     : "rcx", "r11", "memory");
    return rax;
}

static size_t cstrlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static int cstrcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static long write_bytes(const char *data, size_t length) {
    return manson_syscall3(SYS_WRITE, 1, (long)(uintptr_t)data, (long)length);
}

static long write_str(const char *s) {
    return write_bytes(s, cstrlen(s));
}

static void write_status(int64_t value) {
    char buf[32];
    size_t pos = sizeof(buf);
    uint64_t mag;
    bool neg = value < 0;
    if (neg) mag = (uint64_t)(-(value + 1)) + 1;
    else mag = (uint64_t)value;
    do {
        buf[--pos] = (char)('0' + mag % 10);
        mag /= 10;
    } while (mag && pos);
    if (neg && pos) buf[--pos] = '-';
    write_bytes(buf + pos, sizeof(buf) - pos);
}

static long read_line(char *line, size_t capacity) {
    size_t length = 0;
    for (;;) {
        char chunk[32];
        long got = manson_syscall3(SYS_READ, 0, (long)(uintptr_t)chunk, sizeof(chunk));
        if (got < 0) return got;
        for (long i = 0; i < got; i++) {
            char c = chunk[i];
            if (c == '\r') c = '\n';
            if (c == '\n') {
                write_str("\n");
                line[length] = '\0';
                return (long)length;
            }
            if (c == '\b' || c == 0x7f) {
                if (length) {
                    length--;
                    write_str("\b \b");
                }
                continue;
            }
            if (c >= 32 && c < 127 && length + 1 < capacity) {
                line[length++] = c;
                write_bytes(&c, 1);
            }
        }
    }
}

static void command_ls(void) {
    char path[128];
    for (uint64_t index = 0;; index++) {
        long length = manson_syscall3(SYS_READDIR, (long)index,
                                      (long)(uintptr_t)path, sizeof(path));
        if (length == 0) return;
        if (length < 0) {
            write_str("ls: readdir failed ");
            write_status(length);
            write_str("\n");
            return;
        }
        write_str("/");
        write_bytes(path, (size_t)length);
        write_str("\n");
    }
}

static void run_external(const char *name) {
    char path[128];
    static const char prefix[] = "/bin/";
    size_t name_length = cstrlen(name);
    if (name_length + sizeof(prefix) > sizeof(path)) {
        write_str("sh: command too long\n");
        return;
    }
    for (size_t i = 0; i < sizeof(prefix) - 1; i++) path[i] = prefix[i];
    for (size_t i = 0; i <= name_length; i++) path[sizeof(prefix) - 1 + i] = name[i];

    long pid = manson_syscall3(SYS_SPAWN, (long)(uintptr_t)path, 0, 0);
    if (pid == -2) {
        write_str("sh: command not found: ");
        write_str(name);
        write_str("\n");
        return;
    }
    if (pid < 0) {
        write_str("sh: spawn failed ");
        write_status(pid);
        write_str("\n");
        return;
    }

    int64_t status = -1;
    long waited = manson_syscall3(SYS_WAITPID, pid, (long)(uintptr_t)&status, 0);
    if (waited != pid) {
        write_str("sh: wait failed ");
        write_status(waited);
        write_str("\n");
        return;
    }
    write_str(name);
    write_str(": exit ");
    write_status(status);
    write_str("\n");
}

long sh_main(void) {
    char line[128];
    write_str("MANSON userspace shell\n");
    write_str("type 'help' for commands\n");

    for (;;) {
        write_str("manson$ ");
        long length = read_line(line, sizeof(line));
        if (length < 0) return 20;
        if (length == 0) continue;
        if (!cstrcmp(line, "help")) {
            write_str("builtins: help ls exit; executables: /bin/*\n");
        } else if (!cstrcmp(line, "ls")) {
            command_ls();
        } else if (!cstrcmp(line, "exit")) {
            write_str("logout\n");
            return 0;
        } else {
            run_external(line);
        }
    }
}
