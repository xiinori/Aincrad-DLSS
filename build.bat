@echo off
rem Builds AincradDLSS.addon64 with the Visual Studio C++ compiler (x64, static CRT).
rem "build.bat live" makes the test build that switches between DLSS and FSR frame generation live (not for release).
setlocal enabledelayedexpansion
cd /d "%~dp0"

if not exist third_party\ngx\lib\nvsdk_ngx_s.lib (
  echo NVIDIA's SDK files are missing. Run this first:  powershell -ExecutionPolicy Bypass -File get_dependencies.ps1
  exit /b 1
)
rem Visual Studio is found by itself. To use another one, set VCVARS to its vcvars64.bat first.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not defined VCVARS if exist "%VSWHERE%" (
  for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
  )
)
if not defined VCVARS (
  echo Could not find Visual Studio C++ tools ^(vcvars64.bat^). Install the "Desktop development with C++" workload, or set VCVARS to its path.
  exit /b 1
)

call "%VCVARS%" >nul || exit /b 1
if not exist build mkdir build
call build_prep_shader.bat || exit /b 1
set "EXTRA="
if /i "%~1"=="live" set "EXTRA=/DADLSS_LIVE_SWITCH"

cl /nologo /std:c++17 /O2 /MT /EHsc /W3 /GS /Zi /DNDEBUG /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS %EXTRA% ^
   /Ibuild\generated /Isrc /Ithird_party\reshade /Ithird_party\imgui /Ithird_party\ngx\include /Ithird_party\streamline\include ^
   src\main.cpp src\dlss.cpp src\fsr.cpp src\fsr_framegen.cpp src\swap_proxy.cpp src\tracking.cpp src\dxil.cpp src\config.cpp src\log.cpp src\overlay.cpp src\framegen.cpp src\hud.cpp src\diag.cpp ^
   /Fobuild\ /Fdbuild\vc_obj.pdb /FS /LD /Fe:build\AincradDLSS.addon64 ^
   /link /DEBUG /OPT:REF /OPT:ICF third_party\ngx\lib\nvsdk_ngx_s.lib d3d12.lib dxgi.lib user32.lib advapi32.lib
if errorlevel 1 (
  echo BUILD FAILED
  exit /b 1
)
echo.
echo Built build\AincradDLSS.addon64 %EXTRA%
