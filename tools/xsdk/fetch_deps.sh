#!/usr/bin/env bash
# botw360's own console dependencies in $BOTW360_WORK/deps (default /opt/botw360-xsdk/deps). The CTR360-XSDK distro
# is shared, so other projects' checkouts stay theirs; the toolchain (/opt/ctr360-xsdk/toolchain) is used read only.
#   xsdk          xenosworks/xsdk at 9e6de98, plus tools/xsdk/patches (forever360's runtime hooks)
#   vulkan4xenon  xenosworks/vulkan4xenon at 2901d33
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

# Patches: each applied once, recorded by name and SHA-1 (forever360's scheme).
XSDK="$DEPS/xsdk"
STAMP="$XSDK/.botw360-patches"
touch "$STAMP"
for patch in "$HERE"/patches/*.patch; do
	id="$(basename "$patch") $(sha1sum < "$patch" | cut -c1-40)"
	grep -qxF "$id" "$STAMP" && continue
	if git -C "$XSDK" apply --reverse --check "$patch" 2>/dev/null; then echo "$id" >> "$STAMP"; continue; fi
	git -C "$XSDK" apply "$patch" || { echo "xsdk patch $(basename "$patch") does not apply"; exit 1; }
	echo "$id" >> "$STAMP"
	echo "applied $(basename "$patch")"
done
make -C "$XSDK" -s build/libxsdk.a TOOLCHAIN="$TC"
make -C "$DEPS/vulkan4xenon" -s -j"$(nproc)" XSDK="$XSDK" TOOLCHAIN="$TC" build/libvulkan4xenon.a
ls -la "$XSDK/build/libxsdk.a" "$DEPS/vulkan4xenon/build/libvulkan4xenon.a"
