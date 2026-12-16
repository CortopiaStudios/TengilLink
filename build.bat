@echo off
rem Builds the PC side into build\:
rem   tlrt_<stamp>.dll + tlrt.json   OpenXR runtime (a new DLL name each build, so a running Unity editor
rem                                  that still holds the previous one picks up the new one on the next Play)
rem   tlserver.exe                   server (asked to quit first if it is running)
rem   xrtest.exe                     test app that drives the runtime like Unity does
rem   nettest.exe                    fake headset client: HELLO, pongs, receives and saves the stream
rem Usage: build.bat [debug]
setlocal enabledelayedexpansion

set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat
set ROOT=%~dp0
set OUT=%ROOT%build

where cl >nul 2>nul || call "%VCVARS%" >nul 2>nul || exit /b 1
if not exist "%OUT%\obj" mkdir "%OUT%\obj"

set CFLAGS=/nologo /std:c++17 /W4 /WX /wd4201 /EHs-c- /GR- /Zi /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /I"%ROOT%third_party\openxr\include" /I"%ROOT%third_party\amf\include" /I"%ROOT%third_party\nvenc" /I"%ROOT%common"
if /i "%1"=="debug" (set CFLAGS=%CFLAGS% /Od /MTd) else (set CFLAGS=%CFLAGS% /O2 /MT)
set LFLAGS=/link /INCREMENTAL:NO /DEBUG

rem --- runtime ---
for /f %%t in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMddHHmmss"') do set STAMP=%%t
cl %CFLAGS% /LD /Fe"%OUT%\obj\tlrt.dll" /Fo"%OUT%\obj\\" /Fd"%OUT%\obj\tlrt_vc.pdb" "%ROOT%pc\runtime\rt_main.cpp" "%ROOT%pc\runtime\rt_session.cpp" "%ROOT%pc\runtime\rt_d3d12.cpp" "%ROOT%pc\runtime\rt_input.cpp" %LFLAGS% d3d12.lib dxgi.lib user32.lib || exit /b 1
for %%f in ("%OUT%\tlrt_*.dll" "%OUT%\tlrt_*.pdb") do del "%%f" >nul 2>nul
copy /y "%OUT%\obj\tlrt.dll" "%OUT%\tlrt_%STAMP%.dll" >nul || exit /b 1
copy /y "%OUT%\obj\tlrt.pdb" "%OUT%\tlrt_%STAMP%.pdb" >nul
powershell -NoProfile -Command "(Get-Content -Raw '%ROOT%pc\runtime\tlrt.json').Replace('./tlrt.dll', './tlrt_%STAMP%.dll') | Set-Content -NoNewline -Encoding ascii '%OUT%\tlrt.json'" || exit /b 1

rem --- server ---
if exist "%OUT%\tlserver.exe" "%OUT%\tlserver.exe" --quit
cl %CFLAGS% /Fe"%OUT%\tlserver.exe" /Fo"%OUT%\obj\\" /Fd"%OUT%\obj\tlserver_vc.pdb" "%ROOT%pc\server\server.cpp" "%ROOT%pc\server\srv_net.cpp" "%ROOT%pc\server\srv_encode.cpp" "%ROOT%pc\server\srv_nvenc.cpp" "%ROOT%pc\server\srv_adb.cpp" %LFLAGS% /SUBSYSTEM:WINDOWS d3d11.lib dxgi.lib user32.lib gdi32.lib ws2_32.lib iphlpapi.lib ole32.lib winmm.lib || exit /b 1

rem --- test app ---
cl %CFLAGS% /Fe"%OUT%\xrtest.exe" /Fo"%OUT%\obj\\" /Fd"%OUT%\obj\xrtest_vc.pdb" "%ROOT%tools\xrtest.cpp" %LFLAGS% d3d12.lib dxgi.lib || exit /b 1
cl %CFLAGS% /Fe"%OUT%\nettest.exe" /Fo"%OUT%\obj\\" /Fd"%OUT%\obj\nettest_vc.pdb" "%ROOT%tools\nettest.cpp" %LFLAGS% ws2_32.lib || exit /b 1

echo OK: %OUT% (runtime tlrt_%STAMP%.dll)
