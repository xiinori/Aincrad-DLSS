@echo off
rem Builds and runs the offline check of replacing the swap chain (test\swap_test.cpp). Needs Visual Studio, like build.bat.
setlocal
cd /d "%~dp0.."
if not defined VCVARS for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
if not exist build\test\fsr mkdir build\test\fsr
copy /y third_party\ffx\bin\*.dll build\test\fsr\ >nul || exit /b 1
cl /nologo /std:c++17 /O2 /MT /EHsc /W3 /DNDEBUG /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Ithird_party\reshade /Ithird_party\imgui ^
   test\swap_test.cpp src\fsr.cpp src\fsr_framegen.cpp src\swap_proxy.cpp /Fobuild\test\ /Fe:build\test\swap_test.exe /link d3d12.lib dxgi.lib user32.lib advapi32.lib || exit /b 1
build\test\swap_test.exe "%CD%\build\test"
exit /b %errorlevel%
