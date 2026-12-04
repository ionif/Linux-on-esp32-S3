#!/usr/bin/env bash
# macOS wrapper for build/reproduce.sh: same image and container script, but /work lives in a
# Docker volume (ext4 inside Docker Desktop's VM) instead of a macOS bind mount. Bind mounts from
# APFS are case-insensitive and break tar ("Directory renamed before its status could be
# extracted") during the crosstool-NG kernel-header extract. Only artifacts and logs are copied
# back to the host at the end.
#
# Usage: build/build-in-volume.sh [--fast|--kernel] [repo]
#   Output: $PAPERS3_OUT (default: build-output/ in the repo, ignored by git).
#   default  clean build: the volume is recreated, every stage runs (~30 min).
#   --fast   reuse the volume from the last build and rerun only the stages after the toolchain
#            and Buildroot rootfs (~5 min). Allowed only when every file changed since the last
#            build is firmware-side (new-files/esp-hosted/, paperboard/, the firmware patch) or
#            docs; anything else falls back to a clean build and says why. Use a clean build for
#            anything you publish.
#   --kernel like --fast, but also allows kernel changes (kernel config, patches/linux/*, the fork
#            kernel patches) and rootfs_overlay/* (Buildroot re-copies the overlay; /etc files only
#            reach the board with tools/papers3 flash --wipe-etc): keeps the toolchain and Buildroot's other packages, cleans only
#            Buildroot's kernel build dir and the fork kernel copy, and reruns from base-rootfs
#            (~8-12 min). Anything else (Buildroot config/overlay, build scripts) goes clean.
set -euo pipefail
fast=0; kernel=0
case "${1:-}" in
	--fast) fast=1; shift ;;
	--kernel) fast=1; kernel=1; shift ;;
esac
repo=${1:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)}
cd "$repo"
if [ -n "$(git status --porcelain)" ]; then
	echo 'Tree must be clean (the snapshot is taken from HEAD).' >&2; exit 1
fi
image=linux-esp32s3-reproduce:local
volume=papers3-work
uid=$(id -u); gid=$(id -g)
head=$(git rev-parse HEAD)

in_volume() {  # run a root shell snippet inside the build volume
	docker run -i --rm --user root --entrypoint sh \
		--mount "type=volume,source=$volume,target=/work" "$image" -c "$1"
}

if [ $fast = 1 ]; then
	# Compare against the last build that passed (a failed run must not hide its changes).
	last=$(in_volume 'cat /work/last-good.txt 2>/dev/null || echo MISSING; ls /work/stages/toolchain.done >/dev/null 2>&1 || echo MISSING' 2>/dev/null || true)
	if [ -z "$last" ] || [[ "$last" == *MISSING* ]] || ! git cat-file -e "${last%%$'\n'*}^{commit}" 2>/dev/null; then
		echo "FAST: no reusable build in volume '$volume' (need a finished toolchain + base-rootfs); doing a clean build."
		fast=0; kernel=0
	else
		last=${last%%$'\n'*}
		changed=$(git diff --name-only "$last" HEAD)
		blocker=""; need_kernel=0
		while IFS= read -r f; do
			[ -n "$f" ] || continue
			case "$f" in
				new-files/esp-hosted/*|paperboard/*|patches/02-firmware-network-adapter.patch) ;;
				# Its esp-hosted part reruns on every --fast (the checkout is reset first); the Buildroot part
				# doesn't, so only changes to the esp-hosted copy lines are safe here.
				new-files/toplevel/apply-local-changes.sh) ;;
				*.md|LICENSE|NOTICE|web-installer/*|images/*|kernel-driver-esp32-ng/*) ;;
				# Host-side tools: not part of the image.
				tools/*|build/build-in-volume.sh|.gitignore|run.sh|build/test-flash.py) ;;
				# Tests run from the host against a booted board.
				experiments/mmu-poc/programs/test-*-board.py) ;;
				# The userspace stage reruns in full on --fast, so these take effect. (container-build.sh is
				# only safe while the change is to the userspace/package stages; check before relying on it.)
				build/container-build.sh|experiments/mmu-poc/programs/image-profiles.py) ;;
				# Size checks and helpers of the userspace stage (it reruns them).
				experiments/mmu-poc/programs/env.sh|experiments/mmu-poc/programs/partitions.sh|\
				experiments/mmu-poc/programs/make-image.sh|experiments/mmu-poc/programs/compact-image.sh|\
				experiments/mmu-poc/fork/make-image.sh) ;;
				new-files/board/espressif/esp32s3/devkit_c1_16m_linux.config|\
				new-files/board/espressif/esp32s3/patches/linux/*|\
				new-files/board/espressif/esp32s3/rootfs_overlay/*|\
				experiments/mmu-poc/fork/*.patch|\
				experiments/mmu-poc/fork/build-kernel-reclaim.sh|\
				experiments/mmu-poc/fork/real/build-kernel-slice.sh|experiments/mmu-poc/fork/real/make-image.sh)
					if [ $kernel = 1 ]; then need_kernel=1; else blocker=$f; break; fi ;;
				*) blocker=$f; break ;;
			esac
		done <<< "$changed"
		if [ -n "$blocker" ]; then
			echo "FAST: '$blocker' changed since ${last:0:7}; $([ $kernel = 1 ] && echo 'it feeds Buildroot/build scripts' || echo 'it feeds Buildroot/kernel/build scripts (try --kernel)'), so doing a clean build."
			fast=0; kernel=0
		else
			if [ $kernel = 0 ] && ! in_volume 'test -f /work/stages/base-rootfs.done' 2>/dev/null; then
				echo "FAST: base-rootfs is not finished in the volume; use --kernel or a clean build." >&2; exit 1
			fi
			if [ $kernel = 1 ] && [ $need_kernel = 0 ] && in_volume 'test -f /work/stages/base-rootfs.done' 2>/dev/null; then
				echo "KERNEL: no kernel files changed since ${last:0:7}; using --fast."; kernel=0
			fi
			echo "FAST: reusing toolchain$([ $kernel = 1 ] || echo ' + base-rootfs') from ${last:0:7}; changed since then:"
			printf '  %s\n' $changed
		fi
	fi
fi

out="${PAPERS3_OUT:-$repo/build-output}/$(date +%Y%m%d-%H%M%S)-$(git rev-parse --short HEAD)$([ $kernel = 1 ] && echo -kernel || { [ $fast = 1 ] && echo -fast; } || true)"
mkdir -p "$out/logs"

docker build --build-arg BUILDER_UID="$uid" --build-arg BUILDER_GID="$gid" \
	-f build/Dockerfile -t "$image" . 2>&1 | tee "$out/logs/container-image.log"
docker inspect --format '{{.Id}}' "$image" > "$out/container-image-id.txt"
echo "$head" > "$out/source-commit.txt"
git ls-tree -r HEAD > "$out/source-tree.txt"
if [ $kernel = 1 ]; then echo "kernel build on top of $last" > "$out/build-mode.txt"
elif [ $fast = 1 ]; then echo "fast build on top of $last" > "$out/build-mode.txt"
else echo clean > "$out/build-mode.txt"; fi

if [ $fast = 0 ]; then
	docker volume rm -f "$volume" >/dev/null
	docker volume create "$volume" >/dev/null
	git archive HEAD | in_volume "
		set -e
		mkdir -p /work/Linux-on-esp32-S3 /work/logs
		tar -x --exclude=images -C /work/Linux-on-esp32-S3
		echo $head > /work/source-commit.txt
		echo $(cat "$out/container-image-id.txt") > /work/container-image-id.txt
		chown -R $uid:$gid /work"
else
	deleted=$(git diff --name-only --diff-filter=D "$last" HEAD | tr '\n' ' ')
	esp_rev=$(sed -n 's/^ESP_HOSTED_REV=//p' build/sources.lock | tr -d '"')
	br_rev=$(sed -n 's/^BUILDROOT_REV=//p' build/sources.lock | tr -d '"')
	[ -n "$br_rev" ] || { echo "BUILDROOT_REV missing from sources.lock" >&2; exit 1; }
	[ -n "$esp_rev" ] || { echo "ESP_HOSTED_REV missing from sources.lock" >&2; exit 1; }
	git archive HEAD | in_volume "
		set -e
		cd /work/Linux-on-esp32-S3
		tar -x --exclude=images -C .
		for f in $deleted; do rm -f -- \"\$f\"; done
		# apply-local-changes.sh skips esp-hosted once its local commit exists, so go back to the
		# pinned revision; the firmware stage re-applies this commit's patch and files.
		e=/work/refs/esp32-linux-build/build/esp-hosted
		git config --global --add safe.directory \$e
		git -C \$e reset -q --hard $esp_rev
		git -C \$e clean -fdq -- esp_hosted_ng/esp/esp_driver/network_adapter/main esp_hosted_ng/esp/esp_driver/network_adapter/components
		# The firmware stage runs the copy of apply-local-changes.sh installed in the build directory by
		# an earlier stage; refresh it so changes to its copy lines take effect.
		install -m 755 new-files/toplevel/apply-local-changes.sh /work/refs/esp32-linux-build/apply-local-changes.sh
		if [ $kernel = 1 ]; then
			# Buildroot never rebuilds a built package on config/patch changes, and the fork kernel is
			# copied from Buildroot's tree only when missing: remove both so they are rebuilt.
			rm -rf /work/refs/esp32-linux-build/build/build-buildroot-esp32s3_devkit_c1_16m/build/linux-xtensa-*
			# apply-local-changes.sh buildroot is not re-runnable on a prepared tree (its rsync rewrites
			# files the tracked patch touches): return the checkout to the pinned revision. No -x, so the
			# ignored download cache (dl/) survives; Buildroot's output dir is outside the checkout.
			b=/work/refs/esp32-linux-build/build/buildroot
			git config --global --add safe.directory \$b
			git -C \$b reset -q --hard $br_rev
			git -C \$b clean -fdq
			rm -rf /work/Linux-on-esp32-S3/experiments/mmu-poc/out/linux-fork
			rm -f /work/stages/base-rootfs.done
		fi
		# userspace/package write into /work/artifacts and refuse to overwrite (image-profiles.py).
		rm -rf /work/artifacts
		cd /work/stages
		rm -f firmware.done userspace.done paperboard-profile.done package.done
		echo $head > /work/source-commit.txt
		echo $(cat "$out/container-image-id.txt") > /work/container-image-id.txt
		chown -R $uid:$gid /work/Linux-on-esp32-S3 /work/stages /work/source-commit.txt /work/container-image-id.txt \$e
		[ $kernel = 1 ] && chown -R $uid:$gid /work/refs/esp32-linux-build/build/buildroot || true"
fi

echo "Build volume: $volume  Host output: $out"
set +e
docker run --rm --name papers3-build \
	--mount "type=volume,source=$volume,target=/work" \
	--env JOBS="${JOBS:-10}" \
	--env GIT_AUTHOR_NAME="$(git config user.name)" --env GIT_AUTHOR_EMAIL="$(git config user.email)" \
	--env GIT_COMMITTER_NAME="$(git config user.name)" --env GIT_COMMITTER_EMAIL="$(git config user.email)" \
	"$image" 2>&1 | tee "$out/logs/build.log"
status=${PIPESTATUS[0]}
set -e
[ "$status" = 0 ] && in_volume "echo $head > /work/last-good.txt; chown $uid:$gid /work/last-good.txt"

# Copy artifacts and logs out (also on failure, for debugging). The volume is kept for --fast.
docker run --rm --user root --entrypoint sh \
	--mount "type=volume,source=$volume,target=/work" \
	--mount "type=bind,source=$out,target=/out" "$image" -c "
		cp -a /work/artifacts /out/ 2>/dev/null || true
		cp -a /work/logs /out/container-logs 2>/dev/null || true
		find /work/refs -maxdepth 5 -name build.log -path '*crosstool-NG*' -exec cp {} /out/crosstool-ng-build.log \; 2>/dev/null || true"
echo "exit=$status  output: $out"
exit "$status"
