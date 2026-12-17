#!/bin/bash
# Builds tools/shaders/v4x_precompile in WSL against botw360's own xsdk and vulkan4xenon (tools/xsdk/fetch_deps.sh),
# whose host xost (build/host/libxsc.so) is built from the same sources as the console's, so the cache it writes is
# the one the console looks in.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
deps="${BOTW360_WORK:-/opt/botw360-xsdk}/deps"
out="${OUT:-${BOTW360_WORK:-/opt/botw360-xsdk}/v4x_precompile}"
mkdir -p "$out"
make -C "$deps/xsdk" -s build/host/libxsc.so
gcc -std=gnu17 -O2 -g -Wall -o "$out/v4x_precompile" "$here/v4x_precompile.c" \
  -I"$deps/xsdk/include" -I"$deps/vulkan4xenon/include" -I"$deps/vulkan4xenon/third_party/vulkan-headers/include" \
  -L"$deps/xsdk/build/host" -lxsc -lpthread -lm -Wl,-rpath,"$deps/xsdk/build/host"
echo "built $out/v4x_precompile"
