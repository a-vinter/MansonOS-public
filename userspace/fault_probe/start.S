.section .text.start,"ax",@progbits
.global _start
.type _start,@function
_start:
    xorq %rbp, %rbp
    xorq %rax, %rax
    leaq message(%rip), %rdi
    movq $(message_end-message), %rsi
    xorq %rdx, %rdx
    syscall
    ud2
1:
    pause
    jmp 1b

.section .rodata,"a",@progbits
message:
    .ascii "fault probe"
message_end:
.section .note.GNU-stack,"",@progbits
