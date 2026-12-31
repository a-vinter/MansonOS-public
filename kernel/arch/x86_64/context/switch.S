.section .text
.global context_switch
.type context_switch,@function
context_switch:
    /*
     * RFLAGS is caller-clobbered by the SysV ABI, and this function is only
     * entered from scheduler paths with IRQs disabled.  Do not save/restore
     * flags per thread: normal yields restore IF in C, while timer-preempted
     * interrupt frames keep IF clear until their eventual IRET.
     */
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq (%rsi), %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
.section .note.GNU-stack,"",@progbits
