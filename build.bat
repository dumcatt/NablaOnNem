@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

if not exist "%~dp0build" mkdir "%~dp0build"
if not exist "%~dp0build\obj_bridge" mkdir "%~dp0build\obj_bridge"
if not exist "%~dp0build\obj_probe" mkdir "%~dp0build\obj_probe"

cl /nologo /O2 /MT /EHsc /W4 /std:c++17 /LD /I"%~dp0src" ^
    "%~dp0src\dllmain.cpp" "%~dp0src\hook.cpp" "%~dp0src\resolver.cpp" ^
    /Fe:"%~dp0build\nablaonnem.dll" /Fo:"%~dp0build\obj_bridge\\" /link /DLL
if errorlevel 1 exit /b 1

cl /nologo /O2 /MT /EHsc /W4 /std:c++17 /LD /I"%~dp0src" ^
    "%~dp0src\probe.cpp" "%~dp0src\hook.cpp" ^
    /Fe:"%~dp0build\nablaonnem_probe.dll" /Fo:"%~dp0build\obj_probe\\" /link /DLL
if errorlevel 1 exit /b 1

echo Build succeeded: %~dp0build\nablaonnem.dll, %~dp0build\nablaonnem_probe.dll
