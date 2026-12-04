#!/usr/bin/env bash
# Partition offsets and sizes (bytes) from the one partition table, for size checks in build scripts:
#   source partitions.sh; part_offset rootfs; part_size linux
# No other side effects, so scripts that don't use env.sh can source it too.
partition_table="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)/new-files/esp-hosted/network_adapter/partition_table.esp32s3.16m8r"
part_field() {
    local v
    v=$(awk -F',' -v n="$1" -v f="$2" '{gsub(/[ \t]/,"")} $1==n{print $f}' "$partition_table")
    test -n "$v" || { echo "partitions.sh: no partition '$1' in $partition_table" >&2; return 1; }
    echo $((v))
}
part_offset() { part_field "$1" 4; }
part_size() { part_field "$1" 5; }
