/* The guest's memory and machine state in one block: the translated code (xlate.c) reaches the RAM from r10 (its start)
   and r11 (its end, where the machine state begins). */
    .arm
    .section .bss.xlate_mem, "aw", %nobits
    .balign 4096
    .global psx_ram, cpu, gte, psx_scratch
psx_ram:
    .space 0x200000
cpu:
    .space 0x140
gte:
    .space 0x100
    .space 0x1C0
psx_scratch:
    .space 0x400
    .text
    .balign 4
    .global xl_enter
    .type xl_enter, %function
/* void xl_enter(const uint32_t *code): C calls translated code */
xl_enter:
    push {r3-r11, lr}
    ldr r10, =psx_ram
    ldr r11, =cpu
    blx r0
    pop {r3-r11, pc}
    .ltorg
#ifndef __linux__
    .balign 32
    .global CodeSled
    .type CodeSled, %function
CodeSled:
    .rept 16383
    nop
    .endr
    bx lr
#endif
    .section .note.GNU-stack, "", %progbits
