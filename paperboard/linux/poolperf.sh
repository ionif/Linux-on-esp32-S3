#!/bin/sh
# poolperf.sh - does the MMU page pool make anything slower? The same tests with the pool on and
# off on the same kernel (driver thresholds: off = nothing qualifies), then defaults restored.
# Memory speed (cpubench's 64 KB / 256 KB buffers come from the pool when it is on), mmap latency
# and program start time (poolstress perf), Doom frame rate (25 s of the demo).
P=/sys/module/esp32_pagepool/parameters
run() {
	echo "=== pool $1"
	cpubench | grep -E "load 64K|miss 64K|load 256K|miss 256K"
	poolstress perf | grep -E "^perf|^exec"
	doom </dev/null >/tmp/poolperf.doom 2>&1 & p=$!; sleep 25; kill $p; sleep 4
	grep -E "frames converted" /tmp/poolperf.doom
}
echo 65536 > $P/pool_min; echo 16384 > $P/fallback_min; run on
echo 4294967295 > $P/pool_min; echo 4294967295 > $P/fallback_min; run off
echo 65536 > $P/pool_min; echo 16384 > $P/fallback_min
echo "=== defaults restored (pool_min 65536, fallback_min 16384)"
