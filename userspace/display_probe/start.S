.section .text.entry,"ax",@progbits
.global _start
.type _start,@function
.extern display_probe_main
_start:
    andq $-16, %rsp
    call display_probe_main
    movq %rax, %rdi
    movq $1, %rax
    syscall
1:
    hlt
    jmp 1b
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
