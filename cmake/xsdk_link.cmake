# botw360 console link (included by CMakeLists.txt when the xsdk toolchain is in use).
#
#  - every C/C++ file goes through tools/xsdk/record_forms.py: titles run in 32-bit mode, where a record form sets CR0
#    from the low word only, and GCC's 64-bit patterns assume all 64 bits (xsdk-64bit-record-forms);
#  - -fno-branch-count-reg everywhere: xsdk GCC 15.3 miscompiles counted (bdnz) loops' CTR=1 guard;
#  - -mno-altivec: Xenon lacks AltiVec's integer multiply-sum, which GCC's vectorizer emits for -mcpu=cell (C000001D);
#  - the ELF is packed into default.xex beside it, with its link map, and tools/xsdk/image_check.py fails the build
#    when the image would end past what the console starts (about 0x8C000000; xsdk-xex-image-limit).
set(_botw360_launcher python3 "${CMAKE_SOURCE_DIR}/tools/xsdk/record_forms.py")
set(_botw360_targets guest botw360 bz)
if(TARGET cold)
  list(APPEND _botw360_targets cold)
endif()
foreach(_t ${_botw360_targets})
  set_target_properties(${_t} PROPERTIES C_COMPILER_LAUNCHER "${_botw360_launcher}"
                                         CXX_COMPILER_LAUNCHER "${_botw360_launcher}")
  target_compile_options(${_t} PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:-fno-branch-count-reg;-mno-altivec>")
endforeach()
target_link_options(botw360 PRIVATE "-Wl,-Map=${CMAKE_BINARY_DIR}/botw360.map")
xsdk_add_xex(botw360 TITLE_ID 0x42573336 NAME "botw360")
add_custom_command(TARGET botw360 POST_BUILD
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/xsdk/image_check.py" "$<TARGET_FILE:botw360>"
  COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE_DIR:botw360>/botw360.xex" "$<TARGET_FILE_DIR:botw360>/default.xex"
  VERBATIM)
