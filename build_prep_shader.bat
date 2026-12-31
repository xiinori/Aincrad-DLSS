@echo off
rem Compile the prep shader instead of relying on an embedded header that may be stale.
rem Run after vcvars64.bat, or set DXC to the full path of the DirectX Shader Compiler.
setlocal
cd /d "%~dp0"
if not defined DXC if defined WindowsSdkVerBinPath if exist "%WindowsSdkVerBinPath%x64\dxc.exe" set "DXC=%WindowsSdkVerBinPath%x64\dxc.exe"
if not defined DXC (
  where dxc.exe >nul 2>nul || (
    echo DirectX Shader Compiler not found. Install the Windows 10/11 SDK with dxc.exe or set DXC to its full path.
    exit /b 1
  )
  set "DXC=dxc.exe"
)
if not exist build\generated mkdir build\generated
"%DXC%" -T cs_6_0 -E main -O3 -Qstrip_reflect -Fh build\generated\shader_prep.h -Vn g_shader_prep shaders\prep.hlsl || exit /b 1
exit /b 0
