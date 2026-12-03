// 32-bit guest fixture for instructions the lifter used to leave
// unimplemented: AAS, LES and LDS. The far-pointer selectors are ignored
// in the flat model, as segment-register writes are.

    .section .text,"xr"
    .globl _entry
_entry:
    movl $0x0000000A, %eax
    aas
    cmpl $0x0000FF04, %eax
    jne .Lfail

    lesl .Lptr1, %eax
    cmpl $0x12345678, %eax
    jne .Lfail

    ldsl .Lptr2, %eax
    cmpl $0x87654321, %eax
    jne .Lfail

    pushl $42
    call _ExitThread@4
    hlt

.Lfail:
    pushl $1
    call _ExitThread@4
    hlt

    .p2align 2
.Lptr1:
    .long 0x12345678
    .word 0x0023
.Lptr2:
    .long 0x87654321
    .word 0x0023
