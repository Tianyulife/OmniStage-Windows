@echo off
setlocal
cd /d "%~dp0"
if not defined VCToolsInstallDir (
  echo Run from an x64 MSVC developer command prompt.
  exit /b 1
)
if not exist relinked mkdir relinked
set "LIBS=user32.lib gdi32.lib ole32.lib propsys.lib bcrypt.lib iphlpapi.lib shlwapi.lib avrt.lib uuid.lib ksuser.lib comctl32.lib shell32.lib advapi32.lib ws2_32.lib dnsapi.lib secur32.lib crypt32.lib psapi.lib winmm.lib setupapi.lib"
link /NOLOGO /DLL /OUT:relinked\OST-Capture.dll objects\gum-agent.obj frida\gum\frida-gum.lib %LIBS%
if errorlevel 1 exit /b 1
link /NOLOGO /OUT:relinked\OST-GumSource.exe objects\gum-source.obj frida\core\frida-core.lib %LIBS%
if errorlevel 1 exit /b 1
echo Relinked capture components. Normal sender integrity checks bind all three files.
echo For a runnable modified package, extract source.zip, replace the verified devkits
echo as appropriate, and rebuild the DLL, controller and sender with regenerated hashes.
