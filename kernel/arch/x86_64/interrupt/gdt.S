.section .text
.global gdt_load_asm
.type gdt_load_asm,@function
gdt_load_asm:
    lgdt (%rdi)
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    pushq $0x08
    leaq 1f(%rip), %rax
    pushq %rax
    lretq
1:
    mov $0x28, %ax
    ltr %ax
    ret
.section .note.GNU-stack,"",@progbits
