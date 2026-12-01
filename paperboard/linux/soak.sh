#!/bin/sh
# soak.sh [minutes] [log] - mixed load on the MMU page pool, with fail-fast checks.
# Batches rotate: parallel churn, trim/mremap/fork, Doom start/stop, checksums under memory pressure.
# After each batch: memory, buddy blocks and pool counters are logged, and the pool's program
# allocations and used slots must be back at the idle baseline (taken at start). Any poolstress FAIL
# or a count above baseline stops the soak at once with dmesg and the pool status. The log (default
# /tmp/soak.log; /tmp is RAM) is capped at 500 lines. Don't run poolstress inject before or during a
# soak: it leaks a slot on purpose.
min=${1:-60}; log=${2:-/tmp/soak.log}
P=/dev/pagepool
allocs() { sed -n 2p $P | sed 's/^program memory: \([0-9]*\) allocations.*/\1/'; }
slots() { sed -n 1p $P | sed 's/.*used slots \([0-9]*\);.*/\1/'; }
sample() {
	echo "== batch $i $(date +%T) up $(cut -d. -f1 /proc/uptime)s $(grep MemAvailable /proc/meminfo | tr -s ' ')"
	cat /proc/buddyinfo
	sed -n 1,2p $P
}
cap() { tail -n 500 "$log" > "$log.t" && mv "$log.t" "$log"; }   # /tmp is RAM
die() {
	{ echo "FAIL-FAST batch $i: $1"; sample; dmesg | tail -40; cat $P; } >> "$log"
	echo "soak: FAIL - $1 (see $log)"; exit 1
}
end=$(( $(date +%s) + min * 60 ))
base_a=$(allocs); base_s=$(slots)
echo "soak: $min min from $(date +%T); baseline $base_a allocations, $base_s slots" | tee "$log"
i=0
while [ "$(date +%s)" -lt "$end" ]; do
	i=$((i + 1))
	case $((i % 4)) in
	1) out=$(poolstress parallel 4 150 2>&1) ;;
	2) out=$( (poolstress trim; poolstress mremap; poolstress fork 5) 2>&1) ;;
	3) doom </dev/null >/tmp/soak.doom 2>&1 & p=$!; sleep 20; kill $p; sleep 5
	   out="doom: $(grep -c frames /tmp/soak.doom) exit-stat lines" ;;
	0) out=$(poolstress checksums 2>&1) ;;
	esac
	echo "$out" >> "$log"
	sample >> "$log"
	case "$out" in *FAIL*) die "test failure" ;; esac
	a=$(allocs); s=$(slots)
	if [ "$a" -gt "$base_a" ] || [ "$s" -gt "$base_s" ]; then
		sleep 3; a=$(allocs); s=$(slots)   # let exiting processes finish
		[ "$a" -gt "$base_a" ] && die "$a program allocations at idle (baseline $base_a)"
		[ "$s" -gt "$base_s" ] && die "$s slots used at idle (baseline $base_s)"
	fi
	cap
	echo "soak: batch $i ok ($(date +%T))"
done
echo "soak: PASS - $i batches in $min min" | tee -a "$log"
