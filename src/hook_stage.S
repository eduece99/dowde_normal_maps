/* hook_stage.S — trampoline and hook for spCreateDevice (RVA 0x1af10) */
    .text
    .globl hook_func

hook_func:
    push    %rax
    push    %rcx
    push    %rdx
    push    %rbx
    push    %rbp
    push    %rsi
    push    %rdi
    push    %r8
    push    %r9
    push    %r10
    push    %r11
    push    %r12
    push    %r13
    push    %r14
    push    %r15

    mov     %rcx, saved_rcx(%rip)
    mov     %rdx, saved_rdx(%rip)

    call    hook_log

    pop     %r15
    pop     %r14
    pop     %r13
    pop     %r12
    pop     %r11
    pop     %r10
    pop     %r9
    pop     %r8
    pop     %rdi
    pop     %rsi
    pop     %rbp
    pop     %rbx
    pop     %rdx
    pop     %rcx
    pop     %rax

    jmp     *trampoline_ptr(%rip)
