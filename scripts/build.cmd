@echo off
rem Builds the mod (32-bit) and runs the unit checks.
rem Usage: scripts\build.cmd [release|debug]
setlocal
set CONFIG=%1
if "%CONFIG%"=="" set CONFIG=release
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul 2>nul
cd /d "%~dp0.."
cmake --preset x86 >build\configure.log 2>&1 || (type build\configure.log & exit /b 1)
cmake --build --preset %CONFIG% -- /nologo /v:minimal || exit /b 1
if /i "%CONFIG%"=="debug" (set OUT=Debug) else (set OUT=Release)
build\x86\%OUT%\scctvr_tests.exe || exit /b 1
echo BUILD OK: build\x86\%OUT%\d3d9.dll
