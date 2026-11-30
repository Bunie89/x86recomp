// 32-bit guest fixture: the entry point is in a second executable section
// (like the game's .rkstr stub), then an indirect jump enters .text. The
// linker places .rkstub at 0x401000 and .text at 0x402000.

    .section .rkstub,"xr"
    .globl _entry
_entry:
    movl $_guest_exit, %eax
    jmp *%eax

    .section .text,"xr"
    .globl _guest_exit
_guest_exit:
    pushl $42
    call _ExitThread@4
    hlt
