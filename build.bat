@echo off
rem Rebuilds "Console View.exe". Needs Visual Studio 2022 with "Desktop development with C++".
setlocal
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build mkdir build
fxc /nologo /T vs_4_0 /E VSMain /O3 /Fh build\vs.h src\shaders.hlsl >nul || exit /b 1
fxc /nologo /T ps_4_0 /E PSConvert /O3 /Fh build\ps_convert.h src\shaders.hlsl >nul || exit /b 1
fxc /nologo /T ps_4_0 /E PSScale /O3 /Fh build\ps_scale.h src\shaders.hlsl >nul || exit /b 1
rc /nologo /fo build\app.res app.rc || exit /b 1
cl /nologo /MP /std:c++17 /O2 /W4 /MT /EHsc /utf-8 /DUNICODE /D_UNICODE /Ibuild /Fobuild\ src\*.cpp build\app.res /Fe"Console View.exe" ^
  /link /SUBSYSTEM:WINDOWS /MANIFEST:NO user32.lib gdi32.lib shell32.lib ole32.lib advapi32.lib dwmapi.lib avrt.lib d3d11.lib dxgi.lib d2d1.lib dwrite.lib mf.lib mfplat.lib mfreadwrite.lib mfuuid.lib uuid.lib strmiids.lib oleaut32.lib cfgmgr32.lib || exit /b 1
echo Built "Console View.exe"
