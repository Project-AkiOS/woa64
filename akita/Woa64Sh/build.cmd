@echo off
rem Woa64Sh.exe for ARM64 with Visual Studio 2017 (no C runtime): build.cmd [output folder]
setlocal
set VS=C:\Program Files (x86)\Microsoft Visual Studio\2017\Community
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64_arm64 10.0.16299.0 >nul || exit /b 1
set OUT=%~1
if "%OUT%"=="" set OUT=%~dp0build
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /W4 /WX /O1 /GS- /Zl /c /Fo"%OUT%\Woa64Sh.obj" "%~dp0Woa64Sh.c" || exit /b 1
link /nologo /NODEFAULTLIB /ENTRY:Entry /SUBSYSTEM:CONSOLE /OUT:"%OUT%\Woa64Sh.exe" "%OUT%\Woa64Sh.obj" kernel32.lib advapi32.lib || exit /b 1
