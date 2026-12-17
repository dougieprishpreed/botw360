#!/usr/bin/env bash
# botw360 build driver. Runs inside WSL (the CTR360-XSDK distro, which has clang and the xSDK toolchain).
#
#   wsl -d CTR360-XSDK -- bash /mnt/f/.../botw360/tools/build.sh host [--runtime-only] [-jN]
#   wsl -d CTR360-XSDK -- bash /mnt/f/.../botw360/tools/build.sh xsdk [-jN]
#
# Sources are mirrored to $BOTW360_WORK (default /opt/botw360-xsdk) because building 700 MB of generated
# C++ over the Windows mount is slow. Outputs land in $BOTW360_WORK/build-<target>. BOTW360_GEN names the folder
# under work/ with the generated C++ (default generated; a console build trimmed to a host run's coverage uses its own,
# tools/recompile.py BOTW360_RESIDENT).
set -euo pipefail
TARGET="${1:-host}"; shift || true
RUNTIME_ONLY=OFF
JOBS=6
for a in "$@"; do
  case "$a" in
    --runtime-only) RUNTIME_ONLY=ON ;;
    -j*) JOBS="${a#-j}" ;;
    *) echo "unknown argument $a"; exit 2 ;;
  esac
done

SRC_WIN="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${BOTW360_WORK:-/opt/botw360-xsdk}"
GEN="${BOTW360_GEN:-generated}"
# each generated tree builds in its own folder (build-host, build-host-generated-console, ...)
SUFFIX=""
[ "$GEN" != generated ] && SUFFIX="-$GEN"
EXTRA="${BOTW360_CMAKE_ARGS:-}"  # e.g. -DBOTW360_CODEPAK=OFF
mkdir -p "$WORK/src" "$WORK/$GEN"

# Each file rsync copies is stamped with the time of the copy: rsync -a keeps the source's edit time, and a file
# edited while an earlier build was compiling from the old snapshot would otherwise look older than its object.
# The stamps go on after rsync has finished: it sets each file's time after naming it.
snapshot() {
  local dst="${@: -1}" list
  list=$(rsync -a --delete --out-format='%n' "$@")
  while IFS= read -r f; do
    if [ -n "$f" ] && [ -f "$dst$f" ]; then touch "$dst$f"; fi
  done <<< "$list"
}
snapshot --exclude /game --exclude /work --exclude /deps --exclude /out --exclude '/build*' --exclude /.git \
  "$SRC_WIN/" "$WORK/src/"
if [ "$RUNTIME_ONLY" = OFF ]; then
  [ -f "$SRC_WIN/work/$GEN/table.cpp" ] || { echo "run tools/recompile.py first (work/$GEN)"; exit 1; }
  # by content, keeping the copy's times: a regeneration that switches modes and back rewrites every unit with the
  # same text, and new times would rebuild them all
  snapshot --checksum --no-times "$SRC_WIN/work/$GEN/" "$WORK/$GEN/"
fi

# third-party sources the build compiles (not stored in the repo)
mkdir -p "$WORK/deps"
[ -f "$WORK/deps/zlib/inflate.c" ] || git clone -q --depth 1 -b v1.3.1 https://github.com/madler/zlib "$WORK/deps/zlib"
DEPS="-DBOTW360_ZLIB_DIR=$WORK/deps/zlib -DBOTW360_V4X_DIR=$WORK/deps/vulkan4xenon"

case "$TARGET" in
  host)
    B="$WORK/build-host$SUFFIX"
    [ "$RUNTIME_ONLY" = ON ] && B="$WORK/build-host-rt"
    cmake -S "$WORK/src" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DBOTW360_GENERATED="$WORK/$GEN" -DBOTW360_RUNTIME_ONLY=$RUNTIME_ONLY $DEPS $EXTRA >/dev/null
    nice -n 10 ninja -C "$B" -j "$JOBS" -k 0
    ;;
  xsdk)
    B="$WORK/build-xsdk$SUFFIX"
    [ "$RUNTIME_ONLY" = ON ] && B="$WORK/build-xsdk-rt"
    cmake -S "$WORK/src" -B "$B" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$WORK/src/cmake/xsdk.cmake" \
      -DBOTW360_GENERATED="$WORK/$GEN" -DBOTW360_RUNTIME_ONLY=$RUNTIME_ONLY $DEPS $EXTRA >/dev/null
    nice -n 10 ninja -C "$B" -j "$JOBS" -k 0
    ;;
  *) echo "target is host or xsdk"; exit 2 ;;
esac
