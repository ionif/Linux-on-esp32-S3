# Alternatives to the gas expansion (2026-12-02)

Two other ways to stop FDPIC code from getting a relaxed (absolute-address) long loop, compared with
our gas fix (`../gas-xtensa-fdpic-long-loop.patch`) on the board.

- **GCC length limit** (`gcc-xtensa-fdpic-loop-length.patch`): `hwloop_optimize` (xtensa.cc) refuses a
  hardware loop under `-mfdpic` when the body's estimated size exceeds 224 bytes (the `loop`
  instruction reaches 256). Estimate: at least 3 bytes per instruction, 6 per jump (an out-of-range
  branch becomes branch + jump). The loop stays an ordinary `addi`/`bnez` loop.
- **gas error only** (`gas-error-only.py`, applied to the patched source): our patch without the six
  new FDPIC widening rules. The old rules stay disabled under FDPIC, so a long loop is an error
  ("operand 2 of 'loop' has out of range value") instead of silently wrong code.

## Build (libmbedcrypto, 96 files, -O2 -fbranch-count-reg)

| Variant | files failing | loops | relaxed | .text |
|---|---|---|---|---|
| gas fix (current) | 0 | 270 | 2 (correct) | 339,010 |
| no hardware loops | 0 | 0 | 0 | 338,672 |
| GCC limit | 0 | 267 | 0 | 338,938 |
| gas error only | 2 | - | - | - |
| GCC limit + gas error | 0 | 267 | 0 | 338,938 |

## Board (`mpibench.c`: mbedTLS exp_mod, bignum.c compiled in; two runs each, averaged)

| Variant | 1024 private | 2048 public | 2048 private | 4096 public |
|---|---|---|---|---|
| gas fix | 183.6 ms | 12.18 ms | 1243.8 ms | 45.36 ms |
| no hardware loops | 181.8 ms | 12.55 ms | 1247.2 ms | 47.18 ms |
| GCC limit | 177.9 ms | 12.05 ms | 1230.8 ms | 45.55 ms |
| image's libmbedcrypto (gas fix, Buildroot flags) | 182.9 ms | 12.31 ms | 1238.3 ms | 45.78 ms |

Same checksums for every result in every variant.

## Wider corpus (`corpus2.sh`): loops / relaxed / longest kept body (bytes)

| opt | package | gas fix | GCC limit + gas error |
|---|---|---|---|
| -O2 | mbedtls | 270 / 2 / 227 | 267 / 0 / 150 |
| -O2 | libcurl | 116 / **1** / 109 | 115 / 0 / 109 |
| -O2 | lua, nano, dropbear | 189 / 0 | same |
| -O3 | mbedtls | 228 / 4 | 223 / 0 / 135 |
| -O3 | dropbear | 99 / **2** | 97 / 0 / 140 |
| -Os | mbedtls | 216 / 2 | 214 / 0 / 166 |
| -Os | libcurl, lua, nano, dropbear | 156 / 0 | same |

No assembler range errors anywhere with the GCC limit: its estimate never let an over-long loop
through; the longest loop it kept is 166 bytes. It dropped 1 loop more than needed in mbedTLS
(-O2, -O3) — the price of the margin. Note libcurl (-O2) and dropbear (-O3) also get relaxed loops:
the bug is not only mbedTLS. (busybox, iptables, wpa_supplicant didn't run: script quoting.)

## Whole images, same benchmark (tools/bench-image.sh), 2026-12-02

| | gas expansion (a6490c1) | GCC limit + gas error (83eae08) |
|---|---|---|
| HTTPS handshake median (7, text.npr.org) | 0.55 s | 0.55 s |
| Doom conversion in game / same frame x20 | 60.0 / 57.4 ms | 60.4 / 57.2 ms |
| bignum 1024 / 2048 private (image's libmbedcrypto) | 182.9 / 1239 ms | 177.3 / 1230 ms |
| userland relaxed loops | 1 (expanded, correct) | 0 |
| rootfs | 7774208 B | 7774208 B |
