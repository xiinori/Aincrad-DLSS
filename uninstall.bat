@echo off
setlocal
set "GAME=%~1"
if "%GAME%"=="" set "GAME=%ProgramFiles(x86)%\Steam\steamapps\common\Echoes of Aincrad"
set "BIN=%GAME%\EchoesofAincrad\Binaries\Win64"
del /q "%BIN%\AincradDLSS.addon64" 2>nul
del /q "%BIN%\AincradDLSS.log" "%BIN%\AincradDLSS.runtime.txt" "%BIN%\AincradDLSS.script.txt" 2>nul
if exist "%BIN%\fsr" rmdir /s /q "%BIN%\fsr"
if exist "%BIN%\streamline" rmdir /s /q "%BIN%\streamline"
if exist "%BIN%\ue4ss\Mods\AincradDLSS" rmdir /s /q "%BIN%\ue4ss\Mods\AincradDLSS"
echo Removed Aincrad DLSS (AincradDLSS.ini kept).
