@echo off
rem Builds build\convert\imgpack.dll (tools/convert/imgpack.cpp + src/recomp/lz.cpp), x64 for 360convert's Python.
rem Run from the repository root: cmd /c tools\convert\build_imgpack.cmd
setlocal
cd /d "%~dp0..\.."
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul
if errorlevel 1 exit /b 1
if not exist build\convert mkdir build\convert
set "CC=cl"
if exist "C:\Program Files\LLVM\bin\clang-cl.exe" set "CC=C:\Program Files\LLVM\bin\clang-cl.exe"
"%CC%" /nologo /O2 /EHsc /MT /LD tools\convert\imgpack.cpp src\recomp\lz.cpp /Fobuild\convert\ /Febuild\convert\imgpack.dll >build\convert\imgpack_build.log 2>&1
if errorlevel 1 (
    type build\convert\imgpack_build.log
    exit /b 1
)
echo built build\convert\imgpack.dll
