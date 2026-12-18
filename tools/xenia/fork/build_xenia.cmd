@echo off
rem Builds xenia-xsdk (Release, Ninja Multi-Config, MSVC) with the locally built SPIR-V tools and the SDK's fxc.
setlocal
set HERE=%~dp0
set SRC=%HERE%..\xenia-xsdk
set VULKAN_SDK=%HERE%sdk
set FXC_PATH=C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set PATH=%VULKAN_SDK%\bin;%PATH%
if not exist "%SRC%\build\build-Release.ninja" (
  cmake --preset default -S "%SRC%" || exit /b 1
)
cmake --build "%SRC%\build" --config Release --target xenia-app || exit /b 1
echo xenia built
