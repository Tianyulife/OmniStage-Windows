@echo off
setlocal
cd /d "%~dp0\..\.."
if not defined VCToolsInstallDir call "C:\BuildTools\VS2026\VC\Auxiliary\Build\vcvars64.bat" >nul
if not exist build\native mkdir build\native
cl /nologo /std:c++20 /O2 /EHsc /utf-8 /MT /W3 /DUNICODE /D_UNICODE tools\audio\loopback_fingerprint.cpp /Fo:build\native\loopback-fingerprint.obj /Fe:build\native\loopback-fingerprint.exe /link user32.lib ole32.lib propsys.lib bcrypt.lib avrt.lib uuid.lib ksuser.lib advapi32.lib
exit /b %errorlevel%
