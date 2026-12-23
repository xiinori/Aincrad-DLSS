@echo off
rem Builds and runs the offline check of the start-up diagnostics (test\diag_test.cpp). Needs Visual Studio, like build.bat.
setlocal
cd /d "%~dp0.."
if not defined VCVARS for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
if not exist build\test mkdir build\test
cl /nologo /std:c++17 /O2 /MT /EHsc /W3 /DNDEBUG /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Ithird_party\reshade /Ithird_party\imgui ^
   test\diag_test.cpp src\diag.cpp /Fobuild\test\ /Fe:build\test\diag_test.exe /link d3d12.lib dxgi.lib user32.lib advapi32.lib || exit /b 1
build\test\diag_test.exe %*
exit /b %errorlevel%
