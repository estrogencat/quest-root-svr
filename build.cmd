@echo off
rem builds the driver into quest_brightness\bin\win64. needs visual studio 2022 with the c++ workload.
setlocal
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Couldn't find Visual Studio with C++ tools installed.
    exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
rem prefer visual studio's own cmake over any other one on PATH
set "CMAKE=cmake"
set "VSCMAKE=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if exist "%VSCMAKE%" set "CMAKE=%VSCMAKE%"
rem an optional first argument picks the build folder, handy if this path is very long
set "BUILD=%~1"
if not defined BUILD set "BUILD=build"
"%CMAKE%" -S . -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
"%CMAKE%" --build "%BUILD%" || exit /b 1
echo.
echo Built quest_brightness\bin\win64\driver_quest_brightness.dll
