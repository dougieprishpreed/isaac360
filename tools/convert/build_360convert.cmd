@echo off
rem Builds 360convert.exe (tools/convert/360convert.py) with PyInstaller in its own virtual environment.
rem Output: the folder build\360convert\360convert (360convert.exe and its _internal folder): ship that folder whole.
rem Run from the repository root: cmd /c tools\convert\build_360convert.cmd
rem
rem Antivirus engines and browsers flagged the one-file build: PyInstaller's stock bootloader, shared with countless
rem other programs, unpacked an embedded Python into a temporary folder at every start. Now the bootloader is compiled
rem here from PyInstaller's sources (PYINSTALLER_COMPILE_BOOTLOADER, MSVC), the program is a folder (nothing unpacked),
rem it carries a version resource (360convert_version.txt), and nothing is packed with UPX.
setlocal
cd /d "%~dp0..\.."
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul
if errorlevel 1 exit /b 1
if not exist build\convert_venv\Scripts\python.exe (
    py -3 -m venv build\convert_venv || exit /b 1
    set PYINSTALLER_COMPILE_BOOTLOADER=1
    build\convert_venv\Scripts\python -m pip install --quiet --no-binary pyinstaller pyinstaller==6.22.3 || exit /b 1
)
call tools\convert\build_imgpack.cmd || exit /b 1
build\convert_venv\Scripts\python -m PyInstaller --noconfirm --clean --onedir --console --noupx --name 360convert ^
    --version-file "%CD%\tools\convert\360convert_version.txt" ^
    --paths tools --paths tools\recomp --paths tools\convert --hidden-import console_sfx --hidden-import stage_console ^
    --hidden-import image_pack --hidden-import archives --add-binary "%CD%\build\convert\imgpack.dll;." ^
    --distpath build\360convert --workpath build\360convert\work --specpath build\360convert\work ^
    tools\convert\360convert.py || exit /b 1
echo built build\360convert\360convert\360convert.exe (ship the build\360convert\360convert folder)
