@echo off
rem Builds build\convert\imgpack.dll (tools/convert/imgpack.cpp + src/recomp/lz.cpp), x64 for 360convert's Python.
rem Run from the repository root: cmd /c tools\convert\build_imgpack.cmd
rem
rem Built as Windows' own libraries are: Microsoft's compiler, the shared C runtime (the folder's python\ carries
rem vcruntime140.dll, signed, and Windows the rest), Control Flow Guard, and a version resource (imgpack.rc). Built with
rem clang-cl, the C runtime linked in and no version information, it was the one file DeepInstinct's machine learning
rem took for malware on VirusTotal (the 360convert folder without it: 0 of 67).
setlocal
cd /d "%~dp0..\.."
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul
if errorlevel 1 exit /b 1
if not exist build\convert mkdir build\convert
rc /nologo /fo build\convert\imgpack.res tools\convert\imgpack.rc >build\convert\imgpack_build.log 2>&1
if errorlevel 1 (
    type build\convert\imgpack_build.log
    exit /b 1
)
cl /nologo /O2 /EHsc /MD /guard:cf /LD tools\convert\imgpack.cpp src\recomp\lz.cpp build\convert\imgpack.res ^
    /Fobuild\convert\ /Febuild\convert\imgpack.dll /link /guard:cf /DYNAMICBASE /NXCOMPAT >>build\convert\imgpack_build.log 2>&1
if errorlevel 1 (
    type build\convert\imgpack_build.log
    exit /b 1
)
echo built build\convert\imgpack.dll
