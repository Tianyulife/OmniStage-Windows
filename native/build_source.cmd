@echo off
setlocal
cd /d "%~dp0"
if not defined VCToolsInstallDir call "C:\BuildTools\VS2026\VC\Auxiliary\Build\vcvars64.bat" >nul
if not exist ..\build\native mkdir ..\build\native
if not exist ..\dist\ost mkdir ..\dist\ost
for /f "delims=" %%i in ('python -c "import sys;print(sys.base_prefix)"') do set "PYROOT=%%i"
cl /nologo /std:c++20 /O2 /MD /EHsc /utf-8 /LD /W3 /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /I"%PYROOT%\include" /Fo:..\build\native\ingress.obj ingress.cpp /Fe:ost_ingress.pyd /link /LIBPATH:"%PYROOT%\libs" /IMPLIB:..\build\native\ost_ingress.lib ole32.lib ksuser.lib uuid.lib bcrypt.lib avrt.lib
if errorlevel 1 exit /b 1
python -B package.py
