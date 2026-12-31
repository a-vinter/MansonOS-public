.section .text.start,"ax",@progbits
.global _start
.type _start,@function
.extern preempt_probe_main
_start:
    xorq %rbp, %rbp
    call preempt_probe_main
    movq %rax, %rdi
    movq $1, %rax
    syscall
1:
    pause
    jmp 1b
.section .note.GNU-stack,"",@progbits
