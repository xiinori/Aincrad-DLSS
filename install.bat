@echo off
rem Copies the add-on, its settings and the UE4SS companion script into the game.
rem Usage: install.bat ["path\to\Echoes of Aincrad"]
setlocal
cd /d "%~dp0"
set "GAME=%~1"
if "%GAME%"=="" set "GAME=%ProgramFiles(x86)%\Steam\steamapps\common\Echoes of Aincrad"
set "BIN=%GAME%\EchoesofAincrad\Binaries\Win64"
if not exist "%BIN%\EchoesofAincrad-Win64-Shipping.exe" (
  echo Game not found at "%GAME%". Pass the game folder as the first argument.
  exit /b 1
)
if not exist build\AincradDLSS.addon64 (
  echo build\AincradDLSS.addon64 is missing. Run build.bat first.
  exit /b 1
)
if exist "%BIN%\amdlss_dx12_dlss.addon64" (
  echo The AMDLSS add-on is installed in the game folder. Both would replace TSR, so move it out first.
  exit /b 1
)
copy /y build\AincradDLSS.addon64 "%BIN%\" >nul || exit /b 1
rem NVIDIA Streamline (frame generation) loads from Win64\streamline
if not exist "%BIN%\streamline" mkdir "%BIN%\streamline"
copy /y third_party\streamline\bin\sl.*.dll "%BIN%\streamline\" >nul || exit /b 1
if not exist "%BIN%\streamline\nvngx_dlssg.dll" copy /y third_party\streamline\bin\nvngx_dlssg.dll "%BIN%\streamline\" >nul
rem AMD FSR loads from Win64\fsr
if not exist "%BIN%\fsr" mkdir "%BIN%\fsr"
copy /y third_party\ffx\bin\*.dll "%BIN%\fsr\" >nul || exit /b 1
if not exist "%BIN%\AincradDLSS.ini" copy /y AincradDLSS.ini "%BIN%\" >nul
if exist "%BIN%\ue4ss\Mods" xcopy /e /i /y ue4ss\AincradDLSS "%BIN%\ue4ss\Mods\AincradDLSS" >nul
echo Installed into "%BIN%"
