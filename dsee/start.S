// minimal bionic entry: hand the raw stack to __libc_init, like Android's crtbegin
    .text
    .globl _start
    .type _start, %function
_start:
    mov x0, sp
    adrp x1, structors
    add x1, x1, :lo12:structors
    mov x3, x1
    mov x1, #0
    adrp x2, main
    add x2, x2, :lo12:main
    b __libc_init
    .data
    .balign 8
structors: .quad 0, 0, 0, 0, 0, 0
