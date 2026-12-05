    .text
    .globl _entry
_entry:
    call _mode
    test %eax, %eax
    jne _bad
    call _external
    mov %eax, %ebx
    mov $_external, %eax
    call *%eax
    add %eax, %ebx
    call _tail
_after_tail:
    add %eax, %ebx
    jmp _finish
_tail:
    xor %eax, %eax
    push $0
    push $_via_return
    .org 0x40, 0x90
    ret $4
_via_return:
    cmpl $_after_tail, (%esp)
    jne _bad
    jmp _external
_bad:
    jmp _excluded
    .org 0x60, 0x90
_finish:
    movl $0x000015b8, _rewritten
    movw %dx, _rewritten + 4
    call _rewritten
    add %ebx, %eax
    jmp _tail_import
    .org 0x80, 0x90
_rewritten:
    ud2
    .org 0x90, 0x90
_tail_import:
    push %eax
    push $0x1234
    push $_after_import
    test $1, %ecx
    je _jump_import
    addl $1, (%esp)
    .org 0xa8, 0x90
_jump_import:
    jmp *__imp__SetLastError@4
_after_import:
    call *__imp__GetLastError@0
    cmp $0x1234, %eax
    pop %eax
    jne _bad
    push %edi
    push %esi
    mov %esp, %esi
    mov %eax, %edi
    push $0
    call _return_wrapper
    cmp %esi, %esp
    jne _bad
    inc %edi
    cmp %edi, %eax
    jne _bad
    dec %eax
    dec %edi
    call _direct_wrapper
    call _multi_caller
    cmp %esi, %esp
    jne _bad
    cmp %edi, %eax
    jne _bad
    pop %esi
    pop %edi
    ret
    .org 0x100, 0x90
_return_wrapper:
    push $0
    push $0
    push $0
    call _return_helper
_return_continuation:
    inc %eax
    add $12, %esp
    ret $4
    .org 0x120, 0x90
_return_helper:
    test $2, %ecx
    je _pop_return
    incl (%esp)
_pop_return:
    pop %edx
    .org 0x130, 0x90
    jmp *-4(%esp)
    .org 0x140, 0x90
_direct_wrapper:
    push $_after_direct
    jmp _direct_callee
    .org 0x150, 0x90
_after_direct:
    dec %eax
    ret
    .org 0x160, 0x90
_direct_callee:
    inc %eax
    ret
    .org 0x170, 0x90
_multi_caller:
    push $0
    call _cleanup
_first_return:
    dec %eax
    push $0
    call _cleanup
_second_return:
    dec %eax
    ret
    .org 0x190, 0x90
_cleanup:
    test $4, %ecx
    je _cleanup_stack
    movl $_direct_callee, (%esp)
_cleanup_stack:
    inc %eax
    add $8, %esp
    .org 0x1a8, 0x90
    jmp *-8(%esp)
    # A truncated instruction at the end of the scope, for manifest validation.
    .byte 0x0f
    .org 0x1b0, 0x90

    .section .extcode,"xr"
_mode:
    ud2
    .org 8
_external:
    ud2
    .org 16
_excluded:
    mov $42, %eax
    ret
