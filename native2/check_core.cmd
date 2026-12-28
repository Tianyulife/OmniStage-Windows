@echo off
setlocal
cd /d "%~dp0.." || exit /b 1
set "COREKIT=%CD%\.deps\frida-native\core"
if not exist "%COREKIT%\frida-core.lib" (
  echo Missing Frida devkit. Run pwsh -NoProfile -File native2\gum\setup.ps1 first.
  exit /b 1
)
if not exist build\native mkdir build\native
if not defined VCToolsInstallDir call "C:\BuildTools\VS2026\VC\Auxiliary\Build\vcvars64.bat" >nul
cl /nologo /utf-8 /O2 /MT /EHsc /std:c++20 /I"%COREKIT%" native2\core_check.cpp /Fo:build\native\core_check.obj /Fe:build\native\core_check.exe /link /LIBPATH:"%COREKIT%" setupapi.lib cfgmgr32.lib || exit /b 1
dumpbin /dependents build\native\core_check.exe > build\native\core-imports.txt
findstr /i python build\native\core-imports.txt >nul && exit /b 2
build\native\core_check.exe
exit /b %errorlevel%


