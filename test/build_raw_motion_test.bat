@echo off
rem Builds and runs the offline raw motion check (test\raw_motion_test.cpp). Needs Visual Studio, like build.bat.
setlocal
cd /d "%~dp0.."
set "VCVARS="
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" set "VCVARS=D:\Programs\Microsoft Visual Studio\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
if not exist build\test mkdir build\test
call build_prep_shader.bat || exit /b 1
cl /nologo /std:c++17 /O2 /MT /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS /Ibuild\generated test\raw_motion_test.cpp /Fobuild\test\ /Fe:build\test\raw_motion_test.exe /link d3d12.lib dxgi.lib || exit /b 1
build\test\raw_motion_test.exe %1 || exit /b 1
build\test\raw_motion_test.exe %1 nocounts
exit /b %errorlevel%
