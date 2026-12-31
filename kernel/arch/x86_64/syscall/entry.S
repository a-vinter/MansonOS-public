.section .text
.extern syscall_dispatch

.set CPU_SYSCALL_USER_RSP, 24
.set CPU_SYSCALL_KERNEL_RSP, 32

.global syscall_entry
.type syscall_entry,@function
syscall_entry:
    /* SYSCALL does not switch stacks. FMASK has already cleared IF and DF. */
    swapgs
    movq %rsp, %gs:CPU_SYSCALL_USER_RSP
    movq %gs:CPU_SYSCALL_KERNEL_RSP, %rsp

    pushq %gs:CPU_SYSCALL_USER_RSP
    pushq %r11
    pushq %rcx
    pushq %rax
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    pushq %r9
    pushq %r8
    pushq %r10
    pushq %rdx
    pushq %rsi
    pushq %rdi

    cld
    movq %rsp, %rdi
    call syscall_dispatch
    /* SYS_YIELD may resume with IF set; return sequencing must be atomic. */
    cli
    movq %rax, 96(%rsp)

    popq %rdi
    popq %rsi
    popq %rdx
    popq %r10
    popq %r8
    popq %r9
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    popq %rax
    movq 0(%rsp), %rcx
    movq 8(%rsp), %r11
    movq 16(%rsp), %rsp
    swapgs
    sysretq

.global arch_enter_user
.type arch_enter_user,@function
arch_enter_user:
    mov $0x1b, %ax
    mov %ax, %ds
    mov %ax, %es
    pushq $0x1b
    pushq %rsi
    pushq $0x202
    pushq $0x23
    pushq %rdi
    swapgs
    iretq
.section .note.GNU-stack,"",@progbits
