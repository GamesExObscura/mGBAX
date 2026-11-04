.syntax unified
.arm
.section .start,"ax"
.global _start
_start:
    b reset
    .org 0xB2
    .byte 0x96
    .org 0xC0
reset:
    ldr sp, =0x03007F00
    bl rfu_main
1:  b 1b
