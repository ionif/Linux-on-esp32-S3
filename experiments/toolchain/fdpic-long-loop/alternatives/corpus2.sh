#!/bin/sh
base=/work/refs/esp32-linux-build/build
export XTENSA_GNU_CONFIG=$base/xtensa-dynconfig/esp32s3.so
b=$base/build-buildroot-esp32s3_devkit_c1_16m/build
CC=$base/build-buildroot-esp32s3_devkit_c1_16m/host/bin/xtensa-esp32s3-linux-uclibcfdpic-gcc
OD=$base/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic-objdump
V=/work/variants
# package dir | include flags | source globs
pk() { cat <<L
mbedtls-2.28.8|-Iinclude -Ilibrary|library/*.c
libcurl-8.9.1|-Iinclude -Ilib -DHAVE_CONFIG_H -DBUILDING_LIBCURL|lib/*.c lib/vtls/*.c lib/vauth/*.c
lua-5.4.7|-Isrc -DLUA_USE_LINUX|src/*.c
nano-8.1|-I. -Isrc -Ilib -DHAVE_CONFIG_H|src/*.c
dropbear-2024.85|-I. -Isrc -Ilibtomcrypt/src/headers -Ilibtommath -DHAVE_CONFIG_H|src/*.c libtomcrypt/src/*/*.c libtomcrypt/src/*/*/*.c libtommath/*.c
busybox-1.36.1|-Iinclude -include include/autoconf.h -D_GNU_SOURCE -DBB_VER=\"1.36.1\" -DKBUILD_STR(s)=#s -DKBUILD_BASENAME=KBUILD_STR(x) -DKBUILD_MODNAME=KBUILD_STR(x)|libbb/*.c coreutils/*.c archival/*.c archival/libarchive/*.c editors/*.c networking/*.c shell/*.c util-linux/*.c
iptables-1.8.10|-I. -Iinclude -DHAVE_CONFIG_H|libxtables/*.c iptables/*.c
wpa_supplicant-2.11|-Isrc -Isrc/utils -DCONFIG_CRYPTO_INTERNAL|src/crypto/*.c src/utils/*.c src/common/*.c
L
}
printf '%-4s %-20s %6s %6s | %-28s | %-28s\n' opt package files built "ours: loops relaxed longest" "limit+err: loops relaxed longest"
for opt in -O2 -O3 -Os; do
pk | while IFS='|' read p inc globs; do
  cd $b/$p || continue
  for c in ours both; do
    fl="-fbranch-count-reg"; [ $c = both ] && fl="$fl -B$V/gcc-limit/ -B$V/aserr/"
    d=/tmp/c2/$c$opt/$p; mkdir -p $d; n=0; ok=0
    for f in $globs; do [ -f "$f" ] || continue; n=$((n+1))
      o=$d/$(echo $f | tr / _).o
      if eval $CC $opt $fl -w $inc -c $f -o $o 2>$d/err.txt; then ok=$((ok+1)); else
        grep -q "operand 2 of 'loop" $d/err.txt && echo "!! LOOP RANGE ERROR: $p/$f $opt"; fi
    done
    r=$(for o in $d/*.o; do [ -f $o ] && $OD -d $o; done | python3 /s/longest.py)
    eval "r_$c=\"$r\""
  done
  printf '%-4s %-20s %6d %6d | %-28s | %-28s\n' $opt $p $n $ok "$r_ours" "$r_both"
done
done
