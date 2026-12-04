"""Stages the console build of the recompiled game (docs/RECOMP_PLAN.md) in one folder for the USB drive.

The console runs the user's own isaac-ng.exe, recompiled: it needs the game's files beside the XEX as the PC
version has them, with the archives that hold sound effects replaced by the console's copies (each effect's
samples moved to sfx.pcm and read when it plays, tools/recomp/console_sfx.py; the console has 512 MB for
everything), and the game's runtime DLLs rebased (tools/recomp/rebase.py). Layout:
  default.xex            the game (tools/xsdk/build_recomp.sh)
  game/isaac-ng.exe      the game's image (its data sections are read at start-up)
  game/resources/...     resources/packed/*.a (four converted), packed/sfx.pcm and resources/scripts/
  game/images.i360pak    the prepared image pack: every RGBA PNG decoded as the game decodes it, packed as the
                         runtime packs a texture (tools/convert/image_pack.py; made again when an archive is newer)
  dlls/                  lua5.3.3r.dll and msvcp140.dll, rebased
  save/                  the game's saves and anything it writes beside itself
  isaac360_args.txt        options (--mem MB: the guest address space; NAME=value: a setting the PC takes from
                         the environment, e.g. ISAAC360_SHOTS=600,1200 for screenshots beside the XEX)

    py -3 tools/stage_console.py [--xex build/console/recomp/default.xex] [--out build/console/isaac360]
                                 [--ending-test] [--effects-test] [--room-test] [--targeted-test] [--stress-test]
                                 [--release-args] [--no-game] [--mod FOLDER ...]

--mod copies a mod's folder to game/mods with '+' in its names as '^' (the console's drives refuse '+'; the runtime
gives the game '+' back); staging stops if game/mods holds a name with '+'.

--ending-test adds tools/ending_test.lua (the player takes no damage) and --effects-test tools/effects_test.lua (each
new run starts with a tour of the screen effects), --room-test tools/room_test.lua (a new run on Hard visits the
Depths' room 420 three times: as it is, without its Nulls, without its fireplaces too; then large rooms of Downpour,
Dross, the Burning Basement and the Flooded Caves, and a room of Gapers with a pill's bloom, Mama Mega!, Retro Vision
and Wavy Cap), --targeted-test tools/targeted_test.lua (a new run on Hard, restarted on the seed GXX8 62M6, plays
itself for ~8 minutes: Exits and Continues where a room's top wall went missing, Downpour's boss, Hush's later phases,
mass deaths, then the title screen), --stress-test tools/stress_test.lua (a new run, Normal or Hard, on the same
seed: ~9 minutes of the builds and rooms veteran players find slow, lasers, tear storms, splitting tears, bombs,
familiars, crowded rooms, Downpour's rain, crowds, fireplaces and boss, the Secret Exit, mass death, Mom's and Mom's
Heart's deaths, each 10 s with its own audit line, samples, GPU trace and picture, then the ending's video and the
credits; isaac360_args.txt gets --save save_stress, a fresh save of its own, and ISAAC360_PROFILE=room) to an
overlay copy of the game's resources/scripts/main.lua in save/overlay (the stress test's in save_stress/overlay);
staging without any removes that copy. --targeted-test also adds the line ISAAC360_TRACE_LOADS=40 to isaac360_args.txt
(each Continue's load frame's passes and draws in the log), which staging without it takes out, as it does the old
ISAAC360_SHOT_TARGETS=rooms (the rooms' targets' pictures held a frame ~2.5 s on the console), ISAAC360_PROFILE=slow
(it replaced the first line's room profiles with the slow frames' alone) and ISAAC360_ALLOC_SITES=1.
Players get the same folder from tools/convert/360convert.py (the 360convert folder's 360convert.cmd) and their own
default.xex.

Copy the output folder to the console's drive and start default.xex from the dashboard of a console that runs
homebrew (such as with ABadAvatar). Never share the output: it is made from your copy of the game.
"""
import argparse
import os
import shutil
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'convert'))
GAME = os.path.join(ROOT, 'game')
CONVERTED = os.path.join(ROOT, 'build', 'console_data')
DLLS = os.path.join(ROOT, 'build', 'recomp', 'dlls')
CONVERTED_ARCHIVES = ['sfx.a', 'afterbirth.a', 'afterbirthp.a', 'repentance.a']


FATX_NAME_MAX = 42


def fatx_long_names(out):
    """The staged folder's names over 42 characters: the console's own hard drive (FATX) holds no longer one, so a
    folder that runs from a FAT32 USB drive could not be copied there (Cuphead360 issue #2)."""
    long = []
    for root, dirs, files in os.walk(out):
        for name in dirs + files:
            if len(name) > FATX_NAME_MAX:
                long.append(os.path.relpath(os.path.join(root, name), out))
    return long


def copy_if_changed(src, dst):
    if os.path.isfile(dst) and os.path.getsize(dst) == os.path.getsize(src) and \
            int(os.path.getmtime(dst)) >= int(os.path.getmtime(src)):
        return False
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)
    return True


def console_name(name):
    """A name as the console's drive holds it: '^' for '+', which the console's drives refuse (the runtime gives the
    game '+' back, src/recomp/runtime.cpp saved_name). Mods have such names: EID requires descriptions/ab+/."""
    return name.replace('+', '^')


def copy_mod(src, mods):
    """The mod folder src into the mods folder mods (game/mods), each name a console name: (files, copied, bytes)."""
    dst = os.path.join(mods, console_name(os.path.basename(os.path.normpath(src))))
    files = copied = total = 0
    for folder, _, names in os.walk(src):
        rel = os.path.relpath(folder, src)
        for n in names:
            path = os.path.join(folder, n)
            out = os.path.join(dst, console_name(rel) if rel != '.' else '', console_name(n))
            files += 1
            total += os.path.getsize(path)
            copied += copy_if_changed(path, out)
    return files, copied, total


def plus_names(mods):
    """Names under mods (game/mods) with a '+', which the console can't open: mods put there by hand."""
    found = []
    for folder, dirs, names in os.walk(mods):
        found += [os.path.relpath(os.path.join(folder, n), mods) for n in dirs + names if '+' in n]
    return found


def stage_game(out):
    """The files the game reads: its image and resources/ (with the converted archives)."""
    files = [('isaac-ng.exe', os.path.join(GAME, 'isaac-ng.exe'))]
    for folder, _, names in os.walk(os.path.join(GAME, 'resources')):
        for n in names:
            path = os.path.join(folder, n)
            rel = os.path.relpath(path, GAME).replace('\\', '/')
            files.append((rel, path))
    # the effects' samples, which the converted archives refer to (console_sfx.py)
    files.append(('resources/packed/sfx.pcm', os.path.join(CONVERTED, 'resources', 'packed', 'sfx.pcm')))
    copied = total = 0
    for rel, path in files:
        if rel.startswith('resources/packed/') and os.path.basename(rel) in CONVERTED_ARCHIVES:
            path = os.path.join(CONVERTED, rel)
            if not os.path.isfile(path):
                raise SystemExit('missing %s: run tools/recomp/console_sfx.py' % path)
        total += os.path.getsize(path)
        copied += copy_if_changed(path, os.path.join(out, 'game', rel))
    return len(files), copied, total


def stage_image_pack(out):
    """game/images.i360pak, made from the archives the console reads (the game's, the converted ones over them) when
    there is none of this generator's version newer than them."""
    import image_pack
    folders = [os.path.join(GAME, 'resources', 'packed'), os.path.join(CONVERTED, 'resources', 'packed')]
    pack = os.path.join(CONVERTED, 'images.i360pak')
    if not image_pack.up_to_date(folders, pack):
        print('making the image pack...')
        image_pack.build(folders, pack)
    copied = copy_if_changed(pack, os.path.join(out, 'game', 'images.i360pak'))
    print('game/images.i360pak: %.1f MB%s' % (os.path.getsize(pack) / 1048576.0, ' (copied)' if copied else ''))


def set_arg_line(args_file, line, on):
    """isaac360_args.txt with the line, or without it."""
    lines = open(args_file, encoding='utf-8').read().splitlines() if os.path.isfile(args_file) else ['--mem 320']
    kept = [x for x in lines if x.strip() != line]
    if on:
        kept.append(line)
    if kept != lines:
        with open(args_file, 'w', newline='\r\n') as f:
            f.write('\n'.join(kept) + '\n')
        print('isaac360_args.txt: %s %s' % ('added' if on else 'removed', line))


TEST_MARKS = (b'-- isaac360 ending test', b'-- isaac360 effects test', b'-- isaac360 camouflage test',
              b'-- isaac360 room test', b'-- isaac360 stress test', b'-- isaac360 targeted test')


STRESS_SAVE = 'save_stress'


def stage_test_scripts(out, ending, effects, room=False, targeted=False, stress=False):
    """The test scripts asked for (tools/ending_test.lua, tools/effects_test.lua) on the game's main.lua in the save
    overlay (read before the game's own), or no overlay copy when neither is. The stress test's go to its own save
    folder (STRESS_SAVE, isaac360_args.txt's --save): the items its script gives never reach the player's saves."""
    scripts = [name for name, on in (('ending_test.lua', ending), ('effects_test.lua', effects), ('room_test.lua', room),
                                     ('targeted_test.lua', targeted), ('stress_test.lua', stress))
               if on]
    used = STRESS_SAVE if stress else 'save'
    for save in ('save', STRESS_SAVE):
        path = os.path.join(out, save, 'overlay', 'resources', 'scripts', 'main.lua')
        if scripts and save == used:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'wb') as f:
                f.write(open(os.path.join(GAME, 'resources', 'scripts', 'main.lua'), 'rb').read())
                for name in scripts:
                    f.write(b'\n\n' + open(os.path.join(ROOT, 'tools', name), 'rb').read())
            print('test scripts: %s (%s)' % (', '.join(scripts), path))
        elif os.path.isfile(path) and any(m in open(path, 'rb').read() for m in TEST_MARKS):
            os.remove(path)
            print('test scripts removed (%s)' % save)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--xex', default=os.path.join(ROOT, 'build', 'console', 'recomp', 'default.xex'))
    ap.add_argument('--out', default=os.path.join(ROOT, 'build', 'console', 'isaac360'))
    ap.add_argument('--ending-test', action='store_true', help='the player takes no damage (tools/ending_test.lua)')
    ap.add_argument('--effects-test', action='store_true',
                    help='each new run starts with a tour of the screen effects (tools/effects_test.lua)')
    ap.add_argument('--room-test', action='store_true',
                    help="a new run on Hard visits busy rooms with and without effects, ~3 minutes "
                         "(tools/room_test.lua)")
    ap.add_argument('--stress-test', action='store_true',
                    help='a new run (Normal or Hard) plays ~9 minutes of laser, tear, bomb and familiar builds, '
                         "crowded rooms, Downpour, the Secret Exit, mass death and Mom's and Mom's Heart's deaths, "
                         'each with its own audit line, then the ending (tools/stress_test.lua)')
    ap.add_argument('--targeted-test', action='store_true',
                    help='a new run on Hard (seed GXX8 62M6) plays itself for ~8 minutes: Continues where walls went '
                         "missing, Downpour's boss, Hush, mass deaths, the title screen (tools/targeted_test.lua)")
    ap.add_argument('--release-args', action='store_true',
                    help='isaac360_args.txt as players get it, --mem 320 alone, a test script staged or not (a test '
                         'run at release settings: no profiles, traces or extra logging)')
    ap.add_argument('--no-game', action='store_true',
                    help="game/ left as it is (a player's copy made by 360convert): default.xex, the DLLs, the test "
                         'scripts and isaac360_args.txt alone')
    ap.add_argument('--mod', action='append', default=[], metavar='FOLDER',
                    help="a mod's folder (the one with metadata.xml) to copy to game/mods, '+' in its names as '^' "
                         '(may be given more than once; mods already there stay)')
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    if args.no_game:
        print('game/: left as it is')
    else:
        count, copied, total = stage_game(args.out)
        print('game/: %d files, %.1f MB (%d copied)' % (count, total / 1048576.0, copied))
        stage_image_pack(args.out)
    for mod in args.mod:
        if not os.path.isfile(os.path.join(mod, 'metadata.xml')):
            raise SystemExit('%s has no metadata.xml: give the mod\'s own folder' % mod)
        files, copied, total = copy_mod(mod, os.path.join(args.out, 'game', 'mods'))
        print('game/mods/%s: %d files, %.1f MB (%d copied)' % (console_name(os.path.basename(os.path.normpath(mod))),
                                                              files, total / 1048576.0, copied))
    for dll in ('lua5.3.3r.dll', 'msvcp140.dll'):
        src = os.path.join(DLLS, dll)
        if not os.path.isfile(src):
            raise SystemExit('missing %s: run tools/recomp/rebase.py (docs/RECOMP_PLAN.md)' % src)
        copy_if_changed(src, os.path.join(args.out, 'dlls', dll))
    if os.path.isfile(args.xex):
        shutil.copy2(args.xex, os.path.join(args.out, 'default.xex'))
        print('default.xex: %.1f MB' % (os.path.getsize(args.xex) / 1048576.0))
    else:
        print('no XEX at %s (tools/xsdk/build_recomp.sh builds it)' % args.xex, file=sys.stderr)
    licenses = os.path.join(os.path.dirname(args.xex), 'licenses')
    if os.path.isdir(licenses):
        shutil.copytree(licenses, os.path.join(args.out, 'licenses'), dirs_exist_ok=True)
    os.makedirs(os.path.join(args.out, 'save'), exist_ok=True)
    stage_test_scripts(args.out, args.ending_test, args.effects_test, args.room_test, args.targeted_test, args.stress_test)
    args_file = os.path.join(args.out, 'isaac360_args.txt')
    if args.release_args:
        with open(args_file, 'w', newline='\r\n') as f:
            f.write('--mem 320\n')
        print('isaac360_args.txt: --mem 320 alone (release settings)')
    elif not os.path.isfile(args_file):
        with open(args_file, 'w', newline='\r\n') as f:
            f.write('--mem 320\n')
    set_arg_line(args_file, 'ISAAC360_ALLOC_SITES=1', False)
    set_arg_line(args_file, 'ISAAC360_TRACE_LOADS=12', False)
    set_arg_line(args_file, 'ISAAC360_TRACE_LOADS=40', args.targeted_test and not args.release_args)
    # the rooms' targets' pictures (the missing wall, found in boot 60's load traces) held a test's frame ~2.5 s
    set_arg_line(args_file, 'ISAAC360_SHOT_TARGETS=rooms', False)
    set_arg_line(args_file, 'ISAAC360_PROFILE=slow', False)   # it overrode ISAAC360_PROFILE=room: no room profiles
    # the stress test: its own fresh save, and each scenario's samples and GPU trace (ISAAC360_PROFILE=room)
    set_arg_line(args_file, '--save ' + STRESS_SAVE, args.stress_test)
    if args.stress_test and not args.release_args:
        set_arg_line(args_file, 'ISAAC360_PROFILE=room', True)
    with open(os.path.join(args.out, 'README.txt'), 'w', newline='\r\n') as f:
        f.write(README)
    plus = plus_names(os.path.join(args.out, 'game', 'mods'))
    if plus:
        raise SystemExit('staged, but %d names in game/mods have a \'+\', which the console can\'t open (stage the mod '
                         'with --mod, or rename \'+\' to \'^\'):\n  %s' % (len(plus), '\n  '.join(plus[:20])))
    long = fatx_long_names(args.out)
    if long:
        raise SystemExit('staged, but %d names are over %d characters, which the console\'s hard drive (FATX) can\'t '
                         'hold:\n  %s' % (len(long), FATX_NAME_MAX, '\n  '.join(long[:20])))
    print('staged', os.path.abspath(args.out))


README = '''The Binding of Isaac: Rebirth Complete Edition for Xbox 360 (isaac360)

Copy this whole folder to the console's drive (for example E:\\Games\\isaac360) and start
default.xex from the dashboard of a console that runs homebrew (such as with ABadAvatar).

Files
  default.xex        the game
  game\\              your copy of the game's files (do not share them); the archives that
                     hold sound effects are converted for the console's memory, and
                     images.i360pak holds the game's images ready to use (faster loads)
  game\\mods\\        mods, copied by 360convert from your Steam game folder ('^' stands
                     for '+' in their names); turn them on and off in the game's Mods menu
  dlls\\              the game's runtime libraries, prepared for the console
  save\\              saves and the game's settings are written here
  isaac360.log       written each session (start-up, loads, slow frames): send it with a
                     problem report
  isaac360_stall.log written when the game shows no new picture for 5 seconds (start-up,
                     long loads, a freeze): send it too; after 60 seconds without a picture
                     the game returns to the dashboard on its own
  isaac360_args.txt  options: --mem MB (address space for the game); a line ISAAC360_DISPLAY=720p
                     keeps the picture at 1280x720 when the console is set to 1080p; a line
                     ISAAC360_DEADZONE=N sets the sticks' dead zone in percent (default 24; 100
                     turns the sticks off, the d-pad still moves); a line ISAAC360_SWAP_IMAGES=2
                     shows each frame a refresh sooner where the game keeps up (default 3)
  licenses\\          licences of the toolchain the build uses

Controls: the game's own controller layout (left stick moves, right stick fires).
Hold Back + Start for two seconds to return to the dashboard.
'''


if __name__ == '__main__':
    main()
