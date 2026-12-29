@echo off
setlocal
cd /d "%~dp0\..\.."
if not defined VCToolsInstallDir call "C:\BuildTools\VS2026\VC\Auxiliary\Build\vcvars64.bat" >nul
if not defined OST_OUTPUT set "OST_OUTPUT=dist\ost\Gum-NativePCM"
set "OUT=%OST_OUTPUT%"
if not exist "%OUT%" mkdir "%OUT%"
"%OUT%\OST-GumSource.exe" --preflight || exit /b 1
pwsh -NoProfile -Command "$h=(Get-FileHash ($env:OST_OUTPUT+'/OST-GumSource.exe')).Hash.ToLowerInvariant(); if(!(Get-Content build/native/gum_source_hash.hpp -Raw).Contains($h)){exit 1}" || exit /b 1
set "FLAGS=/nologo /std:c++20 /O2 /EHsc /utf-8 /MT /W3 /DOST_GUM /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /Ibuild\native"
set "LIBS=user32.lib gdi32.lib ole32.lib propsys.lib bcrypt.lib iphlpapi.lib shlwapi.lib avrt.lib uuid.lib ksuser.lib comctl32.lib shell32.lib advapi32.lib"
cl %FLAGS% /DOST_BATCH native2\main.cpp /Fo:build\native\gum-sender.obj /Fe:%OUT%\OST-Gum-Batch.exe /link /SUBSYSTEM:WINDOWS %LIBS%
exit /b %errorlevel%
