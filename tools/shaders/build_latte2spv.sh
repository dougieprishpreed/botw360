#!/bin/bash
# Builds tools/shaders/latte2spv in WSL, linked with xsdk's host xsc (libxsc.so) when it's there.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
src="$here/../../runtime/src/latte/shader"
out="${OUT:-/opt/botw360-xsdk/latte2spv}"
mkdir -p "$out"
xsdk="${XSDK:-/opt/ctr360-xsdk/xsdk}"
flags=()
if [ -f "$xsdk/build/host/libxsc.so" ]; then
  flags=(-DLATTE2SPV_XSC -I"$xsdk/include" -L"$xsdk/build/host" -lxsc -Wl,-rpath,"$xsdk/build/host")
fi
g++ -std=c++17 -O2 -g -Wall -Wno-unused-function -o "$out/latte2spv" "$here/latte2spv.cpp" "$src/r700_decode.cpp" \
  "$src/spirv.cpp" "$src/translate.cpp" "${flags[@]}"
echo "built $out/latte2spv"
