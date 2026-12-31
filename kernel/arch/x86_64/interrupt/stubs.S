.section .text
.extern interrupt_dispatch

.set MSR_GS_BASE, 0xc0000101

.macro PUSH_REGS
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
.endm
.macro POP_REGS
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
.endm

.global isr_common
isr_common:
    PUSH_REGS
    /* Hardware pushed CS at +144. User entries need the kernel GS base. */
    testb $3, 144(%rsp)
    jz 1f
    swapgs
1:
    cld
    movq %rsp, %rdi
    movq %rsp, %rax
    andq $-16, %rsp
    subq $16, %rsp
    movq %rax, 8(%rsp)
    call interrupt_dispatch
    movq 8(%rsp), %rsp
    POP_REGS
    /* After POP_REGS, CS is vector/error/RIP/CS = +24. */
    testb $3, 24(%rsp)
    jz 2f
    swapgs
2:
    addq $16, %rsp
    iretq

/*
 * NMI/#DF/#MC use IST and cannot trust saved CS to describe GS state.  In
 * particular, SYSCALL has already loaded a ring-0 CS before its first SWAPGS.
 * Kernel GS bases live in the canonical high half; user GS is constrained to
 * the low half.  Preserve whether this entry had to SWAPGS in callee-saved r12.
 */
.global isr_paranoid_common
isr_paranoid_common:
    PUSH_REGS
    xorl %r12d, %r12d
    movl $MSR_GS_BASE, %ecx
    rdmsr
    testl %edx, %edx
    js 3f
    swapgs
    movl $1, %r12d
3:
    cld
    movq %rsp, %rdi
    movq %rsp, %rax
    andq $-16, %rsp
    subq $16, %rsp
    movq %rax, 8(%rsp)
    call interrupt_dispatch
    movq 8(%rsp), %rsp
    testl %r12d, %r12d
    jz 4f
    swapgs
4:
    POP_REGS
    addq $16, %rsp
    iretq

.macro ISR_NOERR n
    .global isr\n
isr\n:
    pushq $0
    pushq $\n
    jmp isr_common
.endm
.macro ISR_ERR n
    .global isr\n
isr\n:
    pushq $\n
    jmp isr_common
.endm
.macro ISR_PARANOID_NOERR n
    .global isr\n
isr\n:
    pushq $0
    pushq $\n
    jmp isr_paranoid_common
.endm
.macro ISR_PARANOID_ERR n
    .global isr\n
isr\n:
    pushq $\n
    jmp isr_paranoid_common
.endm

ISR_NOERR 0
ISR_NOERR 1
ISR_PARANOID_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_PARANOID_ERR 8
ISR_NOERR 9
ISR_ERR 10
ISR_ERR 11
ISR_ERR 12
ISR_ERR 13
ISR_ERR 14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR 17
ISR_PARANOID_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR 21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR 29
ISR_ERR 30
ISR_NOERR 31
ISR_NOERR 32
ISR_NOERR 33
ISR_NOERR 36
ISR_NOERR 44

/* Device vectors need distinct stubs so the C dispatcher receives the real
 * vector rather than the legacy catch-all value 255. */
ISR_NOERR 64
ISR_NOERR 65
ISR_NOERR 66
ISR_NOERR 67
ISR_NOERR 68
ISR_NOERR 69
ISR_NOERR 70
ISR_NOERR 71
ISR_NOERR 72
ISR_NOERR 73
ISR_NOERR 74
ISR_NOERR 75
ISR_NOERR 76
ISR_NOERR 77
ISR_NOERR 78
ISR_NOERR 79
ISR_NOERR 80
ISR_NOERR 81
ISR_NOERR 82
ISR_NOERR 83
ISR_NOERR 84
ISR_NOERR 85
ISR_NOERR 86
ISR_NOERR 87
ISR_NOERR 88
ISR_NOERR 89
ISR_NOERR 90
ISR_NOERR 91
ISR_NOERR 92
ISR_NOERR 93
ISR_NOERR 94
ISR_NOERR 95
ISR_NOERR 96
ISR_NOERR 97
ISR_NOERR 98
ISR_NOERR 99
ISR_NOERR 100
ISR_NOERR 101
ISR_NOERR 102
ISR_NOERR 103
ISR_NOERR 104
ISR_NOERR 105
ISR_NOERR 106
ISR_NOERR 107
ISR_NOERR 108
ISR_NOERR 109
ISR_NOERR 110
ISR_NOERR 111
ISR_NOERR 112
ISR_NOERR 113
ISR_NOERR 114
ISR_NOERR 115
ISR_NOERR 116
ISR_NOERR 117
ISR_NOERR 118
ISR_NOERR 119
ISR_NOERR 120
ISR_NOERR 121
ISR_NOERR 122
ISR_NOERR 123
ISR_NOERR 124
ISR_NOERR 125
ISR_NOERR 126
ISR_NOERR 127

ISR_NOERR 240
ISR_NOERR 241
ISR_NOERR 242
ISR_NOERR 243
ISR_PARANOID_NOERR 254
ISR_NOERR 255

.global isr_default
isr_default:
    pushq $0
    pushq $255
    jmp isr_common

.section .rodata
.macro ISR_POINTER n
    .quad isr\n
.endm
.global dynamic_isr_stubs
dynamic_isr_stubs:
ISR_POINTER 64
ISR_POINTER 65
ISR_POINTER 66
ISR_POINTER 67
ISR_POINTER 68
ISR_POINTER 69
ISR_POINTER 70
ISR_POINTER 71
ISR_POINTER 72
ISR_POINTER 73
ISR_POINTER 74
ISR_POINTER 75
ISR_POINTER 76
ISR_POINTER 77
ISR_POINTER 78
ISR_POINTER 79
ISR_POINTER 80
ISR_POINTER 81
ISR_POINTER 82
ISR_POINTER 83
ISR_POINTER 84
ISR_POINTER 85
ISR_POINTER 86
ISR_POINTER 87
ISR_POINTER 88
ISR_POINTER 89
ISR_POINTER 90
ISR_POINTER 91
ISR_POINTER 92
ISR_POINTER 93
ISR_POINTER 94
ISR_POINTER 95
ISR_POINTER 96
ISR_POINTER 97
ISR_POINTER 98
ISR_POINTER 99
ISR_POINTER 100
ISR_POINTER 101
ISR_POINTER 102
ISR_POINTER 103
ISR_POINTER 104
ISR_POINTER 105
ISR_POINTER 106
ISR_POINTER 107
ISR_POINTER 108
ISR_POINTER 109
ISR_POINTER 110
ISR_POINTER 111
ISR_POINTER 112
ISR_POINTER 113
ISR_POINTER 114
ISR_POINTER 115
ISR_POINTER 116
ISR_POINTER 117
ISR_POINTER 118
ISR_POINTER 119
ISR_POINTER 120
ISR_POINTER 121
ISR_POINTER 122
ISR_POINTER 123
ISR_POINTER 124
ISR_POINTER 125
ISR_POINTER 126
ISR_POINTER 127
.section .note.GNU-stack,"",@progbits
