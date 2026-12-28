@echo off
setlocal
cd /d "%~dp0\..\.."
if not defined VCToolsInstallDir call "C:\BuildTools\VS2026\VC\Auxiliary\Build\vcvars64.bat" >nul
set "GUMKIT=%CD%\.deps\frida-native\gum"
set "COREKIT=%CD%\.deps\frida-native\core"
if not exist "%GUMKIT%\frida-gum.lib" (echo Missing Frida 17.31.0 gum x64 devkit in %GUMKIT% & exit /b 1)
if not exist "%COREKIT%\frida-core.lib" (echo Missing Frida 17.31.0 core x64 devkit in %COREKIT% & exit /b 1)
if not exist build\native mkdir build\native
if not exist dist\ost\Gum-Optimized mkdir dist\ost\Gum-Optimized
pwsh -NoProfile -ExecutionPolicy Bypass -File native2\gum\prepare.ps1
if errorlevel 1 exit /b 1
set "COMMON=/nologo /std:c++20 /O2 /EHsc /utf-8 /MT /W3 /DOST_GUM /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /Ibuild\native"
set "LIBS=user32.lib gdi32.lib ole32.lib propsys.lib bcrypt.lib iphlpapi.lib shlwapi.lib avrt.lib uuid.lib ksuser.lib comctl32.lib shell32.lib advapi32.lib ws2_32.lib dnsapi.lib secur32.lib crypt32.lib psapi.lib winmm.lib setupapi.lib"
cl %COMMON% native2\gum\perf_test.cpp /Fo:build\native\gum-perf.obj /Fe:build\native\gum-perf.exe /link %LIBS%
if errorlevel 1 exit /b 1
build\native\gum-perf.exe
if errorlevel 1 exit /b 1
cl %COMMON% /Od /I"%GUMKIT%" native2\gum\tests.cpp /Fo:build\native\gum-tests.obj /Fe:build\native\gum-tests.exe /link /INCREMENTAL:NO "%GUMKIT%\frida-gum.lib" %LIBS%
if errorlevel 1 exit /b 1
build\native\gum-tests.exe
if errorlevel 1 exit /b 1
cl %COMMON% /I"%GUMKIT%" /LD native2\gum\agent.cpp /Fo:build\native\gum-agent.obj /Fe:dist\ost\Gum-Optimized\OST-Capture.dll /link /INCREMENTAL:NO /IMPLIB:build\native\gum-agent.lib "%GUMKIT%\frida-gum.lib" %LIBS%
if errorlevel 1 exit /b 1
cl %COMMON% /I"%COREKIT%" native2\gum\inject_test.cpp /Fo:build\native\gum-inject-test.obj /Fe:build\native\gum-inject-test.exe /link /INCREMENTAL:NO "%COREKIT%\frida-core.lib" %LIBS%
if errorlevel 1 exit /b 1
build\native\gum-inject-test.exe dist\ost\Gum-Optimized\OST-Capture.dll
if errorlevel 1 exit /b 1
pwsh -NoProfile -Command "$h=(Get-FileHash dist/ost/Gum-Optimized/OST-Capture.dll -Algorithm SHA256).Hash.ToLowerInvariant();[IO.File]::WriteAllText('build/native/gum_hash.hpp','#define GUM_DLL_SHA256 '+[char]34+$h+[char]34)"
if errorlevel 1 exit /b 1
cl %COMMON% /I"%COREKIT%" native2\gum\source.cpp /Fo:build\native\gum-source.obj /Fe:dist\ost\Gum-Optimized\OST-GumSource.exe /link /INCREMENTAL:NO /IMPLIB:build\native\gum-source.lib "%COREKIT%\frida-core.lib" %LIBS%
if errorlevel 1 exit /b 1
pwsh -NoProfile -Command "$h=(Get-FileHash dist/ost/Gum-Optimized/OST-GumSource.exe -Algorithm SHA256).Hash.ToLowerInvariant();[IO.File]::WriteAllText('build/native/gum_source_hash.hpp','#define SOURCE_SHA256 '+[char]34+$h+[char]34)"
if errorlevel 1 exit /b 1
cl %COMMON% /DOST_GUM native2\main.cpp /Fo:build\native\gum-sender.obj /Fe:dist\ost\Gum-Optimized\OST-Gum.exe /link /MANIFEST:EMBED /SUBSYSTEM:WINDOWS /MANIFESTUAC:"level='asInvoker' uiAccess='false'" %LIBS%
exit /b %errorlevel%
