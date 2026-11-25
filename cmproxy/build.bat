@echo off
rem Builds the proxy with the Comfy Atmosphere parts as a 32-bit cmproxy.dll into out.   Usage: build.bat
rem cmproxy.cpp keeps its own flags; the Comfy files (comfy\, GPL-3.0, from aloofbit/comfyatmosphere) and the bridge
rem between them (comfy_bridge.cpp) are C++17 like upstream. Everything links into the one DLL.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsamd64_x86.bat" >nul
if errorlevel 1 exit /b 1
cd /d "%~dp0"
if not exist out mkdir out
if not exist out\comfy mkdir out\comfy
cl /nologo /c /MT /O2 /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS /Fo"out\\" cmproxy.cpp
if errorlevel 1 exit /b 1
cl /nologo /c /MT /O2 /EHsc /W3 /std:c++17 /permissive- /GS- /D_CRT_SECURE_NO_WARNINGS /DCMPROXY_HOST /I. /Icomfy /Fo"out\comfy\\" comfy\*.cpp comfy_bridge.cpp wvr_cvars.cpp
if errorlevel 1 exit /b 1
rem The WoWVanillaRemastered addon (addon\) goes into the DLL as resources; the DLL writes it into the game (cm-369).
rc /nologo /fo out\addon.res addon.rc
if errorlevel 1 exit /b 1
link /nologo /DLL /DEF:cmproxy.def /OUT:out\cmproxy.dll /IMPLIB:out\cmproxy.lib /MAP:out\cmproxy.map out\cmproxy.obj out\comfy\*.obj out\addon.res user32.lib gdi32.lib kernel32.lib
exit /b %errorlevel%
