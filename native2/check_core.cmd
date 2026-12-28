@echo off
setlocal
cd /d "%~dp0..\build\frida-core-17.31.0" || exit /b 1
if not defined VCToolsInstallDir call "C:\BuildTools\VS2026\VC\Auxiliary\Build\vcvars64.bat" >nul
cl /nologo /utf-8 /O2 /MT /EHsc /std:c++20 /I. ..\..\native2\core_check.cpp /Fe:core_check.exe /link /LIBPATH:. setupapi.lib cfgmgr32.lib || exit /b 1
dumpbin /dependents core_check.exe > imports.txt
findstr /i python imports.txt >nul && exit /b 2
core_check.exe
exit /b %errorlevel%


