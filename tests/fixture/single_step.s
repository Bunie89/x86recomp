    .text
    .globl _entry
_entry:
    pushl $_handler
    pushl %fs:0
    movl %esp, %fs:0
    pushl $0x13572468
    movl $0x2468ACE0, %eax
    clc
    .byte 0xf1
_after_step:
    jnc _fail
    cmpl $0x68ACE024, %eax
    jne _fail
    popl %edx
    cmpl $0x13572468, %edx
    jne _fail
    popl %fs:0
    addl $4, %esp
    movl $42, %eax
    ret
_fail:
    pushl $1
    call _ExitProcess@4

    .org 0x80, 0x90
_handler:
    movl 4(%esp), %edx       # EXCEPTION_RECORD
    cmpl $0x80000004, (%edx)
    jne _search
    cmpl $0, 4(%edx)        # ExceptionFlags
    jne _search
    cmpl $_after_step, 0xc(%edx)
    jne _search
    cmpl $0, 0x10(%edx)    # NumberParameters
    jne _search
    movl 12(%esp), %ecx     # CONTEXT
    cmpl $_after_step, 0xb8(%ecx)
    jne _search
    cmpl $0x2468ACE0, 0xb0(%ecx)
    jne _search
    movl 0xc4(%ecx), %edx
    cmpl $0x13572468, (%edx)
    jne _search
    movl $0x68ACE024, 0xb0(%ecx)
    orl $1, 0xc0(%ecx)
    xorl %eax, %eax         # ExceptionContinueExecution
    leal 4(%esp), %esp
    jmp *-4(%esp)
_search:
    movl $1, %eax           # ExceptionContinueSearch
    ret
