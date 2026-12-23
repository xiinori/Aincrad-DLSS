@echo off
rem Runs the add-on's DLSS start-up against four folders: no nvngx_dlss.dll, in the wrong folder, a web page saved as the DLL, and a good one.
rem Usage: test\build_ngx_test.bat "path\to\nvngx_dlss.dll"
setlocal
cd /d "%~dp0.."
if not exist "%~1" (
  echo Pass the path of nvngx_dlss.dll.
  exit /b 1
)
if not defined VCVARS for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
if not exist build\test mkdir build\test
cl /nologo /std:c++17 /O2 /MT /EHsc /W3 /DNDEBUG /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Isrc /Ithird_party\reshade /Ithird_party\imgui /Ithird_party\ngx\include ^
   test\ngx_test.cpp src\diag.cpp src\fsr.cpp /Fobuild\test\ /Fe:build\test\ngx_test.exe /link third_party\ngx\lib\nvsdk_ngx_s.lib d3d12.lib dxgi.lib user32.lib advapi32.lib || exit /b 1
set "T=%CD%\build\test\ngx"
for %%d in (none wrong page good) do if not exist "%T%\%%d" mkdir "%T%\%%d"
if not exist "%T%\wrong\streamline" mkdir "%T%\wrong\streamline"
copy /y "%~1" "%T%\wrong\streamline\nvngx_dlss.dll" >nul
echo not a DLL> "%T%\page\nvngx_dlss.dll"
copy /y "%~1" "%T%\good\nvngx_dlss.dll" >nul
for %%d in (none wrong page good) do (
  echo.
  echo ==== %%d ====
  build\test\ngx_test.exe "%T%\%%d"
)
rmdir /s /q "%T%"
