#!/usr/bin/env bash
programs_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
experiment_dir=$(cd "$programs_dir/.." && pwd)
repo_dir=$(cd "$experiment_dir/../.." && pwd)
build_dir=$(cd "$repo_dir/../refs/esp32-linux-build/build" && pwd)
programs_out="$experiment_dir/out/programs"
prefix="$build_dir/crosstool-NG/builds/xtensa-esp32s3-linux-uclibcfdpic/bin/xtensa-esp32s3-linux-uclibcfdpic"
export XTENSA_GNU_CONFIG="$build_dir/xtensa-dynconfig/esp32s3.so"
export CC="$prefix-gcc" CXX="$prefix-g++" AR="$prefix-ar" RANLIB="$prefix-ranlib"
export CFLAGS='-Os -mfdpic -mauto-litpools -fPIC -ffunction-sections -fdata-sections'
export CXXFLAGS="$CFLAGS"
export LDFLAGS="-Wl,--gc-sections,-z,stack-size=65536 -L$experiment_dir/out"
export LIBS='-l:libfork.so.0'
host_dir="$build_dir/build-buildroot-esp32s3_devkit_c1_16m/host"
source "$programs_dir/partitions.sh"   # part_offset / part_size from the partition table

# ram_rodata_script OUT - write a linker script (use with -Wl,-T,OUT) that puts constant data (.rodata)
# beside .data instead of beside .text. For programs run from the microSD card or /home: their text is
# copied to PSRAM and runs at the instruction-bus alias, where byte and halfword reads trap and are
# emulated (very slow). Safe with FDPIC: code finds .rodata through the GOT, and jump tables are in .text.
# Not for programs in the rootfs image, whose constants stay in flash and cost no memory.
ram_rodata_script() {
    # (--verbose without input files prints the default script, then fails: awk checks the result)
    { "$CC" -mfdpic -Wl,--verbose 2>/dev/null || true; } | sed -n '/^======/,/^======/p' | grep -v '^=====' | awk '
        /^  \.rodata  *: / { rodata = $0; next }
        /^  \.data  *:/ && rodata { print rodata; moved = 1 }
        { print }
        END { exit !moved }' > "$1"
}

apply_program_patch() {
    local source_dir=$1 patch_name=$2
    if ! patch -d "$source_dir" -p1 -R --force --dry-run < "$programs_dir/$patch_name" >/dev/null 2>&1; then
        patch -d "$source_dir" -p1 --forward --dry-run --batch < "$programs_dir/$patch_name"
        patch -d "$source_dir" -p1 --forward --batch < "$programs_dir/$patch_name"
    fi
}
