# The Binding of Isaac Rebirth for the Xbox 360

`isaac360` lets you play **The Binding of Isaac Rebirth** on an **Xbox 360**. It runs the game's own program recompiled for the console's PowerPC CPU.

Nothing from the game is included here. You build the console files from your own Windows Steam copy of the game.

## What makes it different

**The PC game's own code, on the Xbox 360.** The Xbox 360 can't run x86 programs, and this isn't a remake or an emulator. Every function of the Windows game and its C++ library is translated ahead of time into C and compiled for the console's PowerPC CPU, and the game's Lua 5.3.3 is built from Lua's own source. The game then runs as itself: its rules, item effects, secrets and timing are the originals, not reimplementations.

**OpenGL on Vulkan on the Xbox 360.** The game draws with OpenGL, which the Xbox 360 never had. The port implements the OpenGL calls the game makes on top of Vulkan. That runs on the console's GPU through vulkan4xenon, an open Vulkan driver for the Xbox 360's Xenos GPU. The game's shaders are converted ahead of time (GLSL to SPIR-V, then to Xenos microcode), so the console needs no shader compiler while you play.

**Native 1080p.** On a console set to 1080p, the game comes out as a true 1920x1080 picture, not a 720p one stretched by the console. Each of the game's pixels is an exact 2x2 block, as the PC version shows it at 1920x1080. The display output of xsdk and vulkan4xenon is patched for this. The game's own Filter option smooths the picture as it does on the PC. A console set to 1080i or 480i gets the 1280x720 picture scaled to its output, as on 720p (not yet tried on a console).

## What you need

- An Xbox 360 that runs homebrew (such as with ABadAvatar) and has about 1.2 GB of free space.
- Your copy of **The Binding of Isaac: Rebirth** with Afterbirth, Afterbirth+ and Repentance, the Windows Steam version at **v1.9.7.17** (Repentance+). Other versions of `isaac-ng.exe` are not supported.
- A Windows PC to build on, with:
  - Visual Studio 2022 Build Tools, LLVM (clang-cl), CMake and Ninja;
  - Python 3 with a virtual environment in `tools/.venv` holding `iced-x86` and `pefile`;
  - WSL (or Linux) with the xsdk toolchain, vulkan4xenon and glslang built (see xsdk's `docs/GETTING_STARTED.md`).

## Building

Copy your game folder (the one with `isaac-ng.exe`, `Lua5.3.3r.dll` and `resources\`) to `game\` in this repository; it is only read. Then, from the repository root:

1. Rebase the two DLLs to the addresses the translation uses:

   ```powershell
   tools\.venv\Scripts\python tools\recomp\rebase.py game\Lua5.3.3r.dll 0x00D40000
   ```

   ```powershell
   tools\.venv\Scripts\python tools\recomp\rebase.py C:\Windows\SysWOW64\msvcp140.dll 0x00D80000
   ```

2. Analyse and translate the game's program (this takes 20 to 30 minutes):

   ```powershell
   tools\.venv\Scripts\python tools\recomp\analyze.py; tools\.venv\Scripts\python tools\recomp\translate.py
   ```

   Optionally check the analysis for code it may have missed (switch tables with entries left out, untranslated
   paths); its first section should report 0 tables:

   ```powershell
   tools\.venv\Scripts\python tools\recomp\audit_paths.py
   ```

   Then its Lua library:

   ```powershell
   $env:ISAAC360_IMAGE='build/recomp/dlls/lua5.3.3r.dll'; $env:ISAAC360_TAG='lua'; tools\.venv\Scripts\python tools\recomp\analyze.py; tools\.venv\Scripts\python tools\recomp\translate.py
   ```

   Then its C++ library, from the functions the game and its Lua library import, and clear the three settings again:

   ```powershell
   $env:ISAAC360_IMAGE='build/recomp/dlls/msvcp140.dll'; $env:ISAAC360_TAG='msvcp'; $env:ISAAC360_EXPORTS_FROM='game/isaac-ng.exe,build/recomp/dlls/lua5.3.3r.dll'; tools\.venv\Scripts\python tools\recomp\analyze.py; tools\.venv\Scripts\python tools\recomp\translate.py; Remove-Item Env:ISAAC360_IMAGE, Env:ISAAC360_TAG, Env:ISAAC360_EXPORTS_FROM
   ```

3. Convert the game's shaders, which are read from its archives and its program. This runs glslang in WSL: set `ISAAC360_WSL_DISTRO` to the name of your WSL distribution and `GLSLANG` to the glslang program inside it first.

   ```powershell
   tools\.venv\Scripts\python tools\recomp\shaders.py
   ```

4. Build `default.xex` in WSL, from the repository folder. The build applies the patches in `tools/xsdk/patches` (the 1920x1080 display, 1080i and 480i outputs) to the xsdk and vulkan4xenon checkouts and builds their libraries (`tools/xsdk/deps.sh`), so give it checkouts of its own, side by side. `XSDK_TOOLCHAIN` is where the xsdk toolchain is installed, `GLSLANG` the glslang program, and `ISAAC_XSDK_BUILD` a folder for the build's objects (by default `/opt/isaac360-xsdk/recomp`). It takes 30 to 60 minutes and writes `build/console/recomp/default.xex`.

   ```sh
   XSDK=/path/to/deps/xsdk VULKAN4XENON=/path/to/deps/vulkan4xenon XSDK_TOOLCHAIN=/path/to/toolchain GLSLANG=/path/to/glslang tools/xsdk/build_recomp.sh
   ```

## Preparing the game files

The console reads your game files from the USB drive, in a folder made by 360convert (the `360convert` folder from the releases, or built with `cmd /c tools\convert\build_360convert.cmd` into `build\360convert\360convert`). It runs on the official Python from python.org, which it carries in its `python` folder, so there is nothing to install:

1. Extract the `360convert` folder and run `360convert.cmd` in it (or drop `isaac-ng.exe` on it). It asks for `isaac-ng.exe` in your Steam game folder.
2. It makes an `isaac360` folder beside itself, or uses the one already there. It copies the game files the console needs and converts the four archives that hold sound effects for the console's memory. It decodes every game image once into `game\images.i360pak`, so images load ready to use on the console. It also prepares the two runtime libraries (`Lua5.3.3r.dll` from the game and `msvcp140.dll` from Windows). This takes a few minutes.
3. Copy your `default.xex` (and its `licenses` folder) into `isaac360`.
4. Copy the `isaac360` folder to your Xbox 360's drive, for example as `E:\Apps\isaac360`, and start `default.xex`.

The translation is made from the `msvcp140.dll` of the PC that built `default.xex`, and the console needs that same copy. Running 360convert on that PC takes care of it. To run it elsewhere, first put the `msvcp140.dll` from your build (`build\recomp\dlls`) in `isaac360\dlls`: 360convert keeps a DLL that is already there.

Never share the `isaac360` folder or `default.xex`: they are made from your copy of the game.

To try the same build on a PC first, `cmd /c tools\recomp\build_win.cmd` makes `build\recomp\isaac360_recomp.exe`.

## Mods

The game loads mods from `isaac360\game\mods`. Subscribe to a mod on the Steam Workshop and start the game on your PC once so Steam downloads it, then run 360convert again: it copies the mods in your Steam game folder's `mods` folder to `isaac360\game\mods`. You can also put a mod's folder (the one with `metadata.xml` in it) in `isaac360\game\mods` yourself and run 360convert again. The console's drive can't hold a `+` in a name, so 360convert writes `^` in its place; the game still sees `+`. Turn mods on and off in the game's Mods menu.

- Mods that need REPENTOGON can't run: REPENTOGON changes the PC program itself.
- Mods can't use shaders of their own: the console has no shader compiler.
- Each mod costs memory and time on the console, and a big one may slow the game down or run out of memory. External Item Descriptions takes about 14 MB.
- As on the PC, achievements stay off while mods are on until you have beaten Mom without mods.

## How it works

The tools in `tools/recomp` find every function in the game's program and its two libraries and write each one as C. That code is compiled for the console with the xsdk toolchain. The port answers what the game asks of Windows: files, threads, timers, OpenGL, OpenAL, XInput and Steam. The game's OpenGL drawing runs on the console's GPU through vulkan4xenon, and its shaders are converted ahead of time. Because the game's own code runs, gameplay is as on the PC.

## Acknowledgements

- xsdk and vulkan4xenon (xenosworks): the toolchain, the console runtime and the Vulkan driver, plus xost and its simulator.
- iced-x86 and pefile: instruction decoding and PE images.
- The Khronos OpenGL registry and Vulkan headers.
