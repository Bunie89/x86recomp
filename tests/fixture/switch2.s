// 32-bit guest fixture: a byte-indexed two-level switch of the form
// MSVC emits without movzx (`xor edx, edx; mov dl, byte [eax+table]`).
// The target table repeats an address, so the recovered C++ switch must
// emit one case label per target or it will not compile. No jumptables.tsv
// entry is supplied: the lifter has to recover the table itself.
//
// switch_test(0) = 10, (1) = 10, (2) = 30, anything else = 0.

    .section .text,"xr"
    .globl _entry
_entry:
    pushl $0
    call switch_test
    addl $4, %esp
    cmpl $10, %eax
    jne .Lfail
    pushl $1
    call switch_test
    addl $4, %esp
    cmpl $10, %eax
    jne .Lfail
    pushl $2
    call switch_test
    addl $4, %esp
    cmpl $30, %eax
    jne .Lfail
    pushl $3
    call switch_test
    addl $4, %esp
    testl %eax, %eax
    jne .Lfail
    pushl $42
    call _ExitThread@4
    hlt

.Lfail:
    pushl $1
    call _ExitThread@4
    hlt

switch_test:
    movl 4(%esp), %eax
    cmpl $2, %eax
    ja .Ldefault
    xorl %edx, %edx
    movb .Lindex(%eax), %dl
    jmp *.Ltargets(,%edx,4)

.Lcase0:
    movl $10, %eax
    ret
.Lcase1:
    movl $30, %eax
    ret
.Ldefault:
    xorl %eax, %eax
    ret

    .p2align 2
.Lindex:
    .byte 0, 1, 2
    .p2align 2
.Ltargets:
    .long .Lcase0, .Lcase0, .Lcase1
