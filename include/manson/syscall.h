#ifndef MANSON_SYSCALL_H
#define MANSON_SYSCALL_H

#include <manson/types.h>
#include <manson/compiler.h>
#include <manson/input_abi.h>
#include <manson/syscall_abi.h>
/* WAITPID writes int64_t status: the exit code, or -256-vector for a fault. */

#define MANSON_INPUT_SYSCALL_MAX 8U

/* Exact stack layout constructed by syscall_entry.S. */
struct syscall_frame {
    uint64_t rdi, rsi, rdx, r10, r8, r9;
    uint64_t r15, r14, r13, r12, rbp, rbx, rax;
    uint64_t user_rip, user_rflags, user_rsp;
};

void syscall_init_cpu(void);
uint64_t syscall_dispatch(struct syscall_frame *frame);
NORETURN void arch_enter_user(uintptr_t rip, uintptr_t rsp);
bool syscall_input_selftest(void);

#endif
