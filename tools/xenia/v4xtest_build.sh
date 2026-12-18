#!/bin/bash
# Builds vulkan4xenon's own test title from botw360's patched xsdk + V4X copy into a build dir of its own
# (build-xenia-test), so botw360's libvulkan4xenon.a is untouched. Output: .../build-xenia-test/vulkan4xenon_test.xex
D=/opt/botw360-xsdk/deps
make -C "$D/vulkan4xenon" -s -j6 XSDK="$D/xsdk" TOOLCHAIN=/opt/ctr360-xsdk/toolchain/bin/powerpc-xsdk-elf- \
    BUILD=build-xenia-test build-xenia-test/vulkan4xenon_test.xex 2>&1 | tail -20
echo "exit=${PIPESTATUS[0]}"
ls -la "$D/vulkan4xenon/build-xenia-test/"*.xex
