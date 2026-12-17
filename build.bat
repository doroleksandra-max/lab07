@chcp 65001 >nul
@echo off
rem Збирання EventHub (x64, MSVC, Release /O2)
setlocal
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
set CF=/nologo /std:c++17 /EHsc /O2 /W4 /utf-8
cl %CF% server.cpp /Fe:server.exe || exit /b 1
cl %CF% client.cpp /Fe:client.exe || exit /b 1
cl %CF% archive.cpp /Fe:archive.exe || exit /b 1
del *.obj
echo BUILD OK
