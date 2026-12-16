@echo off
rem SPDX-License-Identifier: Apache-2.0
rem
rem Build DXR Marble for Windows: windows\build\dxr_marble.exe (Release).
rem   scripts\build_windows.bat           configure (first run) + build
rem   scripts\build_windows.bat clean     delete windows\build first
rem   scripts\build_windows.bat test      also build + run the core host tests (MSVC)
rem
rem Needs Visual Studio 2022 (C++ workload; its CMake and Ninja are used), the
rem Vulkan SDK (VULKAN_SDK, for glslangValidator and the Vulkan loader) and git.
rem The OpenXR loader is fetched and built at the version of the vendored headers.
setlocal
set "ROOT=%~dp0.."
pushd "%ROOT%" || exit /b 1

if not defined VULKAN_SDK (
  echo VULKAN_SDK is not set: install the Vulkan SDK.
  popd & exit /b 1
)

rem Visual Studio developer environment (x64), located with vswhere.
if not defined VCINSTALLDIR (
  set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
  if not exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (
    echo vswhere.exe not found: install Visual Studio 2022 with the C++ workload.
    popd & exit /b 1
  )
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
)
if not defined VCINSTALLDIR (
  if not defined VSDIR (
    echo No Visual Studio with the C++ x64 tools found.
    popd & exit /b 1
  )
  set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
  call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || (popd & exit /b 1)
)
rem Prefer Visual Studio's own CMake + Ninja over anything else on PATH.
set "PATH=%VSINSTALLDIR%Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSINSTALLDIR%Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"

python scripts\check_vendored_headers.py

if /i "%1"=="clean" rmdir /s /q windows\build 2>nul

if not exist windows\build\build.ninja (
  cmake -S windows -B windows\build -G Ninja -DCMAKE_BUILD_TYPE=Release || (popd & exit /b 1)
)
cmake --build windows\build || (popd & exit /b 1)
echo.
echo Built: windows\build\dxr_marble.exe

if /i "%1"=="test" (
  if not exist core\build-msvc\build.ninja cmake -S core -B core\build-msvc -G Ninja -DCMAKE_BUILD_TYPE=Release || (popd & exit /b 1)
  cmake --build core\build-msvc || (popd & exit /b 1)
  ctest --test-dir core\build-msvc --output-on-failure || (popd & exit /b 1)
)
popd
endlocal
