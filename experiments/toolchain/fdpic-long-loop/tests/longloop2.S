# longloop2.S - like longloop.S, but the loop body has a call assembled with --longcalls
# (l32r + callx0), which the linker relaxes back to a direct call0: the body shrinks.
        .text
        .align  4
        .global count_long
        .type   count_long, @function
count_long:
        mov     a5, a0
        movi    a3, 0
        loop    a2, .Lend
        addi    a3, a3, 1
        call0   near_fn
        .rept   150
        _addi   a4, a4, 0
        .endr
.Lend:
        mov     a2, a3
        mov     a0, a5
        ret
        .size   count_long, .-count_long
        .align  4
        .type   near_fn, @function
near_fn:
        ret
        .size   near_fn, .-near_fn
