@echo off
setlocal
cd /d "%~dp0"
if not defined VCToolsInstallDir call "C:\BuildTools\VS2026\VC\Auxiliary\Build\vcvars64.bat" >nul
if not exist ..\build\native mkdir ..\build\native
if not exist ..\dist\ost\Native2 mkdir ..\dist\ost\Native2
cl /nologo /std:c++20 /O2 /EHsc /utf-8 /MT /W3 /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /Fo:..\build\native\sender2.obj main.cpp /Fe:..\dist\ost\Native2\OST-Compat.exe /link /MANIFEST:EMBED /SUBSYSTEM:WINDOWS /MANIFESTUAC:"level='asInvoker' uiAccess='false'" user32.lib gdi32.lib ole32.lib propsys.lib bcrypt.lib iphlpapi.lib shlwapi.lib avrt.lib uuid.lib ksuser.lib comctl32.lib shell32.lib advapi32.lib
if errorlevel 1 exit /b 1
cl /DOST_PURE /nologo /std:c++20 /O2 /EHsc /utf-8 /MT /W3 /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /Fo:..\build\native\sender2.obj main.cpp /Fe:..\dist\ost\Native2\OST-Native.exe /link /MANIFEST:EMBED /SUBSYSTEM:WINDOWS /MANIFESTUAC:"level='asInvoker' uiAccess='false'" user32.lib gdi32.lib ole32.lib propsys.lib bcrypt.lib iphlpapi.lib shlwapi.lib avrt.lib uuid.lib ksuser.lib comctl32.lib shell32.lib advapi32.lib
exit /b %errorlevel%
