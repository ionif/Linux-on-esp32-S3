# longloop.S - one zero-overhead loop whose body (300 bytes) is too far for `loop`'s 8-bit offset.
        .text
        .align  4
        .global count_long
        .type   count_long, @function
count_long:                     # a2 = iterations; returns how many times the body ran
        movi    a3, 0
        loop    a2, .Lend
        addi    a3, a3, 1
        .rept   150
        _addi   a4, a4, 0               # 3 bytes, not narrowed: body ~450 bytes
        .endr
.Lend:
        mov     a2, a3
        ret
        .size   count_long, .-count_long
