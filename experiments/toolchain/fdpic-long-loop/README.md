# Xtensa FDPIC: relaxed long `loop`s

**In use (since 2026-12-02): GCC + gas error**, not the gas expansion described below. GCC keeps loop
bodies estimated over 224 bytes as ordinary branch loops under FDPIC
(`../ctng-patches/gcc/0001-gcc-xtensa-fdpic-loop-length.patch`), and gas refuses a too-long loop in
FDPIC code instead of emitting the absolute loop end
(`../ctng-patches/binutils/0001-gas-xtensa-fdpic-no-absolute-loop-end.patch`). Correct, 1-3% faster
on mbedTLS bignum and a much smaller change: see `alternatives/README.md`. The gas expansion below
works too (tested on the board) and is kept on the `gas-loop-expansion` branch; its advantage is that
long loops in hand-written assembly work instead of failing to assemble.

**Bug.** When a zero-overhead `loop` body is longer than the instruction's 8-bit end offset, gas
relaxes it into `loop; rsr.lend; wsr.lbeg; l32r <literal>; wsr.lend; ...` where the literal is the
*absolute* address of the loop end. FDPIC code is never relocated in place (text is shared or runs
from flash), so LEND keeps the link-time address: the body runs once whatever the count. In
mbedTLS this made 2048-bit bignum code hang (every HTTPS handshake) and 1024-bit results wrong.
Draft report: `../../../../xtensa-fdpic-long-loop-bug.md` (outside the repo, not sent).

**Fix** (`gas-xtensa-fdpic-long-loop.patch`, against jcmvbkbc/binutils-gdb-xtensa 6109869):
FDPIC + call0 gets its own loop/loopgtz/loopnez widening rules. The short `loop` sets LEND
PC-relatively; the real end is LEND + a same-section distance, loaded from a literal
`LABELDIFF(%label)` = `%label - LABEL` that gas emits as R_XTENSA_PDIFF32 (the linker keeps it right
when relaxation shrinks the body). A second register is borrowed through the stack (safe below SP
in the call0 ABI). Windowed + FDPIC gets an error instead of wrong code; non-FDPIC is unchanged.
Also: MAX_ISTACK 12 -> 20 (the expansion has up to 17 entries) and RELAXED_LOOP_INSN_BYTES 39 for the
new expansion (loop-body alignment).

**Tests** (`tests/`, run on the PaperS3, ESP32-S3, Linux 6.11 NOMMU):

| Test | Old gas | Fixed gas |
|---|---|---|
| longloop (exe), count 1..5 | runs once every time | 1..5 |
| longloop (shared library) | runs once | 1..5 |
| longloop2: body shrunk by ld relaxation (--longcalls call0) | - | 1..5; literal 455 = new body |
| longloop3: loopnez / loopgtz, n = -1, 0, 1, 2, 5 | - | correct (zero/negative skip) |
| mbedTLS bignum.c -O2 -fbranch-count-reg, exp_mod/mod 1024..4096 | 1024 wrong checksum, 2048+ hang | same checksums as a no-loop build |
| --abi-windowed (FDPIC) | silent wrong code | error: loop target out of range |
| --no-fdpic | old rule | old rule (unchanged) |

Not tested: code executed in place from flash (XIP) - the new sequence is position independent by
construction (LEND from the PC-relative `loop`, plus a distance), which the RAM-loaded tests above
already exercise at addresses unlike the link-time ones.

Build used for testing: the patched source in the crosstool-NG tree, `make -C build-binutils-host-*/gas
as-new` (with crosstool's `buildtools/bin` on PATH), then `gcc -B<dir with as>`.
