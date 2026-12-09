@echo off
rem MSVC build of the dinput8.dll proxy -> copy next to TekkenGame-Win64-Shipping.exe
rem   build.bat                 release (quiet log, overlay, seamless rematch)
rem   build.bat research        same + full game trace / match-loop / UE probes in rematch_mod.log
rem   build.bat smoke <exe>     build smoke.exe and run it against TekkenGame-Win64-Shipping.exe
rem MSVC, not MinGW: Defender's ML flagged the static MinGW DLL as Trojan:Win32/Wacatac.B!ml (see README).
setlocal
where cl >nul 2>nul || call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
where cl >nul 2>nul || (echo ERROR: MSVC not found, install VS 2022 Build Tools ^(C++^) & exit /b 1)
if not exist obj mkdir obj
set CFLAGS=/nologo /O2 /MT /GS /W3 /EHs-c- /GR- /utf-8 /D_CRT_SECURE_NO_WARNINGS /I. /Iimgui /DIMGUI_USER_CONFIG=\"imgui_user_config.h\"
set IMGUI=imgui\imgui.cpp imgui\imgui_draw.cpp imgui\imgui_tables.cpp imgui\imgui_widgets.cpp imgui\imgui_impl_dx11.cpp imgui\imgui_impl_win32.cpp
set LIBS=d3d11.lib dxgi.lib d3dcompiler.lib dwmapi.lib gdi32.lib user32.lib

if /i "%1"=="smoke" goto smoke
set DEFS=
if /i "%1"=="research" set DEFS=/DRESEARCH=1
rc /nologo /fo obj\dinput8.res dinput8.rc || exit /b 1
cl %CFLAGS% %DEFS% dinput8.cpp %IMGUI% obj\dinput8.res /Fo:obj\ /LD /Fe:dinput8.dll /link /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /IMPLIB:obj\dinput8.lib %LIBS% >nul || exit /b 1
rem Injection-style imports (OpenProcess, Get/SetThreadContext, ...) are what AV ML keys on. Fail if any appear.
rem (research builds are exempt: the UE probe reads memory through ReadProcessMemory)
if /i not "%1"=="research" dumpbin /nologo /imports dinput8.dll | findstr /i "OpenProcess ThreadContext SuspendThread ProcessMemory" && (echo ERROR: injection-style imports in dinput8.dll & exit /b 1)
echo built dinput8.dll %1
exit /b 0

:smoke
cl %CFLAGS% /w smoke.cpp %IMGUI% /Fo:obj\ /Fe:obj\smoke.exe /link %LIBS% >nul || exit /b 1
cd obj
.\smoke.exe %2
