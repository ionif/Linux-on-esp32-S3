#!/usr/bin/env bash
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
work=$(cd "$repo/.." && pwd)
test "$work" = /work
set -a
source "$repo/build/sources.lock"
set +a
export JOBS=${JOBS:-8}
export KBUILD_BUILD_USER=builder KBUILD_BUILD_HOST=esp32-repro
export KBUILD_BUILD_TIMESTAMP='Sat Sep 5 00:00:00 UTC 2026' KBUILD_BUILD_VERSION=1
export SOURCE_DATE_EPOCH=1788566400
export GIT_AUTHOR_DATE='2026-09-05T00:00:00+00:00' GIT_COMMITTER_DATE='2026-09-05T00:00:00+00:00'
mkdir -p "$work/refs" "$work/logs" "$work/stages" "$work/artifacts"
driver="$work/refs/esp32-linux-build"
base="$driver/build"
br="$base/build-buildroot-esp32s3_devkit_c1_16m"
exp="$repo/experiments/mmu-poc"

clone_locked() {
    local url=$1 revision=$2 target=$3
    if [[ ! -e "$target" ]]; then
        mkdir -p "$target"
        git -C "$target" init -q
        git -C "$target" remote add origin "$url"
    fi
    test "$(git -C "$target" remote get-url origin)" = "$url"
    if ! git -C "$target" rev-parse --verify HEAD >/dev/null 2>&1; then
        git -C "$target" fetch --depth 1 origin "$revision"
        git -C "$target" checkout --detach FETCH_HEAD
    fi
    if [[ "$target" = "$base/esp-hosted" ]] &&
       git -C "$target" merge-base --is-ancestor "$revision" HEAD &&
       [[ "$(git -C "$target" log -1 --format=%s)" = *"local-only, never push"* ]]; then
        echo "RESUME: using locally committed firmware patches on pinned esp-hosted"
    else
        test "$(git -C "$target" rev-parse HEAD)" = "$revision"
    fi
}

stage() {
    local name=$1
    shift
    if [[ -f "$work/stages/$name.done" ]]; then
        echo "RESUME: $name already completed in this build directory"
        return
    fi
    echo "START: $name $(date -u +%FT%TZ)"
    (set -euo pipefail; "$@") 2>&1 | tee "$work/logs/$name.log"
    date -u +%FT%TZ > "$work/stages/$name.done"
    echo "PASS: $name"
}

toolchain() {
    clone_locked https://github.com/jcmvbkbc/esp32-linux-build "$BUILD_DRIVER_REV" "$driver"
    mkdir -p "$base"
    clone_locked https://github.com/jcmvbkbc/xtensa-dynconfig "$DYNCONFIG_REV" "$base/xtensa-dynconfig"
    clone_locked https://github.com/jcmvbkbc/config-esp32s3 "$ESP32_CONFIG_REV" "$base/esp32s3"
    make -C "$base/xtensa-dynconfig" ORIG=1 CONF_DIR="$base" esp32s3.so
    clone_locked https://github.com/jcmvbkbc/crosstool-NG "$CTNG_REV" "$base/crosstool-NG"
    cd "$base/crosstool-NG"
    ./bootstrap
    ./configure --enable-local
    make -j"$JOBS"
    ./ct-ng xtensa-esp32s3-linux-uclibcfdpic
    python3 "$repo/build/pin-toolchain.py" .config
    # PaperS3: hardware loops stay on. A loop body too long for the LOOP instruction was relaxed into
    # code loading an absolute loop end that nothing relocates in FDPIC (the body ran once; see
    # experiments/toolchain/fdpic-long-loop). GCC now keeps such loops as ordinary branches under FDPIC,
    # and gas refuses them there instead of producing wrong code (alternatives/README.md compares this
    # with our gas expansion, kept on the gas-loop-expansion branch).
    sed -i -e 's/^CT_PATCH_ORDER=.*/CT_PATCH_ORDER="bundled,local"/' .config
    grep -q '^CT_LOCAL_PATCH_DIR=' .config && sed -i "s|^CT_LOCAL_PATCH_DIR=.*|CT_LOCAL_PATCH_DIR=\"$repo/experiments/toolchain/ctng-patches\"|" .config \
        || echo "CT_LOCAL_PATCH_DIR=\"$repo/experiments/toolchain/ctng-patches\"" >> .config
    grep -qx 'CT_PATCH_ORDER="bundled,local"' .config
    CT_PREFIX="$PWD/builds" ./ct-ng build
    test -x builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc
    # Both patches must be in place; crosstool-NG deletes its extracted sources, so test the tools.
    # gas: a too-long loop in FDPIC code is an error.
    local t=builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic
    printf '\t.text\n\tloop a2, 1f\n\t.rept 150\n\t_addi a4, a4, 0\n\t.endr\n1:\tret\n' > /tmp/longloop-check.S
    if XTENSA_GNU_CONFIG="$base/xtensa-dynconfig/esp32s3.so" $t-as /tmp/longloop-check.S -o /tmp/longloop-check.o 2>/dev/null; then
        echo "gas accepted a too-long FDPIC loop: binutils patch missing" >&2; return 1
    fi
    # GCC: a long loop body (stock GCC makes one relaxed hardware loop of it) gets no hardware loop.
    XTENSA_GNU_CONFIG="$base/xtensa-dynconfig/esp32s3.so" $t-gcc -O2 -fbranch-count-reg \
        -c "$repo/experiments/toolchain/fdpic-long-loop/tests/longloop-check.c" -o /tmp/longloop-check.o
    test "$(XTENSA_GNU_CONFIG="$base/xtensa-dynconfig/esp32s3.so" $t-objdump -d /tmp/longloop-check.o | grep -cE '\sloop(gtz|nez)?\s')" = 0
}

rootfs_base() {
    clone_locked https://github.com/jcmvbkbc/buildroot "$BUILDROOT_REV" "$base/buildroot"
    install -m 755 "$repo/new-files/toplevel/apply-local-changes.sh" "$driver/apply-local-changes.sh"
    if [[ ! -L "$driver/local-changes" ]]; then ln -s "$repo" "$driver/local-changes"; fi
    test "$(readlink "$driver/local-changes")" = "$repo"
    cd "$driver"
    ./apply-local-changes.sh buildroot
    make -C "$base/buildroot" O="$br" esp32s3_devkit_c1_16m_defconfig
    "$base/buildroot/utils/config" --file "$br/.config" --set-str TOOLCHAIN_EXTERNAL_PATH "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic"
    "$base/buildroot/utils/config" --file "$br/.config" --set-str TOOLCHAIN_EXTERNAL_CUSTOM_PREFIX '$(ARCH)-esp32s3-linux-uclibcfdpic'
    "$base/buildroot/utils/config" --file "$br/.config" --undefine PRIMARY_SITE --set-str PRIMARY_SITE 'https://sources.buildroot.net'
    grep -qx 'BR2_PRIMARY_SITE="https://sources.buildroot.net"' "$br/.config"
    "$base/buildroot/utils/config" --file "$br/.config" --set-str WGET 'wget -nd -t 3 --timeout=20'
    test "$(git ls-remote https://github.com/jcmvbkbc/linux-xtensa.git "refs/tags/$LINUX_KERNEL_TAG^{}" | cut -f1)" = "$LINUX_KERNEL_REV"
    make -C "$base/buildroot" O="$br" BR2_JLEVEL="$JOBS"
    test -s "$br/images/rootfs.cramfs"
}

firmware() {
    clone_locked https://github.com/jcmvbkbc/esp-hosted "$ESP_HOSTED_REV" "$base/esp-hosted"
    cd "$driver"
    ./apply-local-changes.sh esp-hosted
    cd "$base/esp-hosted/esp_hosted_ng/esp/esp_driver"
    git submodule update --init --depth 1
    test "$(git -C esp-idf rev-parse HEAD)" = "$ESP_IDF_REV"
    cmake .
    cd esp-idf
    for attempt in 1 2 3 4 5 6; do
        if [ "$attempt" -ge 3 ]; then
            export IDF_GITHUB_ASSETS=dl.espressif.com/github_assets
        fi
        python3 tools/idf_tools.py --non-interactive install && break
        if [ "$attempt" -ge 6 ]; then
            echo "esp-idf tools did not install after $attempt attempts" >&2
            exit 1
        fi
        sleep $((attempt * 15))
    done
    set +u
    source export.sh
    set -u
    cd ../network_adapter
    if ! grep -qx 'CONFIG_IDF_TARGET="esp32s3"' sdkconfig 2>/dev/null; then
        idf.py set-target esp32s3
    fi
    cp sdkconfig.defaults.esp32s3.16m8r sdkconfig
    idf.py build
    cd "$repo"
    bash make-images.sh "$driver"
    mkdir -p "$work/base-images"
    cp -a images/. "$work/base-images/"
}

userspace() {
    mkdir -p "$exp/out/programs" "$exp/out/real-bins"
    clone_locked https://github.com/micropython/micropython "$MICROPYTHON_REV" "$exp/out/micropython-src"
    git -C "$exp/out/micropython-src" submodule update --init --depth 1 lib/berkeley-db-1.xx lib/libffi lib/mbedtls
    bash "$exp/make-test-images.sh" "$base"
    bash "$exp/fork/build-kernel-reclaim.sh"
    bash "$exp/fork/make-image.sh"
    bash "$exp/fork/real/fetch.sh"
    bash "$exp/fork/real/build.sh" all
    OPT_VARIANT=lto bash "$exp/fork/real/build.sh" make
    bash "$exp/programs/build-atfork-test.sh"
    bash "$exp/programs/build-micropython.sh"
    bash "$exp/programs/fetch-shell-tools.sh"
    bash "$exp/programs/build-bash.sh"
    bash "$exp/programs/build-socat.sh"
    bash "$exp/programs/build-netcat.sh"
    curl -fL --retry 2 "https://codeload.github.com/crigler/dtach/tar.gz/$DTACH_REV" -o "$exp/out/programs/dtach-b027c27.tar.gz"
    bash "$exp/programs/build-dtach.sh"
    bash "$exp/programs/build-process-tools.sh"
    bash "$exp/programs/make-image.sh"
    bash "$exp/programs/compact-image.sh"
    "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -Os -Wall -Wextra "$repo/paperboard/linux/epd-shell.c" -o "$exp/out/programs/epd-shell"
    "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -Os -Wall -Wextra "$repo/paperboard/linux/gfxdemo.c" -o "$exp/out/programs/gfxdemo"
    "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -Os -Wall -Wextra "$repo/paperboard/linux/greytest.c" -o "$exp/out/programs/greytest"
    "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -Os -Wall -Wextra "$repo/paperboard/film/pbfilm.c" -o "$exp/out/programs/pbfilm"
    # sand (paperboard/sand): falling-sand toy, full screen. Built like Doom, for the ESP32-S3 core.
    (source "$exp/programs/env.sh" && "$CC" $CFLAGS -O2 -Wall -Wextra "$repo/paperboard/sand/sim.c" \
        "$repo/paperboard/sand/sand.c" -o "$exp/out/programs/sand" -Wl,--gc-sections,-z,stack-size=32768)
    # blocks (paperboard/blocks): falling-block puzzle; the game is jserv/tetris (MIT), single-threaded.
    (source "$exp/programs/env.sh" && "$CC" $CFLAGS -O2 -Wall -Wextra "$repo/paperboard/blocks/game.c" \
        "$repo/paperboard/blocks/pbblocks.c" -o "$exp/out/programs/blocks" -Wl,--gc-sections,-z,stack-size=32768 \
        && cp "$repo/paperboard/blocks/LICENSE" "$exp/out/programs/blocks-LICENSE")
    # pbgb (paperboard/gb): Game Boy and Game Boy Color emulator on gnuboy (GPL-2.0, vendored from
    # Retro-Go in paperboard/gb/gnuboy), full screen in grey. 24 ROM banks (384 KB) in memory at most.
    (source "$exp/programs/env.sh" && g="$repo/paperboard/gb/gnuboy" && "$CC" $CFLAGS -O2 -Wall -Wextra \
        -DGNB_MAX_BANKS=24 "$repo/paperboard/gb/pbgb.c" "$g/cpu.c" "$g/gnuboy.c" "$g/hw.c" "$g/lcd.c" \
        "$g/sound.c" -o "$exp/out/programs/pbgb" -Wl,--gc-sections,-z,stack-size=32768 \
        && cp "$g/COPYING" "$exp/out/programs/gnuboy-COPYING")
    # games (paperboard/linux/games.c): full-screen menu that starts Doom, sand and Game Boy ROMs.
    (source "$exp/programs/env.sh" && "$CC" $CFLAGS -Os -Wall -Wextra "$repo/paperboard/linux/games.c" \
        -o "$exp/out/programs/games" -Wl,--gc-sections,-z,stack-size=16384)
    "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -O2 -Wall -Wextra "$repo/paperboard/linux/cpubench.c" -o "$exp/out/programs/cpubench"
    # battery: percent, mV and charging from the SAR ADC through /dev/mem (paperboard/common/battery.h)
    "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -Os -Wall -Wextra "$repo/paperboard/linux/battery.c" -o "$exp/out/programs/battery"
    "$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -O2 -Wall -Wextra "$repo/paperboard/linux/pooltest.c" -o "$exp/out/programs/pooltest"
    # browse (paperboard/browser): reader web browser, with its picture decoders (img/README.md) and its
    # start page web.c (run as web, a link to browse, so the two share one copy of the fonts). Buildroot's compiler wrapper (its sysroot has
    # libcurl + mbedTLS); the Xtensa tools need the ESP32-S3 core config to read its libraries.
    XTENSA_GNU_CONFIG="$base/xtensa-dynconfig/esp32s3.so" \
    "$base/build-buildroot-esp32s3_devkit_c1_16m/host/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -Os -Wall -Wextra -Wno-format-truncation -ffunction-sections -fdata-sections "$repo/paperboard/browser/browse.c" \
        "$repo/paperboard/browser/web.c" "$repo/paperboard/browser/img/tjpgd/tjpgd.c" "$repo/paperboard/browser/img/pngle/pngle.c" \
        "$repo/paperboard/browser/img/pngle/miniz.c" "$repo/paperboard/browser/img/gifdec/gifdec.c" \
        -o "$exp/out/programs/browse" -Wl,--gc-sections,-z,stack-size=65536 -lcurl -lm
    # lichess (paperboard/chess): play on lichess.org with the Board API; libcurl as browse.
    XTENSA_GNU_CONFIG="$base/xtensa-dynconfig/esp32s3.so" \
    "$base/build-buildroot-esp32s3_devkit_c1_16m/host/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc" \
        -Os -Wall -Wextra "$repo/paperboard/chess/lichess.c" \
        -o "$exp/out/programs/lichess" -Wl,-z,stack-size=65536 -lcurl
    # poolstress forks: link the NOMMU fork backend (libfork) like the other forking programs.
    (source "$exp/programs/env.sh" && "$CC" $CFLAGS -O2 -Wall -Wextra "$repo/paperboard/linux/poolstress.c" \
        -o "$exp/out/programs/poolstress" $LDFLAGS $LIBS)
    # Doom (doomgeneric, GPL-2.0) for the panel window; pinned in paperboard/doom/build-doom.sh.
    doom_rev=$(sed -n 's/^DOOMGENERIC_REV=//p' "$repo/paperboard/doom/build-doom.sh")
    clone_locked https://github.com/ozkl/doomgeneric "$doom_rev" "$exp/out/doomgeneric-src"
    test "$(git -C "$exp/out/doomgeneric-src" rev-parse HEAD)" = "$doom_rev"
    bash "$repo/paperboard/doom/build-doom.sh" "$exp/out/doomgeneric-src" "$exp/out/programs/doom"
    cp "$exp/out/doomgeneric-src/LICENSE" "$exp/out/programs/doomgeneric-LICENSE"
    # Quake (next-hack's MG24Quake, GPL-3.0; id's engine files GPL-2.0-or-later) with the Doom panel front end; pinned in
    # paperboard/quake/build-quake.sh. Game data is not in the image: the shareware pak, converted,
    # goes on the microSD card.
    quake_rev=$(sed -n 's/^MG24QUAKE_REV=//p' "$repo/paperboard/quake/build-quake.sh")
    clone_locked https://github.com/next-hack/MG24Quake "$quake_rev" "$exp/out/mg24quake-src"
    test "$(git -C "$exp/out/mg24quake-src" rev-parse HEAD)" = "$quake_rev"
    bash "$repo/paperboard/quake/build-quake.sh" "$exp/out/mg24quake-src" "$exp/out/programs/quake"
    cp "$exp/out/mg24quake-src/LICENSE" "$exp/out/programs/mg24quake-LICENSE"
    # Wolfenstein 3D (Wolf4SDL, GPL-2.0 with USE_GPL) with the Doom panel front end; pinned in
    # paperboard/wolf/build-wolf.sh. It is C++: a C++ copy of the cross gcc is built once beside the C
    # one. Not in the image (no flash left): artifacts/sdcard/wolf3d/ goes on the microSD card, with the
    # shareware data (*.WL1); it runs from RAM, and `games` lists it.
    bash "$repo/build/build-cxx-toolchain.sh" "$base/crosstool-NG"
    wolf_rev=$(sed -n 's/^WOLF4SDL_REV=//p' "$repo/paperboard/wolf/build-wolf.sh")
    clone_locked https://github.com/lazd/Wolf4SDL "$wolf_rev" "$exp/out/wolf4sdl-src"
    test "$(git -C "$exp/out/wolf4sdl-src" rev-parse HEAD)" = "$wolf_rev"
    mkdir -p "$work/artifacts/sdcard/wolf3d"
    bash "$repo/paperboard/wolf/build-wolf.sh" "$exp/out/wolf4sdl-src" "$work/artifacts/sdcard/wolf3d/wolf3d"
    cp "$exp/out/wolf4sdl-src/license-gpl.txt" "$work/artifacts/sdcard/wolf3d/LICENSE-wolf4sdl.txt"
    # Heretic (Chocolate Doom 2.1.0's src/heretic, GPL-2.0) on doomgeneric's shared files and the Doom
    # panel front end; pinned in paperboard/heretic/build-heretic.sh. For the microSD card, like
    # Wolfenstein: artifacts/sdcard/heretic/, plus the shareware heretic1.wad.
    choc_rev=$(sed -n 's/^CHOCOLATE_DOOM_REV=//p' "$repo/paperboard/heretic/build-heretic.sh")
    clone_locked https://github.com/chocolate-doom/chocolate-doom "$choc_rev" "$exp/out/chocolate-doom-src"
    test "$(git -C "$exp/out/chocolate-doom-src" rev-parse HEAD)" = "$choc_rev"
    mkdir -p "$work/artifacts/sdcard/heretic"
    bash "$repo/paperboard/heretic/build-heretic.sh" "$exp/out/chocolate-doom-src" "$exp/out/doomgeneric-src" \
        "$work/artifacts/sdcard/heretic/heretic"
    cp "$exp/out/chocolate-doom-src/COPYING" "$work/artifacts/sdcard/heretic/LICENSE-chocolate-doom.txt"
    # Brogue CE (AGPL-3.0) with its own panel front end; pinned in paperboard/brogue/build-brogue.sh.
    # For the microSD card: artifacts/sdcard/brogue/ (no data files; saves and the levels the player has
    # left are written there).
    brogue_rev=$(sed -n 's/^BROGUE_REV=//p' "$repo/paperboard/brogue/build-brogue.sh")
    clone_locked https://github.com/tmewett/BrogueCE "$brogue_rev" "$exp/out/brogue-src"
    test "$(git -C "$exp/out/brogue-src" rev-parse HEAD)" = "$brogue_rev"
    mkdir -p "$work/artifacts/sdcard/brogue"
    bash "$repo/paperboard/brogue/build-brogue.sh" "$exp/out/brogue-src" "$work/artifacts/sdcard/brogue/brogue"
    cp "$exp/out/brogue-src/LICENSE.txt" "$work/artifacts/sdcard/brogue/LICENSE-brogue-ce.txt"
    python3 "$exp/programs/image-profiles.py" build --profile all --output "$work/artifacts/rootfs.cramfs"
    python3 "$exp/programs/test-cron-image.py" "$work/artifacts/rootfs.cramfs"
    python3 "$exp/programs/test-process-tools.py"
    python3 "$exp/programs/test-strip-sections.py"
    python3 "$exp/programs/test-home-init.py"
    python3 "$exp/fork/test-reclaim.py"
}

paperboard_profile() {
    # Repack the existing compiled userspace when the login wrapper changes.
    python3 "$exp/programs/image-profiles.py" build --profile all --replace --output "$work/artifacts/rootfs.cramfs"
}

package() {
    python3 "$repo/build/package-final.py" "$work"
}

export XTENSA_GNU_CONFIG="$base/xtensa-dynconfig/esp32s3.so"
stage toolchain toolchain
stage base-rootfs rootfs_base
stage firmware firmware
stage userspace userspace
stage paperboard-profile paperboard_profile
stage package package
sha256sum "$work/artifacts/linux-esp32s3-native-full.bin"
