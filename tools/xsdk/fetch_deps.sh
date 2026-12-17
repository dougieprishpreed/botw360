#!/usr/bin/env bash
# botw360's own console dependencies in $BOTW360_WORK/deps (default /opt/botw360-xsdk/deps). The CTR360-XSDK distro
# is shared, so other projects' checkouts stay theirs; the toolchain (/opt/ctr360-xsdk/toolchain) is used read only.
#   xsdk          xenosworks/xsdk at 9e6de98, plus tools/xsdk/patches (forever360's runtime hooks, xost's speed)
#   vulkan4xenon  xenosworks/vulkan4xenon at 2901d33, plus tools/xsdk/v4x-patches (shaders made off the render thread)
#   wsl -d CTR360-XSDK -- bash /mnt/f/.../botw360/tools/xsdk/fetch_deps.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="${BOTW360_WORK:-/opt/botw360-xsdk}"
DEPS="$WORK/deps"
TC=/opt/ctr360-xsdk/toolchain/bin/powerpc-xsdk-elf-
mkdir -p "$DEPS"

fetch() {   # name url commit
	if [ ! -d "$DEPS/$1/.git" ]; then
		git init -q "$DEPS/$1"
		git -C "$DEPS/$1" remote add origin "$2"
	fi
	if [ "$(git -C "$DEPS/$1" rev-parse --short=7 HEAD 2>/dev/null || true)" != "$3" ]; then
		git -C "$DEPS/$1" fetch -q --depth 50 origin main
		git -C "$DEPS/$1" checkout -q "$3"
	fi
	echo "$1 $(git -C "$DEPS/$1" log -1 --format='%h %ci')"
}
fetch xsdk https://github.com/xenosworks/xsdk.git 9e6de98
fetch vulkan4xenon https://github.com/xenosworks/vulkan4xenon.git 2901d33

# Patches: each applied once, recorded by name and SHA-1 (forever360's scheme): patches/ to xsdk, v4x-patches/ to
# vulkan4xenon.
apply_patches() {   # tree patch-dir
	local stamp="$1/.botw360-patches" patch id
	touch "$stamp"
	for patch in "$2"/*.patch; do
		[ -f "$patch" ] || continue
		id="$(basename "$patch") $(sha1sum < "$patch" | cut -c1-40)"
		grep -qxF "$id" "$stamp" && continue
		if git -C "$1" apply --reverse --check "$patch" 2>/dev/null; then echo "$id" >> "$stamp"; continue; fi
		git -C "$1" apply "$patch" || { echo "patch $(basename "$patch") does not apply to $1"; exit 1; }
		echo "$id" >> "$stamp"
		echo "applied $(basename "$patch")"
	done
}
XSDK="$DEPS/xsdk"
apply_patches "$XSDK" "$HERE/patches"
apply_patches "$DEPS/vulkan4xenon" "$HERE/v4x-patches"
make -C "$XSDK" -s build/libxsdk.a TOOLCHAIN="$TC"
# the PC build of xost, at the same sources, for tools/shaders/v4x_precompile (the console's shader cache)
make -C "$XSDK" -s build/host/libxsc.so
make -C "$DEPS/vulkan4xenon" -s -j"$(nproc)" XSDK="$XSDK" TOOLCHAIN="$TC" build/libvulkan4xenon.a
ls -la "$XSDK/build/libxsdk.a" "$DEPS/vulkan4xenon/build/libvulkan4xenon.a"
