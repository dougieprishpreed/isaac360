@echo off
rem Builds the 360convert folder (build\360convert\360convert): the official, signed Python from python.org running
rem the converter's sources (tools\convert\build_360convert.py says what goes in it). Ship that folder whole; players
rem run its 360convert.cmd.
rem Run from the repository root: cmd /c tools\convert\build_360convert.cmd
rem
rem Antivirus engines and browsers flagged the PyInstaller builds of 360convert.exe, one file or a folder, stock
rem bootloader or one compiled here (VirusTotal: DeepInstinct still, at 1 of 61): a new unsigned program. The folder now
rem holds no program of ours: python.exe and its DLLs carry the Python Software Foundation's signature.
rem Needs the 64-bit Python 3.13 from python.org (py -3.13) and the MSVC build tools (for imgpack.dll).
setlocal
cd /d "%~dp0..\.."
call tools\convert\build_imgpack.cmd || exit /b 1
py -3.13 tools\convert\build_360convert.py || exit /b 1
