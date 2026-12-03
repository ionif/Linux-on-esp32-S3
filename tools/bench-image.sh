#!/usr/bin/env bash
# Benchmark the image on the board (same measurements as the 2026-12-01 loops on/off comparison):
# cpubench, mbedTLS bignum (mpibench against the image's libmbedcrypto, if /tmp/mpibench-system is
# there), 7 HTTPS handshakes to text.npr.org (TLS - TCP), Doom 30 s with DOOM_PROFILE=1, rootfs free.
# Output: stdout. Needs the shell free (not inside a full-screen program).
cd "$(dirname "$0")/.."
P=tools/.venv/bin/python3
r() { timeout 40 $P -I tools/serial_tool.py run $'\x15'"$1" 2>&1 | grep -vE "^#\s*$" | sed 's/\x1bG.//g'; }
bg() { timeout 30 $P -I tools/serial_tool.py run $'\x15'"$1" >/dev/null 2>&1; }
wait_for() { for _ in $(seq 1 "$2"); do sleep 8; out=$(r "cat $1"); echo "$out" | grep -q "^done" && break; done; echo "$out"; }
echo "== image"; r 'uname -v; df / | tail -1'
echo "== cpubench"; r 'cpubench'
echo "== mpibench (image libmbedcrypto)"
bg '(sh -c "for i in 1 2; do /tmp/mpibench-system; done; echo done" > /tmp/mb.out 2>&1 &)'
wait_for /tmp/mb.out 12
echo "== HTTPS handshakes"
bg $'(sh -c \'for i in 1 2 3 4 5 6 7; do curl -s -o /dev/null --cacert /usr/share/browse/roots.pem -w "tcp=%{time_connect} tls=%{time_appconnect} total=%{time_total}\\n" https://text.npr.org/; done; echo done\' > /tmp/hs.out 2>&1 &)'
wait_for /tmp/hs.out 12 | python3 -c "
import sys,re
v=[float(re.search(r'tls=([\d.]+)',l).group(1))-float(re.search(r'tcp=([\d.]+)',l).group(1)) for l in sys.stdin if 'tls=' in l]
print('handshake (tls-tcp) s:', ' '.join('%.2f'%x for x in v), ' median %.2f'%sorted(v)[len(v)//2] if v else 'none')"
echo "== Doom 30 s"
bg $'rm -f /tmp/doom.stats; (sh -c \'(sleep 30; printf "\\003") | DOOM_PROFILE=1 doom > /tmp/d.out 2>&1\' &)'
sleep 45; r 'cat /tmp/doom.stats' | head -14
