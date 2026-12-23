@echo off
rem Does DLSS upscaling start after Streamline (test\ngx_streamline_test.cpp)? Usage: test\build_ngx_streamline_test.bat "path\to\nvngx_dlss.dll"
setlocal
cd /d "%~dp0.."
if not exist "%~1" (
  echo Pass the path of nvngx_dlss.dll.
  exit /b 1
)
if not defined VCVARS for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
set "T=%CD%\build\test\ngxsl"
if not exist "%T%\win64\streamline" mkdir "%T%\win64\streamline"
cl /nologo /std:c++17 /O2 /MT /EHsc /W3 /DNDEBUG /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Isrc /Ithird_party\reshade /Ithird_party\imgui /Ithird_party\ngx\include /Ithird_party\streamline\include ^
   test\ngx_streamline_test.cpp src\diag.cpp src\fsr.cpp /Fo"%T%\\" /Fe:"%T%\ngx_streamline_test.exe" /link third_party\ngx\lib\nvsdk_ngx_s.lib d3d12.lib dxgi.lib user32.lib advapi32.lib || exit /b 1
copy /y third_party\streamline\bin\*.dll "%T%\win64\streamline\" >nul
copy /y "%~1" "%T%\win64\nvngx_dlss.dll" >nul
rem The same with nvngx_dlss.dll only in the streamline folder, and nowhere
if not exist "%T%\win64sl\streamline" mkdir "%T%\win64sl\streamline"
copy /y third_party\streamline\bin\*.dll "%T%\win64sl\streamline\" >nul
copy /y "%~1" "%T%\win64sl\streamline\nvngx_dlss.dll" >nul
if not exist "%T%\win64no\streamline" mkdir "%T%\win64no\streamline"
copy /y third_party\streamline\bin\*.dll "%T%\win64no\streamline\" >nul
for %%m in (none old new) do (
  echo.
  echo ==== %%m ====
  "%T%\ngx_streamline_test.exe" "%T%\win64" %%m
)
rem Again with an empty ProgramData, in case NVIDIA's software then doesn't find its own DLSS copies (as on a PC without them)
if not exist "%T%\data" mkdir "%T%\data"
set "ProgramData=%T%\data"
set "ALLUSERSPROFILE=%T%\data"
for %%m in (none old new) do (
  echo.
  echo ==== %%m, empty ProgramData ====
  "%T%\ngx_streamline_test.exe" "%T%\win64" %%m
)
for %%d in (win64sl win64no) do for %%m in (none new) do (
  echo.
  echo ==== %%d, %%m, empty ProgramData ====
  "%T%\ngx_streamline_test.exe" "%T%\%%d" %%m
)
