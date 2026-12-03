// 32-bit guest fixture for weak pointer targets. The entry takes the
// address of `weak_data_target`, whose bytes decode as `insb`; discovery
// marks it weak, and the lifter must drop it instead of emitting a fatal
// Unimplemented site. The target is never called.
//
// entry() exits 42.

    .section .text,"xr"
    .globl _entry
_entry:
    movl $weak_data_target, %eax
    testl %eax, %eax
    jz .Lfail
    pushl $42
    call _ExitThread@4
    hlt

.Lfail:
    pushl $1
    call _ExitThread@4
    hlt

    .p2align 2
weak_data_target:
# insb; add [eax], al; ...
    .byte 0x6c, 0x00, 0x00, 0x00
