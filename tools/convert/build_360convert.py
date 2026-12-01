"""build_360convert: the 360convert folder players run, the official signed Python beside the converter's sources.

    build/360convert/360convert/
      360convert.cmd    what players run: double-click it, or drop isaac-ng.exe on it (the isaac360 folder is made
                        beside it)
      python/           the Python that runs this script, laid out as python.org's embeddable package: python.exe,
                        python3XY.dll, python3.dll, the C runtime, the extension modules the converter uses, the
                        standard library compiled into python3XY.zip, python3XY._pth (its paths; no installed Python,
                        PYTHONPATH or user folder is looked at) and Python's LICENSE.txt
      app/              360convert.py, image_pack.py, console_sfx.py, archives.py, stage_console.py, imgpack.dll and
                        the C++ library it uses (msvcp140.dll, x64, Microsoft's redistributable copy from Visual Studio)

Antivirus engines and browsers flagged every PyInstaller build of 360convert.exe (VirusTotal, Chrome): a new,
unsigned program, whatever its bootloader. Now no program of ours is in the folder: python.exe, its DLLs and
modules carry the Python Software Foundation's signature and the C runtimes Microsoft's, files antivirus engines see
everywhere; imgpack.dll (tools/convert/imgpack.cpp) is the one binary built here. With it the folder was still
DeepInstinct's 1 of 57 on VirusTotal (without it 0 of 67), so it is built as Windows' own libraries are
(build_imgpack.cmd: Microsoft's compiler, the shared C runtime, Control Flow Guard, a version resource).

    py -3.13 tools\\convert\\build_360convert.py      (tools\\convert\\build_360convert.cmd builds imgpack.dll first)
"""
import os
import py_compile
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(ROOT, 'build', '360convert', '360convert')
TAG = 'python%d%d' % sys.version_info[:2]

# The converter's own modules, and what they import beyond the core (checked by the smoke test below)
APP = [os.path.join('tools', 'convert', '360convert.py'), os.path.join('tools', 'convert', 'image_pack.py'),
       os.path.join('tools', 'recomp', 'console_sfx.py'), os.path.join('tools', 'recomp', 'archives.py'),
       os.path.join('tools', 'stage_console.py')]
IMGPACK = os.path.join(ROOT, 'build', 'convert', 'imgpack.dll')
VS_REDIST = r'C:\Program Files (x86)\Microsoft Visual Studio\2022'


def redist_msvcp():
    """The newest x64 msvcp140.dll of Visual Studio's redistributable (signed by Microsoft, made to ship beside a
    program): imgpack.dll's C++ library, which a PC may not have."""
    found = []
    for edition in os.listdir(VS_REDIST) if os.path.isdir(VS_REDIST) else []:
        base = os.path.join(VS_REDIST, edition, 'VC', 'Redist', 'MSVC')
        for version in os.listdir(base) if os.path.isdir(base) else []:
            path = os.path.join(base, version, 'x64', 'Microsoft.VC143.CRT', 'msvcp140.dll')
            if os.path.isfile(path):
                found.append((tuple(int(x) for x in version.split('.') if x.isdigit()), path))
    if not found:
        raise SystemExit('build_360convert: no x64 msvcp140.dll in the VC\\Redist folder of Visual Studio 2022')
    return max(found)[1]


# Python's own files: the program, its DLLs, and the extension modules the converter's imports reach (ctypes for the
# file dialog and imgpack.dll, _queue for the image pack's thread pool; hashlib's digests are built into the DLL)
CORE = ['python.exe', TAG + '.dll', 'python3.dll', 'vcruntime140.dll', 'vcruntime140_1.dll', 'LICENSE.txt']
EXTENSIONS = ['_ctypes.pyd', 'libffi-8.dll', '_queue.pyd', 'select.pyd', 'unicodedata.pyd', '_bz2.pyd', '_lzma.pyd']
# standard library folders no converter run uses (the embeddable package leaves out the same, and the tests)
SKIP_DIRS = {'site-packages', 'test', 'tests', 'idle_test', 'idlelib', 'tkinter', 'turtledemo', 'ensurepip', 'venv',
             '__pycache__', 'pydoc_data', '__phello__'}


def stdlib_zip(lib, dst):
    """The standard library's modules compiled (sourceless .pyc, as in the embeddable package) into dst."""
    count = 0
    tmp = tempfile.mkdtemp()
    try:
        with zipfile.ZipFile(dst, 'w', zipfile.ZIP_DEFLATED) as z:
            for dirpath, dirnames, filenames in os.walk(lib):
                dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
                for name in sorted(filenames):
                    if not name.endswith('.py'):
                        continue
                    src = os.path.join(dirpath, name)
                    rel = os.path.relpath(src, lib).replace(os.sep, '/')
                    pyc = os.path.join(tmp, 'm.pyc')
                    try:
                        py_compile.compile(src, cfile=pyc, dfile=rel, doraise=True,
                                           invalidation_mode=py_compile.PycInvalidationMode.UNCHECKED_HASH)
                    except py_compile.PyCompileError:
                        continue                    # a file meant not to compile (none outside the tests)
                    z.write(pyc, rel[:-3] + '.pyc')
                    count += 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return count


def main():
    base = sys.base_prefix
    if os.name != 'nt' or sys.maxsize <= 2 ** 32:
        raise SystemExit('build_360convert: a 64-bit Windows Python from python.org runs this')
    if not os.path.isfile(IMGPACK):
        raise SystemExit('missing %s: run tools\\convert\\build_imgpack.cmd' % IMGPACK)
    if os.path.isdir(os.path.dirname(OUT)):
        shutil.rmtree(os.path.dirname(OUT))
    py = os.path.join(OUT, 'python')
    app = os.path.join(OUT, 'app')
    os.makedirs(py)
    os.makedirs(app)
    for name in CORE:
        shutil.copy2(os.path.join(base, name), py)
    for name in EXTENSIONS:
        shutil.copy2(os.path.join(base, 'DLLs', name), py)
    modules = stdlib_zip(os.path.join(base, 'Lib'), os.path.join(py, TAG + '.zip'))
    with open(os.path.join(py, TAG + '._pth'), 'w', newline='\r\n') as f:
        f.write('%s.zip\n.\n..\\app\n' % TAG)
    for rel in APP:
        shutil.copy2(os.path.join(ROOT, rel), app)
    shutil.copy2(IMGPACK, app)
    shutil.copy2(redist_msvcp(), app)
    with open(os.path.join(OUT, '360convert.cmd'), 'w', newline='\r\n') as f:
        f.write('@echo off\n'
                'rem 360convert: prepares your game files for the isaac360 Xbox 360 port. It runs app\\360convert.py on\n'
                'rem the official Python in python\\ (signed by the Python Software Foundation), and makes the isaac360\n'
                'rem folder beside this file. Double-click it, or drop isaac-ng.exe on it.\n'
                'cd /d "%~dp0"\n'
                '"%~dp0python\\python.exe" "%~dp0app\\360convert.py" %*\n')
    # the folder's Python looks only inside the folder, and finds everything the converter imports (the converter's
    # modules then add the repository's tools folders to the path, which are not there: no matter)
    probe = ('import sys;'
             'assert all(p.lower().startswith(sys.argv[1].lower()) for p in sys.path), sys.path;'
             'import ctypes, hashlib, concurrent.futures, zlib, shutil, argparse, io, glob, struct, threading;'
             'import console_sfx, image_pack, stage_console, archives;'
             'hashlib.md5(b"x").hexdigest(); hashlib.sha1(b"x").hexdigest();'
             'concurrent.futures.ThreadPoolExecutor(2).submit(len, "ab").result();'
             'assert image_pack.helper()._name.lower().startswith(sys.argv[1].lower());'
             'print("probe ok", sys.version.split()[0])')
    env = dict(os.environ, PYTHONPATH='', PYTHONHOME='')
    r = subprocess.run([os.path.join(py, 'python.exe'), '-c', probe, OUT], cwd=app, env=env,
                       capture_output=True, text=True)
    if r.returncode:
        raise SystemExit('build_360convert: the folder\'s Python failed its probe:\n%s%s' % (r.stdout, r.stderr))
    size = sum(os.path.getsize(os.path.join(d, n)) for d, _, ns in os.walk(OUT) for n in ns)
    print('%s (%d standard library modules, %.1f MB in all)' % (r.stdout.strip(), modules, size / 1048576.0))
    print('built %s (ship that folder whole; players run 360convert.cmd)' % OUT)


if __name__ == '__main__':
    main()
