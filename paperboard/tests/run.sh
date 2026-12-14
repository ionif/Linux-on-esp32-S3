#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=(-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined)
clang "${flags[@]}" -I common tests/test_terminal.c common/terminal.c -o "$tmp/terminal"
"$tmp/terminal"
clang "${flags[@]}" -DCONFIG_IDF_TARGET_ESP32S3=1 -I tests/stubs -I epdiy/src \
    tests/test_queue.c epdiy/src/output_common/line_queue.c -o "$tmp/queue"
"$tmp/queue"
clang -std=c11 -Wall -Wextra -Werror -Wno-deprecated-declarations -fsyntax-only linux/epd-shell.c
clang -std=c11 -Wall -Wextra -Werror -fsyntax-only linux/gfxdemo.c
clang -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -fsyntax-only linux/greytest.c
clang "${flags[@]}" -I linux tests/test_grey.c -o "$tmp/grey"
"$tmp/grey"
clang -std=c11 -Wall -Wextra -Werror -fsyntax-only linux/cpubench.c
clang "${flags[@]}" -I sand tests/test_sand.c sand/sim.c -o "$tmp/sand" -lm
"$tmp/sand"
clang -std=gnu11 -Wall -Wextra -Werror -fsyntax-only sand/sand.c
clang -std=gnu11 -Wall -Wextra -Werror -fsyntax-only linux/pooltest.c

python3 tests/test_login_mirror.py
