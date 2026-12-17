# botw360 console build: xsdk (Xenon in 32-bit mode). Wraps xsdk's own toolchain file from botw360's checkout
# (tools/xsdk/fetch_deps.sh: xenosworks/xsdk 9e6de98 + tools/xsdk/patches) over the shared toolchain, used read only.
set(XSDK_TOOLCHAIN "/opt/ctr360-xsdk/toolchain" CACHE PATH "the shared xsdk GCC (read only)")
set(BOTW360_XSDK_DIR "/opt/botw360-xsdk/deps/xsdk" CACHE PATH "botw360's xsdk checkout")
include("${BOTW360_XSDK_DIR}/cmake/xsdk.cmake")
