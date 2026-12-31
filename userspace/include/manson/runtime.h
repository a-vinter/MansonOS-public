#ifndef MANSON_USER_RUNTIME_H
#define MANSON_USER_RUNTIME_H

#include <manson/syscall_abi.h>
#include <manson/display_abi.h>
#include <manson/input_abi.h>
#include <stddef.h>
#include <stdint.h>

static inline int64_t manson_syscall6(uint64_t number, uint64_t arg0,
                                      uint64_t arg1, uint64_t arg2,
                                      uint64_t arg3, uint64_t arg4,
                                      uint64_t arg5) {
    register uint64_t rax __asm__("rax") = number;
    register uint64_t rdi __asm__("rdi") = arg0;
    register uint64_t rsi __asm__("rsi") = arg1;
    register uint64_t rdx __asm__("rdx") = arg2;
    register uint64_t r10 __asm__("r10") = arg3;
    register uint64_t r8 __asm__("r8") = arg4;
    register uint64_t r9 __asm__("r9") = arg5;
    __asm__ volatile("syscall"
                     : "+a"(rax)
                     : "D"(rdi), "S"(rsi), "d"(rdx), "r"(r10), "r"(r8),
                       "r"(r9)
                     : "rcx", "r11", "memory");
    return (int64_t)rax;
}

static inline int64_t manson_syscall0(uint64_t number) {
    return manson_syscall6(number, 0, 0, 0, 0, 0, 0);
}

static inline int64_t manson_syscall1(uint64_t number, uint64_t arg0) {
    return manson_syscall6(number, arg0, 0, 0, 0, 0, 0);
}

static inline int64_t manson_syscall2(uint64_t number, uint64_t arg0,
                                      uint64_t arg1) {
    return manson_syscall6(number, arg0, arg1, 0, 0, 0, 0);
}

static inline int64_t manson_syscall3(uint64_t number, uint64_t arg0,
                                      uint64_t arg1, uint64_t arg2) {
    return manson_syscall6(number, arg0, arg1, arg2, 0, 0, 0);
}

static inline int64_t manson_syscall4(uint64_t number, uint64_t arg0,
                                      uint64_t arg1, uint64_t arg2,
                                      uint64_t arg3) {
    return manson_syscall6(number, arg0, arg1, arg2, arg3, 0, 0);
}

static inline int64_t manson_debug_write(const char *text, size_t length) {
    return manson_syscall3(MANSON_SYS_DEBUG_WRITE, (uintptr_t)text, length, 0);
}

static inline int64_t manson_open(const char *path) {
    return manson_syscall2(MANSON_SYS_OPEN, (uintptr_t)path, 0);
}

static inline int64_t manson_read(int64_t fd, void *buffer, size_t length) {
    return manson_syscall3(MANSON_SYS_READ, (uint64_t)fd, (uintptr_t)buffer,
                           length);
}

static inline int64_t manson_close(int64_t fd) {
    return manson_syscall1(MANSON_SYS_CLOSE, (uint64_t)fd);
}

static inline int64_t manson_sleep_ns(uint64_t duration_ns) {
    return manson_syscall1(MANSON_SYS_SLEEP_NS, duration_ns);
}

static inline uint64_t manson_monotonic_ns(void) {
    return (uint64_t)manson_syscall0(MANSON_SYS_TIME_MONOTONIC_NS);
}

static inline int64_t manson_file_size(int64_t fd) {
    return manson_syscall1(MANSON_SYS_FILE_SIZE, (uint64_t)fd);
}

static inline int64_t manson_file_read_at(int64_t fd, void *buffer,
                                          size_t length, uint64_t offset) {
    return manson_syscall4(MANSON_SYS_FILE_READ_AT, (uint64_t)fd,
                           (uintptr_t)buffer, length, offset);
}

static inline int64_t manson_vm_alloc(size_t pages, uint64_t flags) {
    return manson_syscall2(MANSON_SYS_VM_ALLOC, pages, flags);
}

static inline int64_t manson_vm_release(uintptr_t base, size_t pages) {
    return manson_syscall2(MANSON_SYS_VM_RELEASE, base, pages);
}

static inline int64_t manson_display_acquire(void) {
    return manson_syscall0(MANSON_SYS_DISPLAY_ACQUIRE);
}

static inline int64_t manson_display_info(struct manson_display_info *info) {
    return manson_syscall1(MANSON_SYS_DISPLAY_INFO, (uintptr_t)info);
}

static inline int64_t manson_display_present(const uint32_t *pixels,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t pitch) {
    return manson_syscall4(MANSON_SYS_DISPLAY_PRESENT, (uintptr_t)pixels,
                           width, height, pitch);
}

static inline int64_t manson_display_release(void) {
    return manson_syscall0(MANSON_SYS_DISPLAY_RELEASE);
}

static inline int64_t manson_input_acquire(void) {
    return manson_syscall0(MANSON_SYS_INPUT_ACQUIRE);
}

static inline int64_t manson_input_poll(struct manson_input_event *events,
                                        size_t count) {
    return manson_syscall3(MANSON_SYS_INPUT_POLL, (uintptr_t)events, count, 0);
}

static inline int64_t manson_input_release(void) {
    return manson_syscall0(MANSON_SYS_INPUT_RELEASE);
}

#endif
