#!/usr/bin/env bash
set -euo pipefail
task_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$task_dir/../programs/env.sh"
kernel_dir="$experiment_dir/out/linux-fork"
if patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/quiet-trace.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --force --batch -R -p1 < "$task_dir/quiet-trace.patch"
fi
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/reclaim.patch" >/dev/null 2>&1; then
    bash "$task_dir/build-kernel.sh"
    bash "$task_dir/real/build-kernel-slice.sh"
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/reclaim.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/reclaim.patch"
fi
patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/quiet-trace.patch"
patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/quiet-trace.patch"
# pagepool-nommu-ibus.patch sits on pagepool-nommu-exec.patch, which edits lines inside
# pagepool-nommu.patch's hunk: take both off first (if a previous build applied them) so the checks
# below see the tree they expect; they are applied again last.
if patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/pagepool-nommu-ibus.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --force --batch -R -p1 < "$task_dir/pagepool-nommu-ibus.patch"
fi
if patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/pagepool-nommu-exec.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --force --batch -R -p1 < "$task_dir/pagepool-nommu-exec.patch"
fi
# PaperS3: NOMMU program memory from the ESP32-S3 MMU page pool (driver: linux patch 07).
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/pagepool-nommu.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/pagepool-nommu.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/pagepool-nommu.patch"
fi
# PaperS3: NOMMU maple-tree fixes (mremap left stale ranges -> fork deadlock; split munmap warned).
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/nommu-maple-fixes.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/nommu-maple-fixes.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/nommu-maple-fixes.patch"
fi
# PaperS3: a refused mmap prints one rate-limited line; the ~30-line memory dump at most once a minute.
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/nommu-quiet-oom.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/nommu-quiet-oom.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/nommu-quiet-oom.patch"
fi
# PaperS3: executable mappings (no pool fallback) get the allocator's full effort; failed mappings say why.
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/pagepool-nommu-exec.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/pagepool-nommu-exec.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/pagepool-nommu-exec.patch"
fi
# PaperS3: program text read from files (microSD) runs at its instruction-bus alias (+0x06000000),
# pool memory included; core 0 syncs the caches (linux_mmu.c SYNC_EXEC).
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/pagepool-nommu-ibus.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/pagepool-nommu-ibus.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/pagepool-nommu-ibus.patch"
fi
# PaperS3: flash writes and erases from different tasks share one request to core 0: take turns.
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/esp32-flash-lock.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/esp32-flash-lock.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/esp32-flash-lock.patch"
fi
# PaperS3: group allocations by type per 64 KB block, and list every page's owner in /proc/pb_pagemap.
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/page-map.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/page-map.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/page-map.patch"
fi
# PaperS3: the Wi-Fi driver reused commands that were still queued (crash when Wi-Fi stops mid-command).
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/wifi-cmd-queue.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/wifi-cmd-queue.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/wifi-cmd-queue.patch"
fi
# PaperS3: taking Wi-Fi down during a scan left the driver a freed scan request (after wifi-cmd-queue.patch).
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/wifi-scan-stop.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/wifi-scan-stop.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/wifi-scan-stop.patch"
fi
# PaperS3: emulate FPU loads of constants that sit beside the code (bus error before).
if ! patch -d "$kernel_dir" --force --dry-run -R -p1 < "$task_dir/fpu-load-ibus.patch" >/dev/null 2>&1; then
    patch -d "$kernel_dir" --forward --batch --dry-run -p1 < "$task_dir/fpu-load-ibus.patch"
    patch -d "$kernel_dir" --forward --batch -p1 < "$task_dir/fpu-load-ibus.patch"
fi
# PaperS3: after a kernel panic, show it for 10 s and restart (0 = stay dead until the button).
"$kernel_dir/scripts/config" --file "$kernel_dir/.config" --set-val PANIC_TIMEOUT 10
make -C "$kernel_dir" -j"${JOBS:-8}" ARCH=xtensa CROSS_COMPILE="$prefix-" xipImage \
    2>&1 | tee "$experiment_dir/out/kernel-quiet-details.log"
test "$(wc -c < "$kernel_dir/arch/xtensa/boot/xipImage")" -le "$(part_size linux)"
cp "$kernel_dir/arch/xtensa/boot/xipImage" "$experiment_dir/out/real-bins/xipImage-fork-quiet"
sha256sum "$experiment_dir/out/real-bins/xipImage-fork-quiet"
