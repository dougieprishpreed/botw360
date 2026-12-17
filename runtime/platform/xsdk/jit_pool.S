/* botw360: the console's code cache pool (runtime/platform/xsdk/codecache.cpp). xSDK's .jit section is executable,
 * writable image memory (xsdk docs/GUIDE.md); @nobits, so it takes no room in the XEX file, but it counts toward the
 * image's end (tools/xsdk/image_check.py). BOTW360_JIT_POOL_BYTES comes from CMake (BOTW360_JIT_POOL_MB). */
.section .jit,"awx",@nobits
.balign 0x10000
.skip BOTW360_JIT_POOL_BYTES
