@echo off
rem Builds the PC side: build\tlrt.dll, build\tlrt.json, build\tlserver.exe.
rem Usage: build.bat [debug]
setlocal

set VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat
set ROOT=%~dp0
set OUT=%ROOT%build

where cl >nul 2>nul || call "%VCVARS%" >nul || exit /b 1
if not exist "%OUT%" mkdir "%OUT%"

set CFLAGS=/nologo /std:c++17 /W4 /WX /EHs-c- /GR- /Zi /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /I"%ROOT%third_party\openxr\include" /I"%ROOT%third_party\amf\include" /I"%ROOT%common"
if /i "%1"=="debug" (set CFLAGS=%CFLAGS% /Od /MTd) else (set CFLAGS=%CFLAGS% /O2 /MT)

cl %CFLAGS% /LD /Fe"%OUT%\tlrt.dll" /Fo"%OUT%\\" /Fd"%OUT%\tlrt_vc.pdb" "%ROOT%pc\runtime\runtime.cpp" /link /INCREMENTAL:NO || exit /b 1
copy /y "%ROOT%pc\runtime\tlrt.json" "%OUT%\tlrt.json" >nul || exit /b 1

cl %CFLAGS% /Fe"%OUT%\tlserver.exe" /Fo"%OUT%\\" /Fd"%OUT%\tlserver_vc.pdb" "%ROOT%pc\server\server.cpp" /link /INCREMENTAL:NO || exit /b 1

echo OK: %OUT%
