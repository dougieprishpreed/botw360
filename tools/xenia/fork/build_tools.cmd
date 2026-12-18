@echo off
rem Builds glslang, spirv-opt and spirv-dis from xenia-xsdk's third_party sources into sdk\bin (VULKAN_SDK for
rem xenia's shader steps), without the Vulkan SDK installer.
setlocal
set HERE=%~dp0
set SRC=%HERE%..\xenia-xsdk\third_party
set HEADERS=%HERE:\=/%spirv-headers
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cmake -S "%SRC%\SPIRV-Tools" -B "%HERE%build-spirv-tools" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DSPIRV-Headers_SOURCE_DIR="%HEADERS%" -DSPIRV_SKIP_TESTS=ON -DSPIRV_SKIP_EXECUTABLES=OFF ^
  -DSPIRV_WERROR=OFF || exit /b 1
cmake --build "%HERE%build-spirv-tools" --target spirv-opt spirv-dis || exit /b 1
cmake -S "%SRC%\glslang" -B "%HERE%build-glslang" -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=OFF ^
  -DGLSLANG_TESTS=OFF -DENABLE_GLSLANG_BINARIES=ON -DGLSLANG_ENABLE_INSTALL=OFF || exit /b 1
cmake --build "%HERE%build-glslang" --target glslang-standalone || exit /b 1
if not exist "%HERE%sdk\bin" mkdir "%HERE%sdk\bin"
copy /y "%HERE%build-spirv-tools\tools\spirv-opt.exe" "%HERE%sdk\bin\" >nul || exit /b 1
copy /y "%HERE%build-spirv-tools\tools\spirv-dis.exe" "%HERE%sdk\bin\" >nul || exit /b 1
copy /y "%HERE%build-glslang\StandAlone\glslang.exe" "%HERE%sdk\bin\glslangValidator.exe" >nul || exit /b 1
echo tools built in %HERE%sdk\bin
