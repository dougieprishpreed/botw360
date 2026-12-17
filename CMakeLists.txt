# botw360: one build for the Linux test host and the Xbox 360 (xSDK).
#   host:  cmake -S . -B build-host -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
#   xsdk:  cmake -S . -B build-xsdk -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/xsdk.cmake
# tools/build.sh runs both in WSL. BOTW360_GENERATED names the recompiled sources (tools/recompile.py).
cmake_minimum_required(VERSION 3.20)
project(botw360 C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(BOTW360_GENERATED "${CMAKE_SOURCE_DIR}/work/generated" CACHE PATH "tools/recompile.py output")
option(BOTW360_RUNTIME_ONLY "Link a stub instead of the recompiled game (runtime compile checks)" OFF)

if(CMAKE_SYSTEM_NAME STREQUAL "XSDK" OR XSDK)
  set(BOTW360_CONSOLE ON)
else()
  set(BOTW360_CONSOLE OFF)
endif()

# ---- the recompiled game ---------------------------------------------------------------------
if(BOTW360_RUNTIME_ONLY)
  set(GUEST_SOURCES ${CMAKE_SOURCE_DIR}/runtime/src/guest_stub.cpp)
else()
  file(GLOB GUEST_SOURCES CONFIGURE_DEPENDS
    ${BOTW360_GENERATED}/fn_*.cpp ${BOTW360_GENERATED}/big_*.cpp ${BOTW360_GENERATED}/huge_*.cpp
    ${BOTW360_GENERATED}/table.cpp ${BOTW360_GENERATED}/hle_stubs.cpp)
endif()
add_library(guest OBJECT ${GUEST_SOURCES})
target_include_directories(guest PRIVATE ${CMAKE_SOURCE_DIR}/runtime/include ${BOTW360_GENERATED})
# Generated code: no exceptions/RTTI, no strict aliasing games, and nothing that would change float
# results (the guest's own rounding is spelled out in ppc.h).
set(GUEST_FLAGS -fno-exceptions -fno-rtti -fno-strict-aliasing -ffp-contract=off -fwrapv -w)
if(BOTW360_CONSOLE)
  # -Os: the console's image ends near 0x8C000000 (about 160 MB from 0x82000000), and the game's code is about 8 times
  # its 37 MB of PowerPC once translated; -Os with locals (codegen.py) and identity mapping measured 40% smaller than
  # -O1 without (docs/ARCHITECTURE.md, "Code size"). xsdk_link.cmake adds the console's other flags.
  # No unwind tables: nothing unwinds through guest frames (no exceptions, and xsdk has no fault handler), and they
  # were 6.6 MB of the image.
  list(APPEND GUEST_FLAGS -Os -fno-asynchronous-unwind-tables)
else()
  list(APPEND GUEST_FLAGS -O1)
endif()
target_compile_options(guest PRIVATE ${GUEST_FLAGS})

# ---- the runtime ------------------------------------------------------------------------------
set(RT ${CMAKE_SOURCE_DIR}/runtime/src)
set(RUNTIME_SOURCES
  ${RT}/cpu.cpp ${RT}/dispatch.cpp ${RT}/loader.cpp ${RT}/log.cpp ${RT}/main.cpp ${RT}/mem.cpp
  ${RT}/os.cpp ${RT}/region.cpp ${RT}/thread.cpp ${RT}/switches.cpp
    ${RT}/gpu_pages.cpp ${RT}/heapwatch.cpp ${RT}/imm.cpp ${RT}/pager.cpp ${RT}/pager_lz4.cpp
  ${RT}/coreinit/fs.cpp ${RT}/coreinit/packfs.cpp ${RT}/coreinit/ghs.cpp ${RT}/coreinit/mem_heap.cpp ${RT}/coreinit/misc.cpp
  ${RT}/coreinit/sync.cpp ${RT}/coreinit/time_alarm.cpp
  ${RT}/misc/system_hle.cpp ${RT}/misc/swkbd.cpp
  ${RT}/latte/latte_cp.cpp ${RT}/latte/addrlib/LatteAddrLib.cpp ${RT}/latte/addrlib/LatteAddrLib_Coord.cpp
  ${RT}/latte/render/census.cpp ${RT}/latte/shader/r700_decode.cpp ${RT}/latte/shader/spirv.cpp
  ${RT}/latte/shader/translate.cpp ${RT}/latte/render/vk_ctx.cpp ${RT}/latte/render/textures.cpp
  ${RT}/latte/render/renderer.cpp
  ${RT}/diag.cpp ${RT}/botw360_stubs.cpp
  ${RT}/input/pad_hle.cpp ${RT}/input/input.cpp ${RT}/input/motion.cpp
  ${RT}/audio/output.cpp ${RT}/misc/h264.cpp ${RT}/misc/zlib125.cpp
)
file(GLOB SND_SOURCES CONFIGURE_DEPENDS ${RT}/snd/*.cpp)
list(APPEND RUNTIME_SOURCES ${SND_SOURCES})
file(GLOB GX2_SOURCES CONFIGURE_DEPENDS ${RT}/gx2/*.cpp)
list(APPEND RUNTIME_SOURCES ${GX2_SOURCES})
if(BOTW360_CONSOLE)
  # the code cache's pool for functions left out of the XEX (code.pak): its size counts toward the image's end
  set(BOTW360_JIT_POOL_MB 32 CACHE STRING "the console code cache's pool, MB")
  list(APPEND RUNTIME_SOURCES ${CMAKE_SOURCE_DIR}/runtime/platform/xsdk/plat_xsdk.cpp
    ${CMAKE_SOURCE_DIR}/runtime/platform/xsdk/codecache.cpp ${CMAKE_SOURCE_DIR}/runtime/platform/xsdk/jit_pool.S)
  math(EXPR _pool_bytes "${BOTW360_JIT_POOL_MB} * 1048576")
  set_source_files_properties(${CMAKE_SOURCE_DIR}/runtime/platform/xsdk/jit_pool.S PROPERTIES
    COMPILE_DEFINITIONS "BOTW360_JIT_POOL_BYTES=${_pool_bytes}")
else()
  list(APPEND RUNTIME_SOURCES ${CMAKE_SOURCE_DIR}/runtime/platform/host/plat_host.cpp)
endif()

# zlib: RPX sections are deflated, and the game's own zlib import (misc/zlib125.cpp) compresses too. Built from
# source for both targets (tools/build.sh fetches it).
set(BOTW360_ZLIB_DIR "${CMAKE_SOURCE_DIR}/deps/zlib" CACHE PATH "zlib source tree")
add_library(bz STATIC ${BOTW360_ZLIB_DIR}/adler32.c ${BOTW360_ZLIB_DIR}/crc32.c ${BOTW360_ZLIB_DIR}/inflate.c
  ${BOTW360_ZLIB_DIR}/inftrees.c ${BOTW360_ZLIB_DIR}/inffast.c ${BOTW360_ZLIB_DIR}/zutil.c ${BOTW360_ZLIB_DIR}/uncompr.c
  ${BOTW360_ZLIB_DIR}/deflate.c ${BOTW360_ZLIB_DIR}/trees.c)
target_include_directories(bz PUBLIC ${BOTW360_ZLIB_DIR})
target_compile_options(bz PRIVATE -O2 -w)

add_executable(botw360 ${RUNTIME_SOURCES} $<TARGET_OBJECTS:guest>)
target_link_libraries(botw360 PRIVATE bz)
# Vulkan: vulkan4xenon on the console (tools/xsdk/fetch_deps.sh builds it), the system's loader on the test host
# (lavapipe draws there, headless)
if(BOTW360_CONSOLE)
  set(BOTW360_V4X_DIR "/opt/botw360-xsdk/deps/vulkan4xenon" CACHE PATH "vulkan4xenon, with build/libvulkan4xenon.a")
  target_include_directories(botw360 SYSTEM PRIVATE ${BOTW360_V4X_DIR}/third_party/vulkan-headers/include
    ${BOTW360_V4X_DIR}/include)
  target_link_libraries(botw360 PRIVATE ${BOTW360_V4X_DIR}/build/libvulkan4xenon.a)
  set_property(TARGET botw360 APPEND PROPERTY LINK_DEPENDS ${BOTW360_V4X_DIR}/build/libvulkan4xenon.a)
else()
  target_link_libraries(botw360 PRIVATE vulkan)
endif()
target_include_directories(botw360 PRIVATE ${CMAKE_SOURCE_DIR}/runtime/include ${RT} ${BOTW360_GENERATED})
target_compile_options(botw360 PRIVATE -O2 -fno-strict-aliasing -Wno-unused-parameter)
if(BOTW360_CONSOLE)
  target_compile_definitions(botw360 PRIVATE BOTW360_CONSOLE=1)
  target_compile_definitions(guest PRIVATE BOTW360_CONSOLE=1)
  # The functions a test-host run never needed (tools/recompile.py BOTW360_PAGED): compiled, not linked, and packed
  # into code.pak against the linked ELF (tools/xsdk/codepack.py) for the code cache. No small-data sections, which
  # a module loaded anywhere couldn't reach.
  option(BOTW360_CODEPAK "compile the left-out functions into code.pak (the long part of a console build)" ON)
  file(GLOB COLD_SOURCES CONFIGURE_DEPENDS ${BOTW360_GENERATED}/cold/cold_*.cpp)
  if(COLD_SOURCES AND BOTW360_CODEPAK)
    add_library(cold OBJECT ${COLD_SOURCES})
    target_include_directories(cold PRIVATE ${CMAKE_SOURCE_DIR}/runtime/include ${BOTW360_GENERATED})
    target_compile_options(cold PRIVATE ${GUEST_FLAGS} -msdata=none -G 0 -fno-asynchronous-unwind-tables)
    target_compile_definitions(cold PRIVATE BOTW360_CONSOLE=1)
    add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/code.pak
      COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/xsdk/codepack.py $<TARGET_FILE:botw360> ${CMAKE_BINARY_DIR}/code.pak
              $<TARGET_OBJECTS:cold>
      DEPENDS botw360 $<TARGET_OBJECTS:cold> ${CMAKE_SOURCE_DIR}/tools/xsdk/codepack.py
      COMMAND_EXPAND_LISTS VERBATIM)
    add_custom_target(codepak ALL DEPENDS ${CMAKE_BINARY_DIR}/code.pak)
  endif()
  include(${CMAKE_SOURCE_DIR}/cmake/xsdk_link.cmake)
else()
  # function coverage for the working-set measurement (ppc.h PPC_FN_ENTER)
  option(BOTW360_COVERAGE "record which guest functions run (test host)" ON)
  if(BOTW360_COVERAGE)
    target_compile_definitions(botw360 PRIVATE BOTW360_COVERAGE=1)
    target_compile_definitions(guest PRIVATE BOTW360_COVERAGE=1)
  endif()
  find_package(Threads REQUIRED)
  target_link_libraries(botw360 PRIVATE Threads::Threads)
endif()
