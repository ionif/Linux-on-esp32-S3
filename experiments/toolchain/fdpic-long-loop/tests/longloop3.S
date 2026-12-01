# longloop3.S - loopnez / loopgtz with bodies too long for the instruction (relaxed).
        .text
        .macro  longfn name, insn
        .align  4
        .global \name
        .type   \name, @function
\name:
        movi    a3, 0
        \insn   a2, 1f
        addi    a3, a3, 1
        .rept   150
        _addi   a4, a4, 0
        .endr
1:      mov     a2, a3
        ret
        .size   \name, .-\name
        .endm
        longfn  count_nez, loopnez
        longfn  count_gtz, loopgtz
