// 32-bit guest fixture for switch tables whose index is adjusted after the
// bounds check:
//   sub r, k; jb jmp [r*4+table]   (r = -k..-1, the _memmove tail)
//   cmp r, N; jb neg r; jmp [r*4+table]
// and for an unmasked `and r, mask; jmp [r*4+table]` whose table is in
// .data. No jumptables.tsv entry is supplied: the lifter has to recover
// each table itself.
//
// sub_test(0..3) = 10,20,30,40; other inputs = 99.
// neg_test(0..7) = 100..107; other inputs = 199.
// mask_test(i) = 200 + (i & 3).

    .section .text,"xr"
    .globl _entry
_entry:
    xorl %ebx, %ebx

    pushl $0
    call sub_test
    addl $4, %esp
    cmpl $10, %eax
    jne .Lfail
    pushl $1
    call sub_test
    addl $4, %esp
    cmpl $20, %eax
    jne .Lfail
    pushl $2
    call sub_test
    addl $4, %esp
    cmpl $30, %eax
    jne .Lfail
    pushl $3
    call sub_test
    addl $4, %esp
    cmpl $40, %eax
    jne .Lfail
    pushl $4
    call sub_test
    addl $4, %esp
    cmpl $99, %eax
    jne .Lfail

    xorl %ebx, %ebx
.Lneg_loop:
    pushl %ebx
    call neg_test
    addl $4, %esp
    leal 100(%ebx), %ecx
    cmpl %ecx, %eax
    jne .Lfail
    incl %ebx
    cmpl $8, %ebx
    jb .Lneg_loop
    pushl $8
    call neg_test
    addl $4, %esp
    cmpl $199, %eax
    jne .Lfail

    xorl %ebx, %ebx
.Lmask_loop:
    pushl %ebx
    call mask_test
    addl $4, %esp
    movl %ebx, %ecx
    andl $3, %ecx
    addl $200, %ecx
    cmpl %ecx, %eax
    jne .Lfail
    incl %ebx
    cmpl $8, %ebx
    jb .Lmask_loop

    pushl $42
    call _ExitThread@4
    hlt

.Lfail:
    pushl $1
    call _ExitThread@4
    hlt

// sub eax,4; jb .Lsub_dispatch; the table ends at the jmp displacement.
sub_test:
    movl 4(%esp), %eax
    subl $4, %eax
    jb .Lsub_dispatch
    movl $99, %eax
    ret
.Lsub_dispatch:
    jmp *.Lsub_targets_end(,%eax,4)
.Lsub_case0:
    movl $10, %eax
    ret
.Lsub_case1:
    movl $20, %eax
    ret
.Lsub_case2:
    movl $30, %eax
    ret
.Lsub_case3:
    movl $40, %eax
    ret
    .p2align 2
.Lsub_targets_start:
    .long .Lsub_case0, .Lsub_case1, .Lsub_case2, .Lsub_case3
.Lsub_targets_end:

// cmp eax,8; jb .Lneg_dispatch; neg eax; jmp table. The table's last
// entry is the displacement, so index 0 selects .Lneg_case0.
neg_test:
    movl 4(%esp), %eax
    cmpl $8, %eax
    jb .Lneg_dispatch
    movl $199, %eax
    ret
.Lneg_dispatch:
    negl %eax
    jmp *.Lneg_targets_last(,%eax,4)
.Lneg_case0:
    movl $100, %eax
    ret
.Lneg_case1:
    movl $101, %eax
    ret
.Lneg_case2:
    movl $102, %eax
    ret
.Lneg_case3:
    movl $103, %eax
    ret
.Lneg_case4:
    movl $104, %eax
    ret
.Lneg_case5:
    movl $105, %eax
    ret
.Lneg_case6:
    movl $106, %eax
    ret
.Lneg_case7:
    movl $107, %eax
    ret
    .p2align 2
.Lneg_targets_start:
    .long .Lneg_case7, .Lneg_case6, .Lneg_case5, .Lneg_case4
    .long .Lneg_case3, .Lneg_case2, .Lneg_case1
.Lneg_targets_last:
    .long .Lneg_case0

// and eax,3; jmp [eax*4+table], with the table in .data.
mask_test:
    movl 4(%esp), %eax
    andl $3, %eax
    jmp *.Lmask_targets(,%eax,4)
.Lmask_case0:
    movl $200, %eax
    ret
.Lmask_case1:
    movl $201, %eax
    ret
.Lmask_case2:
    movl $202, %eax
    ret
.Lmask_case3:
    movl $203, %eax
    ret

    .section .data,"w"
    .p2align 2
.Lmask_targets:
    .long .Lmask_case0, .Lmask_case1, .Lmask_case2, .Lmask_case3
