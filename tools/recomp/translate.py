"""Translates game/isaac-ng.exe's code to C (docs/RECOMP_PLAN.md, phase 2), using build/recomp/program.json.

One C function per guest function (`F_<addr>(X86* c)`), registers and arithmetic flags as locals (written back to
the context around calls), flags computed only where a later instruction reads them, compare + branch fused.
Guest memory goes through src/recomp/x86.h's RD/WR (byte-swapped on the big-endian console). An instruction the
translator does not handle becomes a call to x86_unimpl naming it, so the program builds and the first use stops
with the address.

    tools/.venv/Scripts/python tools/recomp/translate.py [--only 00401000,...] [--per-file 150]
Output: build/recomp/out/fNNN.c, functions.c (the address table), imports.txt, stats.
"""
import argparse
import hashlib
import re
import json
import os
import struct
import sys
from collections import defaultdict, Counter

import iced_x86 as ix
import pefile

import regflow

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TAG = os.environ.get('ISAAC360_TAG', '')
EXE = os.path.join(ROOT, os.environ.get('ISAAC360_IMAGE', os.path.join('game', 'isaac-ng.exe')))
PROG = os.path.join(ROOT, 'build', 'recomp', TAG, 'program.json') if TAG else os.path.join(ROOT, 'build', 'recomp', 'program.json')
OUT = os.path.join(ROOT, 'build', 'recomp', 'out_' + TAG) if TAG else os.path.join(ROOT, 'build', 'recomp', 'out')
OUT = os.environ.get('ISAAC360_TRANSLATE_OUT', OUT)      # a trial of --only elsewhere (it rewrites the folder)
SUFFIX = ('_' + TAG) if TAG else ''
# ISAAC360_TRACE_FUNCS=addr,addr: those functions log their entry (arguments) and returns (eax) at run time
# Check builds for the register flow (regflow.py). ISAAC360_REGCHECK=1: each call gives what it does not save a poison
# value (0xdead000n, the flags 0x5a), so a callee that reads one fails at once. ISAAC360_REGCHECK=2: every call and
# return saves and reloads everything, and each function reports (x86_regcheck) a register it is taken to preserve
# that its return or tail call left changed (under lean calls a function's copy of a register nobody reads after a
# call is stale, so only full saves show what the register really holds).
REGCHECK = os.environ.get('ISAAC360_REGCHECK', '')
POISON, PRESERVE = REGCHECK == '1', REGCHECK == '2'
# Direct calls (fast_note): each function F_x also has F_x_f(c, ecx, esp), which returns eax and esp in one 64-bit
# value. A call passed everything through the CPU state, and the callee read back ecx (this) and esp (its arguments)
# right after the caller stored them, then the caller eax and esp right after the callee stored them: four ~40-cycle
# stalls on the console (a translated call 49.5 ns, ISAAC360_BENCH), ~25,000 calls a heavy frame. F_x(c), for indirect
# calls and the function table, calls F_x_f with the CPU state's ecx and esp; every exit still writes all eight
# registers to the CPU state. Off in the register check builds and with ISAAC360_FAST_CALLS=0.
FAST = not (POISON or PRESERVE) and os.environ.get('ISAAC360_FAST_CALLS', '1') != '0'
# Scalar floats in VMX on the console (x86.h's XS, Fn.sse_scalar); ISAAC360_SCALAR_FLOATS=0 keeps lane 0 in X86Xmm.
SFO = os.environ.get('ISAAC360_SCALAR_FLOATS', '1') != '0'
# SSE double operands from the image's constant data as values (Fn.ro_double); ISAAC360_FOLD_DOUBLES=0: loaded
FOLD_DOUBLES = os.environ.get('ISAAC360_FOLD_DOUBLES', '1') != '0'
TRACE =set(int(x, 16) for x in os.environ.get('ISAAC360_TRACE_FUNCS', '').split(',') if x)

# Instructions of isaac-ng.exe replaced by other C (the exe only, TAG ''): address -> code.
PATCHES_V175 = {
    # Mounting an archive (F_950420) reads every entry whole to check its stored checksum (a rotate-right-and-add
    # over its 32-bit words) before taking it into the hash table: on the console's USB drive that is all 780 MB
    # of the archives, 80 s, before the first screen. The entry's own checksum stands in for the computed one, so
    # each entry takes the matching path at once; the console's archives are written with checked checksums
    # (tools/recomp/console_sfx.py) and the game's own are as Steam installed them.
    0x950730: 'esi=RD32((uint32_t)(RD32((uint32_t)(ebp+0xfffff1c8u))+0x14u));goto L_9507bf;',
}

# Functions of isaac-ng.exe whose work a host function can take (the exe only): address -> the host function,
# which runs first and returns nonzero when it did the call (eax set, the return address popped), zero to let the
# translated code run. The game's stb_vorbis decodes music on its sound thread holding the sound manager's lock;
# translated, that decode is too slow on the console and the main thread waits on the lock
# (src/recomp/hle_vorbis.cpp decodes ahead natively). libpng's row unfiltering runs per byte over every texture a
# room loads (src/recomp/hle_png.cpp), and its zlib inflate was a fifth of a door's frame (src/recomp/hle_inflate.cpp).
# The engine's reference counting locks a lock object ~2,300 times a frame, each a translated wrapper around a
# critical section's import, and its add-ref and release bodies around them (src/recomp/shims_kernel32.cpp).
HOST_V175 = {
    0x9b2b60: 'hle_png_filter_row',           # png_read_filter_row (row_info edx; row, prev_row, filter on the stack)
    0x9af810: 'hle_inflate',                  # zlib 1.1's inflate (strm ecx, the flush folded in), libpng's only
    0x9af540: 'hle_inflate_end',              # its inflateEnd (strm ecx): the host's state goes, the game's end runs
    0x9aa630: 'hle_vorbis_get_samples',       # stb_vorbis_get_samples_short_interleaved (f ecx, channels edx)
    0x9a3e50: 'hle_vorbis_set_file_offset',   # set_file_offset (f ecx, loc edx): stb_vorbis_seek_start's start
    0x9a7910: 'hle_vorbis_pump_first_frame',  # vorbis_pump_first_frame (f ecx): stb_vorbis_seek_start's restart
    0x9a99c0: 'hle_vorbis_deinit',            # vorbis_deinit (f ecx), before the game frees the decoder
    0x94f870: 'hle_lockobj_lock',             # the engine lock object's lock (this ecx, timeout on the stack)
    0x94f930: 'hle_lockobj_unlock',           # and unlock (this ecx): shims_kernel32.cpp
    0x407770: 'hle_refcount_add',             # the engine's reference count add-ref (this ecx)
    0x407710: 'hle_refcount_release',         # and release, unless it reaches 0: shims_kernel32.cpp
    0x407790: 'hle_refcount_use',             # a count test then a virtual call on the object (this ecx)
    0x959c30: 'hle_refcount_peek',            # a {pointer, count} pair's count read (cdecl)
    0x98cd10: 'hle_image_load',               # an image's load-from-file (this ecx, path): cached decodes
    0x99d030: 'hle_image_pixels',             # its pixel hand-off, where a decode goes into the cache: hle_image.cpp
    # the archive reader (src/recomp/hle_archive.cpp): ~150 entries opened, ~240 blocks and ~19,000 reads a door
    0x9aee80: 'hle_isaac_seed',               # an entry's keystream generator seeded (this ecx, seed; ret 4)
    0x9aef40: 'hle_isaac_round',              # an ISAAC round (this ecx)
    0x99ce00: 'hle_isaac_xor',                # a block XORed with the keystream (this ecx, buf, len; ret 8)
    0x99b210: 'hle_tinfl',                    # miniz's tinfl_decompress on a block (r ecx, in edx, 5 more; plain ret)
    0x988670: 'hle_archive_read',             # the stream's Read (this ecx, dst, size, count; ret 12)
    # ISAAC360_TRACE_LOOKS (src/recomp/shims_looks.cpp): logs, then lets the game's code run
    0x710f70: 'hle_trace_costume',            # the player's AddCostume (this ecx, item config, a flag; ret 8)
}

# Repentance+ v1.9.7.22 (game/isaac-ng.exe): the v1.7.5 tables above, as each entry is found in the new program
# (tools/recomp/port_addresses.py to v1.9.7.17, tools/recomp/port_version.py since) and checked against the game's own code.
PATCHES = {
    # the archive mount's checksum loop (F_a17c.., "Failed to load file %x%x from '%s', checksum is invalid"): as
    # PATCHES_V175's 0x950730, the entry's own checksum stands in for the computed one
    0xa395c0: 'esi=RD32((uint32_t)(RD32((uint32_t)(ebp+0xfffff1c8u))+0x14u));goto L_a3964b;',
}
# isaac-ng.exe's __security_check_cookie (cmp ecx,[__security_cookie]; jne report; ret) and the cookie: each of its
# ~4,700 call sites tests the cookie inline and calls it only on a mismatch (a busy room's frame made ~2,400 such
# calls, each a translated call for a compare)
COOKIE_CHECK, COOKIE = 0xb180fb, 0xc2a3b4
# The C runtime's floor and ceil (double on the stack, result on the x87 stack), called directly or through their
# thunks: inline, as their shims compute them (shims_crt.cpp s_floor/s_ceil), with no call. Each import call went
# through the thunk's translated function, x86_import, the shim and back, its argument and result through memory
# just written (~0.5 us on the console); the stress test's Trisagion made ~8,000 floor calls a frame.
# ISAAC360_INLINE_MATH=0 keeps the calls.
# The stress test's most called functions (tools/recomp/inline_hot.txt, from tools/perf/inline_hot.py): those that
# are small leaves (no call of any kind, not hooked or opaque, at most INLINE_MAX instructions) are also written as
# always-inline copies (out/inline.h, F_x_fi), which their direct callers use. A call made ~45-50 ns on the console
# before its callee's first instruction, and its arguments, pushed just before, were read back at once (a stall
# each); inlined, GCC forwards them (the CPU state's pointer is restrict, see X86_RESTRICT, so its stores no longer
# hide guest memory's). ISAAC360_INLINE_LEAVES=0: no copies.
# Since then also the small ones that call (their calls stay calls, as in their own copy): no tail jumps, no
# recursion through the copies. The copies go only into the console's hot code (tools/recomp/hot_funcs.txt,
# tools/perf/hot_order.py: the functions a stress run's frames enter, linked first), where the calls are; every other
# caller calls the function, so the rarely run code doesn't grow (without the list, every direct caller inlines).
INLINE_MAX = 64
INLINE_HOT = set()
HOT_CALLERS = set()


def _addresses(name):
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), name)
    out = set()
    if os.path.exists(path):
        for line in open(path, encoding='utf-8-sig'):
            line = line.split('#', 1)[0].split()
            if line and re.fullmatch(r'[0-9a-f]+', line[0]):      # hot_funcs.txt's "cold fNNN" lines are the link's
                out.add(int(line[0], 16))
    return out


# The console's hot code (hot_funcs.txt): each such function in a section of its own name, .text.hot.F_x_f (X86_HOT,
# xsdk's GCC only), which the link places in the middle of .text with the translated files' cold code on either side
# (tools/xsdk/recomp/CMakeLists.txt): a rule for a whole file put ahead of them can't take them along
HOT_FUNCS = _addresses('hot_funcs.txt')
if os.environ.get('ISAAC360_INLINE_LEAVES', '1') != '0':
    INLINE_HOT = _addresses('inline_hot.txt')
    HOT_CALLERS = HOT_FUNCS
# x86.h's x86_floor/x86_ceil: libm's are software calls on the console (no frim/frip in -mcpu=cell), bit for bit the same
INLINE_MATH = {} if os.environ.get('ISAAC360_INLINE_MATH', '1') == '0' else {
    'floor': 'X87_PUSH(c,x86_floor(Q2D(RD64(esp))));',
    'ceil': 'X87_PUSH(c,x86_ceil(Q2D(RD64(esp))));',
}
# HOST_V175's entries at their Repentance+ addresses (game_addrs.h has the runtime's own): each function compared with
# v1.7.5's (the same code but for register choices and its callees' addresses; the Mutex's ready flag is now bit 0)
HOST = {
    0xadbd90: 'hle_png_filter_row',
    0xa8e3d0: 'hle_premultiply',              # a decoded image's colour times its alpha (ecx pixels, edx width, [esp+4] height)
    0xad89e0: 'hle_inflate',
    0xad8710: 'hle_inflate_end',
    0xad1110: 'hle_vorbis_get_samples',
    0xaca6f0: 'hle_vorbis_set_file_offset',
    0xace200: 'hle_vorbis_pump_first_frame',
    0xad04a0: 'hle_vorbis_deinit',
    0xa37110: 'hle_lockobj_lock',             # KAGE::Mutex (vtable 0xbaeee8) lock and unlock
    0xa372c0: 'hle_lockobj_unlock',
    0x40d940: 'hle_refcount_add',
    0x40d8e0: 'hle_refcount_release',
    0x40d960: 'hle_refcount_use',
    0xa33850: 'hle_refcount_peek',
    0xad2550: 'hle_isaac_seed',
    0xad2610: 'hle_isaac_round',
    0xab2f20: 'hle_isaac_xor',
    0xaae980: 'hle_tinfl',
    0xa914c0: 'hle_archive_read',
    0x76b2b0: 'hle_trace_costume',
    # Repentance+ only (shims_rplus.cpp): the sprite colours a menu frame builds ~6,900 times
    0xa30b10: 'hle_kcolor_argb',              # KColor from a 0xAARRGGBB word (this ecx, the word; ret 4)
    0xa32560: 'hle_sprite_colors_copy',       # the sprite colour set's copy constructor (this ecx, source; ret 4)
    # the menus' sprites far off the screen (shims_rplus.cpp)
    0x9a9490: 'hle_menu_render',              # the menu manager's render (it runs, the cull on around it)
    0x40b330: 'hle_menu_sprite_render',       # an ANM2 sprite's render (this ecx, position, two clamps; ret 12)
    0xa3d740: 'hle_menu_text_draw',           # a font's string draw (font ecx, x xmm2, y xmm3; ret 0x24)
    # the game's allocator and the shaders' uniform lookup (shims_crt.cpp): ~2,300 calls each a busy room's frame
    0xa8c750: 'hle_game_alloc',               # allocate (cl 0, alignment edx, size on the stack) or free (cl 1, the block)
    0xa30a30: 'hle_game_new',                 # operator new (the size; cdecl)
    0xa30a70: 'hle_game_delete',              # operator delete (the block; cdecl)
    0xb18109: 'hle_game_delete',              # sized operator delete (the block, its size; cdecl)
    0xa36980: 'hle_uniform_find',             # a shader's uniform by name (this ecx, the name, a word; ret 8)
    0xa36460: 'hle_uniform_set',              # a shader's uniform set (this ecx, name, type, value, a word; ret 0x10)
    # a sprite layer quad's corners scaled and rotated about an origin (shims_rplus.cpp): ~1,400 each a frame in Hush
    0xa31f10: 'hle_quad_scale',               # this ecx, the origin, the scale; ret 8
    0xa31d20: 'hle_quad_rotate',              # this ecx, the origin, the angle in xmm2; ret 4
    0x40abb0: 'hle_layer_geometry',            # a sprite layer's crop corners (shims_rplus.cpp)
    0x40afb0: 'hle_layer_quad',                # a sprite layer's screen quad (shims_rplus.cpp)
    # float helpers the gibs and Hush call thousands of times a frame (shims_rplus.cpp; all xmm0 in, ret)
    0x41ea60: 'hle_sin_wrap',                 # sin of xmm0's float through the CRT's SSE2 sin
    0x41ea80: 'hle_cos_wrap',                 # and cos
    0x425d00: 'hle_seasonal_item',            # an item's Christmas version (this ecx, number, configuration; ret 8)
    0x45c310: 'hle_depth_key',                # a sprite's depth key: max(floor(x * 100 + 10030.5), 10000), unsigned
    0xb18c80: 'hle_ftoui',                    # the CRT's float to unsigned (eax)
    # the render order (shims_rplus.cpp): an entity's depth (virtual slot 13; this ecx; ret) and its insertion into the
    # room's depth-ordered render list (this ecx, the entity; ret 4), ~90,000 depths in a mass death's frame
    0x6bcb10: 'hle_entity_depth',
    0x419a30: 'hle_entity_list_add',
    # a sprite's quads to the batch's vertices (shims_rplus.cpp; this ecx, uvs, quads, count, a word; ret 0x10)
    0xa8f180: 'hle_sprite_batch',
    # the image cache (hle_image.cpp): KAGE::Graphics::ImagePng's decode and its upload
    0xa8c960: 'hle_image_decode',             # decode (this ecx, the stream, a word; ret 8)
    0xa91e60: 'hle_image_upload',             # upload (this ecx, the buffer's pointer's address; ret 4)
    # the videos on a host Theora decoder (hle_theora.cpp; all cdecl)
    0xb08fd0: 'hle_theora_headerin',          # th_decode_headerin(info, tc, setup, op)
    0xb07990: 'hle_theora_alloc',             # th_decode_alloc(info, setup)
    0xb07b80: 'hle_theora_free',              # th_decode_free(dec)
    0xb07a00: 'hle_theora_ctl',               # th_decode_ctl(dec, req, buf, size)
    0xb07be0: 'hle_theora_packetin',          # th_decode_packetin(dec, op, granpos)
    0xb088d0: 'hle_theora_ycbcr_out',         # th_decode_ycbcr_out(dec, ycbcr)
    0xaf5de0: 'hle_yuv_rgb24_row',            # libyuv's I422ToRGB24Row_C(y, u, v, dst, constants, width)
}

M = ix.Mnemonic
R = ix.Register
OK = ix.OpKind
FC = ix.FlowControl
MNAME = {v: k for k, v in vars(ix.Mnemonic).items() if not k.startswith('_')}
RNAME = {v: k for k, v in vars(ix.Register).items() if not k.startswith('_')}
CODENAME = {v: k for k, v in vars(ix.Code).items() if not k.startswith('_')}

CF, PF, AF, ZF, SF, OF = 1, 2, 4, 8, 16, 32
FLAGNAME = {CF: 'cf', PF: 'pf', AF: 'af', ZF: 'zf', SF: 'sf', OF: 'of'}
ALLF = CF | PF | AF | ZF | SF | OF


def rf_to_mask(v):
    m = 0
    if v & ix.RflagsBits.CF: m |= CF
    if v & ix.RflagsBits.PF: m |= PF
    if v & ix.RflagsBits.AF: m |= AF
    if v & ix.RflagsBits.ZF: m |= ZF
    if v & ix.RflagsBits.SF: m |= SF
    if v & ix.RflagsBits.OF: m |= OF
    return m


GPR32 = {R.EAX: 'eax', R.ECX: 'ecx', R.EDX: 'edx', R.EBX: 'ebx', R.ESP: 'esp', R.EBP: 'ebp', R.ESI: 'esi', R.EDI: 'edi'}
GPR16 = {R.AX: 'eax', R.CX: 'ecx', R.DX: 'edx', R.BX: 'ebx', R.SP: 'esp', R.BP: 'ebp', R.SI: 'esi', R.DI: 'edi'}
GPR8L = {R.AL: 'eax', R.CL: 'ecx', R.DL: 'edx', R.BL: 'ebx'}
GPR8H = {R.AH: 'eax', R.CH: 'ecx', R.DH: 'edx', R.BH: 'ebx'}
XMM = {getattr(R, 'XMM%d' % i): i for i in range(8)}
REGS = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']

COND = {  # condition code -> expression over flag locals
    'O': 'of', 'NO': '!of', 'B': 'cf', 'AE': '!cf', 'E': 'zf', 'NE': '!zf', 'BE': '(cf|zf)', 'A': '(!cf&&!zf)',
    'S': 'sf', 'NS': '!sf', 'P': 'pf', 'NP': '!pf', 'L': '(sf!=of)', 'GE': '(sf==of)', 'LE': '(zf||sf!=of)',
    'G': '(!zf&&sf==of)'}
COND_READS = {'O': OF, 'NO': OF, 'B': CF, 'AE': CF, 'E': ZF, 'NE': ZF, 'BE': CF | ZF, 'A': CF | ZF, 'S': SF, 'NS': SF,
              'P': PF, 'NP': PF, 'L': SF | OF, 'GE': SF | OF, 'LE': ZF | SF | OF, 'G': ZF | SF | OF}


def cond_of(name):
    """'JNE' -> 'NE', 'SETAE' -> 'AE', 'CMOVBE' -> 'BE'."""
    for p in ('CMOV', 'SET', 'J'):
        if name.startswith(p):
            c = name[len(p):]
            return {'Z': 'E', 'NZ': 'NE', 'C': 'B', 'NC': 'AE', 'NAE': 'B', 'NB': 'AE', 'NA': 'BE', 'NBE': 'A',
                    'PE': 'P', 'PO': 'NP', 'NGE': 'L', 'NL': 'GE', 'NG': 'LE', 'NLE': 'G'}.get(c, c)
    return None


class Unhandled(Exception):
    pass


class Img:
    def __init__(self):
        pe = pefile.PE(EXE, fast_load=True)
        self.base = pe.OPTIONAL_HEADER.ImageBase
        self.data = pe.get_memory_mapped_image()
        # sections nothing writes (no IMAGE_SCN_MEM_WRITE): constant data the translation may read ahead
        self.readonly = [(self.base + s.VirtualAddress, self.base + s.VirtualAddress + max(s.Misc_VirtualSize, s.SizeOfRawData))
                         for s in pe.sections if not s.Characteristics & 0x80000000 and s.Characteristics & 0x40000000]

    def u32(self, va):
        o = va - self.base
        return int.from_bytes(self.data[o:o + 4], 'little')

    def ro_u32(self, va):
        """The 32-bit word at va if it lies in a read-only section of the image, else None."""
        if any(lo <= va and va + 4 <= hi for lo, hi in self.readonly) and va + 4 - self.base <= len(self.data):
            return self.u32(va)
        return None


class Fn:
    """Translates one function."""

    def __init__(self, tr, start):
        self.tr = tr
        self.start = start
        self.out = []
        self.insns = {}
        self.succ = {}
        self.labels = set()
        self.keep_labels = set()                       # labels kept unused: a shared region's other entries
        self.shared = None                             # what a shared body takes from translate() (share_regions)
        self.xst = [0] * 8                             # lane 0's place per XMM register (sse_scalar)

    # ------------------------------------------------------------------ discovery (instruction graph)
    def discover(self):
        if hasattr(self, 'order'):
            return
        tr = self.tr
        work = [self.start]
        while work:
            va = work.pop()
            while va not in self.insns:
                if not tr.in_text(va) or va in tr.table_bytes:
                    self.insns[va] = None                     # unreachable in practice (after a noreturn call)
                    self.succ[va] = []
                    break
                ins = tr.decode(va)
                if ins.code == ix.Code.INVALID:
                    self.insns[va] = None
                    self.succ[va] = []
                    break
                self.insns[va] = ins
                fc = ins.flow_control
                nxt = va + ins.len
                if fc == FC.NEXT or fc == FC.CALL or fc == FC.INDIRECT_CALL:
                    if va in tr.noreturn_calls or (fc == FC.CALL and ins.near_branch_target in tr.noreturn_funcs):
                        self.succ[va] = []
                        break
                    if nxt != self.start and nxt in tr.funcs and nxt not in self.insns and fc == FC.NEXT:
                        # falls into another function's entry
                        self.succ[va] = [('tail', nxt)]
                        break
                    self.succ[va] = [nxt]
                    va = nxt
                    continue
                if fc == FC.CONDITIONAL_BRANCH:
                    t = ins.near_branch_target
                    self.succ[va] = [nxt, t]
                    self.labels.add(t)
                    work.append(t)
                    va = nxt
                    continue
                if fc == FC.UNCONDITIONAL_BRANCH:
                    t = ins.near_branch_target
                    if t != self.start and t in tr.funcs:
                        self.succ[va] = [('tail', t)]
                    else:
                        self.succ[va] = [t]
                        self.labels.add(t)
                        work.append(t)
                    break
                if fc == FC.INDIRECT_BRANCH:
                    tbl = tr.jump_tables.get(va)
                    if tbl:
                        self.succ[va] = list(tbl)
                        for t in tbl:
                            self.labels.add(t)
                            work.append(t)
                    else:
                        self.succ[va] = []
                    break
                self.succ[va] = []                            # ret, int3, other
                break
        self.order = sorted(a for a, i in self.insns.items())

    # ------------------------------------------------------------------ flag liveness
    def liveness(self):
        rd, wr = {}, {}
        for va, ins in self.insns.items():
            if ins is None:
                rd[va], wr[va] = 0, 0
                continue
            r = rf_to_mask(ins.rflags_read)
            w = rf_to_mask(ins.rflags_modified)
            if ins.flow_control in (FC.CALL, FC.INDIRECT_CALL):
                w = ALLF                                       # callees leave flags undefined
            rd[va], wr[va] = r, w
        live_in = {va: 0 for va in self.insns}
        live_out = {va: 0 for va in self.insns}
        changed = True
        order = sorted(self.insns, reverse=True)
        while changed:
            changed = False
            for va in order:
                out = 0
                for s in self.succ.get(va, []):
                    if isinstance(s, tuple):
                        continue
                    out |= live_in.get(s, 0)
                new_in = rd[va] | (out & ~wr[va])
                if out != live_out[va] or new_in != live_in[va]:
                    live_out[va], live_in[va] = out, new_in
                    changed = True
        self.live_out = live_out

    # ------------------------------------------------------------------ SSE registers in locals
    # The XMM registers live in the CPU state (c->x), which every guest store (a memcpy into guest memory, to the
    # compiler a write that may reach anything) and every call make the compiler reload, and whose int and float
    # views of one lane pass through memory: on the console each such reload right after a store stalls ~40 cycles
    # (a float loaded, added to and stored back: 52.8 ns, ISAAC360_BENCH). A heavy room's frame runs ~650,000 float
    # instructions with a memory operand (boot 20's Caves room, ISAAC360_COUNT_CALLS). So each function keeps the
    # XMM registers it uses in locals x_N: loaded on entry where read before written, stored to c->x before every
    # call, tail call and return where it writes them anywhere, and reloaded after a call where read before written
    # again. The compiler then keeps them in registers, a float copy (most of them) as an integer load and store.
    # A register written on some paths but not read before on any starts as zero: x86 calls leave the XMM registers
    # undefined, so nothing reads one a callee did not set (a function passing a callee's xmm0 on reloads it).
    def xmm_flow(self):
        rd, kill = {}, {}
        written = 0
        used = 0
        info = ix.InstructionInfoFactory()
        reads = (ix.OpAccess.READ, ix.OpAccess.COND_READ, ix.OpAccess.READ_WRITE, ix.OpAccess.READ_COND_WRITE)
        writes = (ix.OpAccess.WRITE, ix.OpAccess.COND_WRITE, ix.OpAccess.READ_WRITE, ix.OpAccess.READ_COND_WRITE)
        for va, ins in self.insns.items():
            r = k = 0
            if ins is not None:
                for u in info.info(ins).used_registers():
                    n = XMM.get(u.register)
                    if n is None:
                        continue
                    used |= 1 << n
                    if u.access in reads:
                        r |= 1 << n
                    if u.access in writes:
                        written |= 1 << n
                    if u.access == ix.OpAccess.WRITE:
                        k |= 1 << n
            rd[va], kill[va] = r, k
        self.xused, self.xwritten = used, written
        live_in = {va: 0 for va in self.insns}
        live_out = {va: 0 for va in self.insns}
        exits = set()
        for va, ins in self.insns.items():
            if ins is None:
                continue
            succ = self.succ.get(va, [])
            if any(isinstance(s, tuple) for s in succ) or ins.flow_control in (FC.RETURN, FC.INDIRECT_BRANCH) and \
                    not self.tr.jump_tables.get(va) or (ins.flow_control == FC.UNCONDITIONAL_BRANCH and not succ):
                exits.add(va)
        changed = True
        order = sorted(self.insns, reverse=True)
        while changed:
            changed = False
            for va in order:
                ins = self.insns[va]
                out = 0
                for s in self.succ.get(va, []):
                    if not isinstance(s, tuple):
                        out |= live_in.get(s, 0)
                if va in exits:
                    out |= written                             # stored to the CPU state there
                if ins is not None and ins.flow_control in (FC.CALL, FC.INDIRECT_CALL):
                    # its stores and reloads stand between for the registers the callee can reach; the others keep
                    # their locals through it (compute_xmm_reach). The stores (xspill: the reached registers this
                    # function writes) read them: a register a callee takes as its argument is live up to the call,
                    # so a branch or label before it puts its lane 0 back in x_N (boot 22: the player's movement,
                    # F_72ae20, passed a stale xmm0 at 0x72b52f and never moved)
                    reach = self.call_reach(ins)
                    new_in = rd[va] | (out & ~reach) | (reach & written)
                else:
                    new_in = rd[va] | (out & ~kill[va])
                if out != live_out[va] or new_in != live_in[va]:
                    live_out[va], live_in[va] = out, new_in
                    changed = True
        self.xlive_out = live_out
        self.xlive_in = live_in
        self.xentry = live_in.get(self.start, 0)

    # Scalar floats in VMX (x86.h's XS). Each XMM register's lane 0 may also be held in a local xs_N: on the console a
    # VMX register, where the game's little-endian floats load and store in a few cycles (lvx/vperm, vperm/stvewx)
    # instead of a ~31-51 cycle trip between a GPR and a float register through memory for every operand and result
    # (boot 21: a big Caves room's game code 21 ms a frame, the float forms its largest share). Per register, while
    # translating straight-line code: C, lane 0 in the X86Xmm local x_N only; X, in xs_N only (x_N's stale); B, both.
    # A scalar float operation works on xs_N (one transfer in if the register was C); a movss load goes to xs_N
    # when a scalar operation reads the value later in the block, else stays an integer load; a store takes the
    # cheaper side. Anything else that reads the register gets lane 0 back in x_N first (one transfer). Where the
    # straight line ends (a branch, a label) the X registers live past it go back to x_N and every register starts C
    # again; calls and returns store an X register's lane 0 to the CPU state from xs_N (a store, no transfer). The
    # other lanes always stay in x_N, kept as x86 keeps them (movss from memory clears them, scalar operations leave
    # them). ISAAC360_SCALAR_FLOATS=0: lane 0 stays in x_N.
    XC, XX, XB = 0, 1, 2
    SFO_FORMS = {M.MOVSS, M.ADDSS, M.SUBSS, M.MULSS, M.DIVSS, M.MINSS, M.MAXSS, M.SQRTSS, M.COMISS, M.UCOMISS,
                 M.CVTSI2SS, M.CVTTSS2SI, M.CVTSS2SI, M.CMPSS, M.MOVD, M.XORPS, M.ANDPS, M.ORPS, M.ANDNPS, M.MOVAPS,
                 M.MOVUPS, M.CVTSS2SD, M.CVTSD2SS}
    # forms that read lane 0 as a float of the register in op0 (and op1 when it is one), the reason to load to xs_N
    SFO_ARITH = {M.ADDSS, M.SUBSS, M.MULSS, M.DIVSS, M.MINSS, M.MAXSS, M.COMISS, M.UCOMISS, M.CMPSS}
    _info = ix.InstructionInfoFactory()

    def xs_need(self, n):
        """Code that makes xs_N hold lane 0 (C -> B)."""
        if self.xst[n] == self.XC:
            self.xst[n] = self.XB
            return 'xs_%d=xs_of_bits(x_%d.u[0]);' % (n, n)
        return ''

    def x_need(self, n):
        """Code that makes x_N hold lane 0 (X -> B)."""
        if self.xst[n] == self.XX:
            self.xst[n] = self.XB
            return 'x_%d.u[0]=xs_bits(xs_%d);' % (n, n)
        return ''

    def x_flush(self, mask):
        return ''.join(self.x_need(n) for n in range(8) if mask >> n & 1)

    def x_reset(self, va=None):
        """A straight line starts (at va): lane 0 in x_N, or in xs_N for the registers its label takes so
        (label_states)."""
        self.xst = [self.XC] * 8
        m = self.label_xs.get(va, 0) if va is not None else 0
        for n in range(8):
            if m >> n & 1:
                self.xst[n] = self.XX

    def label_states(self):
        """Per label, the XMM registers that start its straight line in xs_N: live there and read first by a scalar
        float operation. Jumps and fallthroughs into it hand lane 0 over that way (x_require), so a float value
        kept in a VMX register across a branch stays there (the function's entry starts every register in x_N)."""
        self.label_xs = {}
        if not SFO:
            return
        for L in self.labels:
            if L == self.start or self.insns.get(L) is None:
                continue
            live = self.xlive_in.get(L, 0)
            m = 0
            for n in range(8):
                if live >> n & 1 and self.arith_follows(L, n, at=True):
                    m |= 1 << n
            if m:
                self.label_xs[L] = m

    def x_require(self, targets):
        """Before control goes to targets: lane 0 of each register live there where that target's straight line takes
        it (xs_N for label_xs, else x_N; both where targets differ)."""
        out = ''
        for tgt in targets:
            live = self.xlive_in.get(tgt, 0)
            xs = self.label_xs.get(tgt, 0)
            for n in range(8):
                if live >> n & 1:
                    out += self.xs_need(n) if xs >> n & 1 else self.x_need(n)
        return out

    def arith_follows(self, va, n, at=False):
        """True if a scalar float operation reads register n's value after va (at: from va on) in the same straight
        line, before the register is written again."""
        cur = va
        for k in range(48):
            if not (at and k == 0):
                ins = self.insns[cur]
                nxt = cur + ins.len
                if self.succ.get(cur) != [nxt] or nxt in self.labels or self.insns.get(nxt) is None:
                    return False
                cur = nxt
            ni = self.insns.get(cur)
            if ni is None:
                return False
            regs = [XMM[ni.op_register(i)] for i in range(ni.op_count)
                    if ni.op_kind(i) == OK.REGISTER and ni.op_register(i) in XMM]
            if n not in regs:
                if ni.flow_control != FC.NEXT:
                    return False
                continue
            mn = ni.mnemonic
            if mn in self.SFO_ARITH:
                return True
            if mn in (M.SQRTSS, M.CVTTSS2SI, M.CVTSS2SI, M.CVTSS2SD) and ni.op_count > 1 and \
                    ni.op1_kind == OK.REGISTER and XMM.get(ni.op1_register) == n:
                return True
            if mn in (M.XORPS, M.ANDPS, M.ORPS, M.ANDNPS) and regs[0] == n and not (len(regs) == 2 and regs[1] == n):
                return True                            # a sign or abs mask on the value
            if mn == M.MOVSS and ni.op0_kind == OK.REGISTER and ni.op1_kind == OK.REGISTER:
                if XMM[ni.op0_register] == n and XMM[ni.op1_register] != n:
                    return False                        # overwritten
                continue                                # copied on (the copy decides for itself)
            return False                                # stored, moved out, or overwritten

    def xs_src(self, ins, i):
        """Operand i as an XS value: a register's xs_N (made valid first by the caller), a constant from the image,
        or a load of the game's float."""
        if ins.op_kind(i) == OK.REGISTER:
            return 'xs_%d' % XMM[ins.op_register(i)]
        k = self.ro_const(ins)
        if k is not None:
            return 'XS_K(0x%xu)' % k
        return 'xs_ld(%s)' % self.ea(ins)

    def ro_const(self, ins, off=0):
        """A memory operand's word read from the image when it is an absolute address in constant data, else None."""
        if ins.memory_base != R.NONE or ins.memory_index != R.NONE or ins.memory_segment in (R.FS, R.GS) or \
                getattr(self, 'no_fold', False):        # difftest.py fills operands with random bytes
            return None
        a = (ins.memory_displacement + off) & 0xffffffff
        if a in self.tr.imports:
            return None
        return self.tr.img.ro_u32(a)

    def sse_other(self, ins):
        """An SSE form that works on x_N: lane 0 of each XMM register it reads goes back to x_N first; each one it
        writes is C after (returned as (pre, written mask))."""
        pre, wr = '', 0
        for u in self._info.info(ins).used_registers():
            n = XMM.get(u.register)
            if n is None:
                continue
            if u.access in (ix.OpAccess.READ, ix.OpAccess.COND_READ, ix.OpAccess.READ_WRITE, ix.OpAccess.READ_COND_WRITE):
                pre += self.x_need(n)
            if u.access in (ix.OpAccess.WRITE, ix.OpAccess.COND_WRITE, ix.OpAccess.READ_WRITE, ix.OpAccess.READ_COND_WRITE):
                wr |= 1 << n
        return pre, wr

    def sse_scalar(self, va, ins):
        """A scalar float form with lane 0 in xs_N where that is cheaper; None: not one (sse_other's path)."""
        mn = ins.mnemonic
        if mn not in self.SFO_FORMS:
            return None
        k0, k1 = ins.op0_kind, ins.op1_kind if ins.op_count > 1 else None
        d = XMM.get(ins.op0_register) if k0 == OK.REGISTER else None
        s = XMM.get(ins.op1_register) if k1 == OK.REGISTER else None
        X, B, C = self.XX, self.XB, self.XC
        st = self.xst
        if mn == M.MOVSS:
            if k0 == OK.MEMORY:
                if st[s] == X:
                    return 'xs_st(%s,xs_%d);' % (self.ea(ins), s)
                return 'WR32(%s,x_%d.u[0]);' % (self.ea(ins), s)
            if k1 == OK.MEMORY:
                if self.arith_follows(va, d):
                    st[d] = X
                    return 'xs_%d=%s;x_%d.u[1]=x_%d.u[2]=x_%d.u[3]=0;' % (d, self.xs_src(ins, 1), d, d, d)
                st[d] = C
                return '{X86Xmm* d_=&x_%d;d_->u[0]=RD32(%s);d_->u[1]=d_->u[2]=d_->u[3]=0;}' % (d, self.ea(ins))
            if d == s:
                return ''
            if st[s] == X:
                st[d] = X
                return 'xs_%d=xs_%d;' % (d, s)
            if st[s] == B and self.arith_follows(va, d):
                st[d] = B
                return 'x_%d.u[0]=x_%d.u[0];xs_%d=xs_%d;' % (d, s, d, s)
            st[d] = C
            return 'x_%d.u[0]=x_%d.u[0];' % (d, s)
        if mn in (M.ADDSS, M.SUBSS, M.MULSS, M.DIVSS, M.MINSS, M.MAXSS):
            op = {M.ADDSS: 'XS_ADD', M.SUBSS: 'XS_SUB', M.MULSS: 'XS_MUL', M.DIVSS: 'xs_div', M.MINSS: 'xs_min',
                  M.MAXSS: 'xs_max'}[mn]
            pre = self.xs_need(d) + (self.xs_need(s) if s is not None else '')
            st[d] = X
            return '%sxs_%d=%s(xs_%d,%s);' % (pre, d, op, d, self.xs_src(ins, 1))
        if mn == M.SQRTSS:
            pre = self.xs_need(s) if s is not None else ''
            st[d] = X
            return '%sxs_%d=xs_sqrt(%s);' % (pre, d, self.xs_src(ins, 1))
        if mn in (M.COMISS, M.UCOMISS):
            pre = self.xs_need(d) + (self.xs_need(s) if s is not None else '')
            if va in self.fusable:
                return pre                              # the consumer compares (fuse_float_compare)
            return ('%s{XS a_=xs_%d,b_=%s;if(xs_unord(a_,b_)){zf=pf=cf=1;}else{zf=xs_eq(a_,b_);pf=0;cf=xs_lt(a_,b_);}'
                    'of=sf=af=0;}' % (pre, d, self.xs_src(ins, 1)))
        if mn == M.CMPSS:
            pre = self.xs_need(d) + (self.xs_need(s) if s is not None else '')
            st[d] = X
            return '%sxs_%d=xs_cmpmask(xs_%d,%s,%d);' % (pre, d, d, self.xs_src(ins, 1), ins.immediate(2) & 7)
        if mn == M.CVTSI2SS:
            st[d] = X
            return 'xs_%d=xs_of_i32((int32_t)%s);' % (d, self.get(ins, 1, 4))
        if mn == M.CVTTSS2SI:
            if s is not None and st[s] == C:
                return None
            return self.put(ins, 0, 4, 'xs_trunc_i32(%s)' % self.xs_src(ins, 1))
        if mn == M.CVTSS2SI:
            if s is None or st[s] == C:
                return None
            return self.put(ins, 0, 4, 'x86_f2i_round((double)xs_f(xs_%d))' % s)
        if mn == M.CVTSS2SD:
            if s is None or st[s] != X or s == d:
                return None
            st[d] = C
            return 'x_%d.d[0]=(double)xs_f(xs_%d);' % (d, s)
        if mn == M.MOVD:
            if d is not None or s is None or st[s] != X:
                return None                             # into a register: an integer, C
            if k0 == OK.MEMORY:
                return 'xs_st(%s,xs_%d);' % (self.ea(ins), s)
            return self.put(ins, 0, 4, 'xs_bits(xs_%d)' % s)
        if mn in (M.MOVAPS, M.MOVUPS):
            if d is None or s is None:
                return None
            st[d] = st[s]
            return 'x_%d=x_%d;' % (d, s) + ('xs_%d=xs_%d;' % (d, s) if st[s] != C else '')
        if mn in (M.XORPS, M.ANDPS, M.ORPS, M.ANDNPS):
            if d is None:
                return None
            if s == d:
                if mn in (M.XORPS, M.ANDNPS):
                    st[d] = B
                    return 'xs_%d=XS_ZERO();x_%d.q[0]=0;x_%d.q[1]=0;' % (d, d, d)
                return ''                               # x & x, x | x
            if st[d] != X and (s is None or st[s] != X):
                return None                             # on x_N as before
            op = {M.XORPS: 'XS_XOR', M.ANDPS: 'XS_AND', M.ORPS: 'XS_OR', M.ANDNPS: 'XS_ANDN'}[mn]
            if s is not None:
                lanes = ['x_%d.u[%d]' % (s, i) for i in (1, 2, 3)]
            else:
                lanes = []
                for i in (1, 2, 3):
                    k = self.ro_const(ins, 4 * i)
                    lanes.append('0x%xu' % k if k is not None else 'RD32((uint32_t)(%s+%du))' % (self.ea(ins), 4 * i))
            if mn == M.ANDNPS:
                up = ''.join('x_%d.u[%d]=~x_%d.u[%d]&%s;' % (d, i, d, i, v) for i, v in zip((1, 2, 3), lanes))
            else:
                c = {M.XORPS: '^', M.ANDPS: '&', M.ORPS: '|'}[mn]
                up = ''.join('x_%d.u[%d]%s=%s;' % (d, i, c, v) for i, v in zip((1, 2, 3), lanes))
            pre = self.xs_need(d) + (self.xs_need(s) if s is not None else '')
            st[d] = X
            return '%sxs_%d=%s(xs_%d,%s);%s' % (pre, d, op, d, self.xs_src(ins, 1), up)
        return None

    # x87 float copies: MSVC copies floats with fld m32; fstp m32 and widens them with fld m32; fstp m64 (an
    # argument for a double function), and the hottest functions of a heavy room do ~130,000 a frame (boot 20's Caves
    # room: F_7b7740). Translated one by one they go through the x87 stack in the CPU state (c->top, c->st) and a
    # float register: a byte-swapped load into a float register, a store and reload of the stack slot and of top, and
    # back, each a ~40-cycle stall on the console. A fld from memory whose fstp to memory follows in the same straight
    # line (no x87 instruction, call, branch or label between) becomes one integer copy, or an integer float to double
    # widening (exact; a signalling NaN comes out quiet, as x87's load makes it). The value is read at the fld.
    def find_x87_pairs(self):
        self.x87load, self.x87store = {}, {}
        for va in self.order:
            ins = self.insns[va]
            if ins is None or ins.mnemonic != M.FLD or ins.op_count < 1 or ins.op0_kind != OK.MEMORY:
                continue
            n = MEMSIZE.get(ins.memory_size)
            if n not in (4, 8):
                continue
            cur, steps = va, 0
            while steps < 12:
                steps += 1
                nxt = cur + self.insns[cur].len
                if self.succ.get(cur) != [nxt] or nxt in self.labels or nxt == self.start:
                    break
                nins = self.insns.get(nxt)
                if nins is None:
                    break
                nn = MNAME[nins.mnemonic]
                if nins.mnemonic == M.FSTP and nins.op_count >= 1 and nins.op0_kind == OK.MEMORY:
                    m = MEMSIZE.get(nins.memory_size)
                    if (n, m) in ((4, 4), (8, 8), (4, 8)):
                        self.x87load[va] = n
                        self.x87store[nxt] = (n, m)
                    break
                if nn.startswith('F') or nins.mnemonic == M.WAIT or nins.flow_control != FC.NEXT:
                    break
                cur = nxt

    def call_reach(self, ins):
        """The XMM registers a call can read or change: a direct call's callee's (call_direct), else all eight."""
        if ins.mnemonic == M.CALL and ins.op0_kind in (OK.NEAR_BRANCH32, OK.NEAR_BRANCH16):
            t = ins.near_branch_target
            if self.tr.func_name(t) is not None:
                return getattr(self.tr, 'xmm_reach', {}).get(t, 0xff)
        return 0xff

    def xspill(self, reach=0xff):
        """Before a call, tail call or return: the XMM registers this function writes, to the CPU state (a scalar
        float register's lane 0 from its xs_N, over the X86Xmm's stale one); before a direct call only those its
        callee can reach (Translator.compute_xmm_reach)."""
        m = self.xwritten & reach
        return ''.join('c->x[%d]=x_%d;' % (n, n) + ('xs_stcpu(&c->x[%d].u[0],xs_%d);' % (n, n) if self.xst[n] == self.XX else '')
                       for n in range(8) if m >> n & 1)

    def xfill(self, va, reach=0xff):
        """After the call at va: the XMM registers read again before written, from the CPU state (after a direct
        call only those its callee can reach: it leaves the others as they were)."""
        live = self.xlive_out.get(va, 0) & self.xused & reach
        for n in range(8):
            if reach >> n & 1:
                self.xst[n] = self.XC                  # reloaded, or dead
        return ''.join('x_%d=c->x[%d];' % (n, n) for n in range(8) if live >> n & 1)

    def xdecls(self):
        out = ['uint64_t xf_=0;'] if self.x87load else []
        for n in range(8):
            if not self.xused >> n & 1:
                continue
            if self.xentry >> n & 1:
                out.append('X86Xmm x_%d=c->x[%d];' % (n, n))
            else:
                out.append('X86Xmm x_%d;x_%d.q[0]=0;x_%d.q[1]=0;' % (n, n, n))
            if SFO:
                out.append('XS xs_%d=XS_ZERO();' % n)
        return ''.join(out)

    # ------------------------------------------------------------------ operands
    def ea(self, ins):
        parts = []
        if ins.memory_base != R.NONE:
            if ins.memory_base not in GPR32:
                raise Unhandled('base ' + RNAME[ins.memory_base])
            parts.append(GPR32[ins.memory_base])
        if ins.memory_index != R.NONE:
            if ins.memory_index not in GPR32:
                raise Unhandled('index ' + RNAME[ins.memory_index])
            s = ins.memory_index_scale
            parts.append(GPR32[ins.memory_index] + ('*%d' % s if s != 1 else ''))
        d = ins.memory_displacement & 0xffffffff
        if d or not parts:
            parts.append('0x%xu' % d)
        e = '+'.join(parts)
        if ins.memory_segment == R.FS:
            e = 'c->fs_base+' + e
        elif ins.memory_segment == R.GS:
            raise Unhandled('gs')
        return '(uint32_t)(' + e + ')'

    def opsize(self, ins, i):
        k = ins.op_kind(i)
        if k == OK.REGISTER:
            r = ins.op_register(i)
            if r in GPR32: return 4
            if r in GPR16: return 2
            if r in GPR8L or r in GPR8H: return 1
            raise Unhandled('reg ' + RNAME[r])
        if k == OK.MEMORY:
            return ix.MemorySizeInfo  # placeholder, not used
        return None

    def msize(self, ins):
        ms = ins.memory_size
        info = ix.MemorySizeExt.size(ms) if hasattr(ix, 'MemorySizeExt') else None
        return info

    def get(self, ins, i, size):
        """Read operand i as an unsigned C expression of `size` bytes."""
        k = ins.op_kind(i)
        if k == OK.REGISTER:
            r = ins.op_register(i)
            if r in GPR32: return GPR32[r]
            if r in GPR16: return '(uint16_t)%s' % GPR16[r]
            if r in GPR8L: return '(uint8_t)%s' % GPR8L[r]
            if r in GPR8H: return '(uint8_t)(%s>>8)' % GPR8H[r]
            raise Unhandled('reg ' + RNAME[r])
        if k == OK.MEMORY:
            a = self.ea(ins)
            return {1: 'RD8(%s)', 2: 'RD16(%s)', 4: 'RD32(%s)'}[size] % a
        if k in (OK.IMMEDIATE8, OK.IMMEDIATE16, OK.IMMEDIATE32, OK.IMMEDIATE8TO16, OK.IMMEDIATE8TO32, OK.IMMEDIATE8_2ND):
            v = ins.immediate(i) & ((1 << (8 * size)) - 1)
            return '0x%xu' % v
        raise Unhandled('op kind %d' % k)

    def put(self, ins, i, size, expr):
        k = ins.op_kind(i)
        if k == OK.REGISTER:
            r = ins.op_register(i)
            if r in GPR32: return '%s=%s;' % (GPR32[r], expr)
            if r in GPR16: n = GPR16[r]; return '%s=(%s&0xffff0000u)|(uint16_t)(%s);' % (n, n, expr)
            if r in GPR8L: n = GPR8L[r]; return '%s=(%s&0xffffff00u)|(uint8_t)(%s);' % (n, n, expr)
            if r in GPR8H: n = GPR8H[r]; return '%s=(%s&0xffff00ffu)|((uint32_t)(uint8_t)(%s)<<8);' % (n, n, expr)
            raise Unhandled('reg ' + RNAME[r])
        if k == OK.MEMORY:
            a = self.ea(ins)
            return {1: 'WR8(%s,(uint8_t)(%s));', 2: 'WR16(%s,(uint16_t)(%s));', 4: 'WR32(%s,(uint32_t)(%s));'}[size] % (a, expr)
        raise Unhandled('put kind %d' % k)

    def size_of(self, ins):
        """Operand size of an integer instruction from operand 0 (register or memory)."""
        k = ins.op0_kind
        if k == OK.REGISTER:
            r = ins.op0_register
            if r in GPR32: return 4
            if r in GPR16: return 2
            if r in GPR8L or r in GPR8H: return 1
            raise Unhandled('reg ' + RNAME[r])
        if k == OK.MEMORY:
            n = MEMSIZE.get(ins.memory_size)
            if n in (1, 2, 4):
                return n
            raise Unhandled('memsize')
        raise Unhandled('size')

    def xmm(self, ins, i):
        r = ins.op_register(i)
        if r not in XMM:
            raise Unhandled('xmm ' + RNAME.get(r, '?'))
        return 'x_%d' % XMM[r]                         # a local (xmm_flow)

    # ------------------------------------------------------------------ flags helpers
    def flags_logic(self, r, n, need):
        out = []
        m = (1 << (8 * n)) - 1
        if need & CF: out.append('cf=0;')
        if need & OF: out.append('of=0;')
        if need & AF: out.append('af=0;')
        if need & ZF: out.append('zf=((%s)&0x%xu)==0;' % (r, m))
        if need & SF: out.append('sf=((%s)>>%d)&1;' % (r, 8 * n - 1))
        if need & PF: out.append('pf=X86_PARITY(%s);' % r)
        return out

    def flags_szp(self, r, n, need):
        m = (1 << (8 * n)) - 1
        out = []
        if need & ZF: out.append('zf=((%s)&0x%xu)==0;' % (r, m))
        if need & SF: out.append('sf=((%s)>>%d)&1;' % (r, 8 * n - 1))
        if need & PF: out.append('pf=X86_PARITY(%s);' % r)
        return out

    # ------------------------------------------------------------------ emission
    def emit(self, s):
        self.out.append(s)

    def site(self, va):
        """What the call or exit at va saves and reloads (regflow.py); None: everything."""
        return self.tr.rf.site(self.start, va) if self.tr.rf and not PRESERVE else None

    def checked(self):
        """The registers a ISAAC360_REGCHECK translation checks at this function's exits (0: none)."""
        rf = self.tr.rf
        if not PRESERVE or not rf or self.start not in rf.flows or rf.flows[self.start].opaque:
            return 0
        return 0xff & ~regflow.regs_of(rf.cl[self.start]) & ~regflow.ESP

    def regcheck(self, va):
        m = self.checked()
        return ''.join('if(%s!=e_[%d])x86_regcheck(c,0x%xu,0x%xu,%d,e_[%d],%s);' % (NAMES8[i], i, self.start, va, i, i,
                                                                                    NAMES8[i])
                       for i in range(8) if m >> i & 1)

    def call_direct(self, va, ins, target):
        if not TAG and target == COOKIE_CHECK:
            # the stack check inline: the call only when the cookie differs (it then reports and stops)
            return 'if(ecx!=RD32(0x%xu)){%s}' % (COOKIE, self.call_direct_plain(va, ins, target))
        return self.call_direct_plain(va, ins, target)

    def call_direct_plain(self, va, ins, target):
        ret = va + ins.len
        name = self.tr.func_name(target)
        site = self.site(va)
        if name is None:
            return 'esp-=4;WR32(esp,0x%xu);%s%sx86_call(c,0x%xu);%s%s' % (ret, spill_of(site, True), self.xspill(),
                                                                          target, fill_of(site, va), self.xfill(va))
        reach = getattr(self.tr, 'xmm_reach', {}).get(target, 0xff)
        if FAST:
            # ecx and esp in, eax and esp back in a 64-bit value (fast_note); the rest as before through c->r
            if site is None:
                fill = 'FILL();'
            else:
                fill = ''.join('%s=c->r[%d];' % (NAMES8[i], i) for i in range(8)
                               if site[2] >> i & 1 and i not in (0, 4))
                fill = ('eax=(uint32_t)r_;' if site[2] & 1 else '') + 'esp=(uint32_t)(r_>>32);' + fill
            inline = target in self.tr.inline and (not HOT_CALLERS or self.start in HOT_CALLERS)
            fname = name + ('_fi' if inline else '_f')
            return 'esp-=4;WR32(esp,0x%xu);%s%s{uint64_t r_=%s(c,ecx,esp);%s}%s' % (
                ret, spill_of(site, True), self.xspill(reach), fname, fill, self.xfill(va, reach))
        return 'esp-=4;WR32(esp,0x%xu);%s%s%s(c);%s%s' % (ret, spill_of(site, True), self.xspill(reach), name,
                                                          fill_of(site, va), self.xfill(va, reach))

    def exit_regs(self):
        """FAST: the registers a return writes to the CPU state: its own changes, its callees' (whose returns wrote
        them there, so a register this function saved and restored around such a call must go back), the indirect
        conventions' eax, ecx and edx when it calls through a pointer or an import, and esp; None: all eight (an opaque
        function). The others hold there what they held at entry, so the function never reads them back, where every
        call's entry read the eight registers the previous call's return had just written (a ~40-cycle stall each on
        the console)."""
        return self.tr.exit_mask(self.start)

    def ret_locals(self):
        """A return from this function with its locals (FAST: eax and esp as the value; eax as 0 where the function
        leaves it as it was, which its direct callers then do not read, so it is never read back from the CPU state)."""
        if not FAST:
            return 'return;'
        m = self.exit_regs()
        return 'return X86_RV(%s,esp);' % ('eax' if m is None or m & 1 else '0')

    def tail_fast(self, n, target):
        """FAST: a direct tail call's return: eax from the tail callee where it sets it, else this function's own."""
        m, mt = self.exit_regs(), self.tr.exit_mask(target)
        if mt is None or mt & 1:
            return 'return %s_f(c,ecx,esp);' % n
        mine = 'eax' if m is None or m & 1 else '0'
        return '{uint64_t r_=%s_f(c,ecx,esp);return X86_RV(%s,(uint32_t)(r_>>32));}' % (n, mine)

    def ret_cpu(self):
        """A return after a call that left the registers in the CPU state (an indirect or import tail call)."""
        return 'return X86_CRV(c);' if FAST else 'return;'

    def translate_insn(self, va, ins, nxt_va):
        tr = self.tr
        mn = ins.mnemonic
        name = MNAME[mn]
        need = self.live_out[va] & rf_to_mask(ins.rflags_modified)
        E = self.emit
        cname = CODENAME[ins.code]

        def jump_to(t):
            if t in self.insns and self.insns[t] is not None:
                return 'goto L_%x;' % t
            return 'x86_unreachable(c,0x%xu);' % t

        # ---- control flow
        if mn == M.RET:
            pop = ins.immediate16 if ins.op_count else 0
            trace = 'x86_trace_leave(c,0x%xu,eax);' % self.start if self.start in TRACE else ''
            spill = spill_of(self.site(va))
            m = self.exit_regs() if FAST else None
            if m is not None:
                spill = ''.join('c->r[%d]=%s;' % (i, NAMES8[i]) for i in range(8) if m >> i & 1)
            E('%sesp+=%d;%s%s%s%s' % (self.regcheck(va), 4 + pop, spill, self.xspill(), trace, self.ret_locals()))
            return
        if mn == M.CALL:
            ret = va + ins.len
            direct = ins.op0_kind in (OK.NEAR_BRANCH32, OK.NEAR_BRANCH16)
            iat = ins.op0_kind == OK.MEMORY and ins.memory_base == R.NONE and ins.memory_index == R.NONE
            if ((direct and tr.is_setjmp(ins.near_branch_target)) or
                    (iat and tr.is_setjmp_import(ins.memory_displacement & 0xffffffff))):
                # setjmp (x86.h X86Jmp): the host's, here, so a longjmp comes back into this function; the guest's
                # callee-saved registers and esp come back from the record (the locals changed since are lost), eax
                # takes longjmp's value; the call's net esp is 0 (cdecl, the caller pops the buffer)
                E('{X86Jmp* j_=x86_setjmp_at(c,RD32(esp),esp,0x%xu,ebx,ebp,esi,edi);if(setjmp(j_->host)){'
                  'eax=j_->value;ebx=j_->ebx;ebp=j_->ebp;esi=j_->esi;edi=j_->edi;esp=j_->esp;}else eax=0;}'
                  ' /* setjmp */' % ret)
                return
            math = (tr.inline_math_of_thunk(ins.near_branch_target) if direct else
                    tr.inline_math_of_slot(ins.memory_displacement & 0xffffffff) if iat else None)
            if math and not TAG:
                # cdecl: the argument stays where the caller pushed it, the result goes on the x87 stack; nothing
                # else changes, so no registers go through the CPU state
                E('%s /* %s, inline */' % (INLINE_MATH[math], math))
                return
            if direct:
                E(self.call_direct(va, ins, ins.near_branch_target))
                return
            if iat:
                slot = ins.memory_displacement & 0xffffffff
                if slot in tr.imports:
                    site = self.site(va)
                    E('esp-=4;WR32(esp,0x%xu);%s%sx86_import(c,0x%xu);%s%s /* %s */' % (
                        ret, spill_of(site, True), self.xspill(), slot, fill_of(site, va), self.xfill(va),
                        tr.imports[slot]))
                    return
            tgt = self.get(ins, 0, 4)
            site = self.site(va)
            E('{uint32_t t_=%s;esp-=4;WR32(esp,0x%xu);%s%sX86_ICALL(c,t_);%s%s}' % (
                tgt, ret, spill_of(site, True), self.xspill(), fill_of(site, va), self.xfill(va)))
            return
        if ins.flow_control == FC.CONDITIONAL_BRANCH:
            t = ins.near_branch_target
            if name in ('JECXZ', 'JCXZ'):
                E('if(ecx==0) %s' % jump_to(t))
                return
            if name in ('LOOP', 'LOOPE', 'LOOPNE'):
                extra = {'LOOP': '', 'LOOPE': '&&zf', 'LOOPNE': '&&!zf'}[name]
                E('ecx--; if(ecx!=0%s) %s' % (extra, jump_to(t)))
                return
            cc = cond_of(name)
            E('if(%s) %s' % (self.fused.pop(va, COND[cc]), jump_to(t)))
            return
        if mn == M.JMP:
            if ins.op0_kind in (OK.NEAR_BRANCH32, OK.NEAR_BRANCH16):
                t = ins.near_branch_target
                s = self.succ[va][0]
                if isinstance(s, tuple):
                    n = tr.func_name(t)
                    sp = self.regcheck(va) + spill_of(self.site(va), True) + self.xspill()
                    if n and FAST:
                        E(sp + self.tail_fast(n, t))
                    else:
                        E('%s%s(c);%s' % (sp, n, self.ret_cpu()) if n else
                          '%sx86_call(c,0x%xu);%s' % (sp, t, self.ret_cpu()))
                else:
                    E(jump_to(t))
                return
            tbl = tr.jump_tables.get(va)
            if ins.op0_kind == OK.MEMORY and ins.memory_base == R.NONE and ins.memory_index == R.NONE:
                slot = ins.memory_displacement & 0xffffffff
                if slot in tr.imports:
                    E('%s%s%sx86_import(c,0x%xu);%s /* %s */' % (self.regcheck(va), spill_of(self.site(va), True),
                                                                  self.xspill(), slot, self.ret_cpu(), tr.imports[slot]))
                    return
            tgt = self.get(ins, 0, 4)
            if tbl:
                cases = ''.join('case 0x%xu:%s' % (t, jump_to(t)) for t in sorted(set(tbl)))
                E('switch(%s){%sdefault:x86_bad_jump(c,0x%xu,%s);}' % (tgt, cases, va, tgt))
            else:
                E('{uint32_t t_=%s;%s%s%sX86_ICALL(c,t_);%s}' % (tgt, self.regcheck(va), spill_of(self.site(va), True),
                                                                 self.xspill(), self.ret_cpu()))
            return
        if mn == M.INT3:
            E('x86_unreachable(c,0x%xu);' % va)
            return
        if mn in (M.NOP, M.WAIT, M.PAUSE, M.LFENCE, M.MFENCE, M.SFENCE, M.PREFETCHNTA, M.PREFETCHT0, M.PREFETCHT1,
                  M.PREFETCHT2, M.EMMS):
            return

        # ---- data movement
        if mn == M.MOV:
            k0, k1 = ins.op0_kind, ins.op1_kind
            if (k0 == OK.REGISTER and ins.op0_register in (R.ES, R.CS, R.SS, R.DS, R.FS, R.GS)) or \
               (k1 == OK.REGISTER and ins.op1_register in (R.ES, R.CS, R.SS, R.DS, R.FS, R.GS)):
                raise Unhandled('segment mov')
            n = self.size_of(ins)
            E(self.put(ins, 0, n, self.get(ins, 1, n)))
            return
        if mn == M.LEA:
            E('%s=%s;' % (GPR32[ins.op0_register], self.ea(ins)) if ins.op0_register in GPR32 else
              self.put(ins, 0, 2, self.ea(ins)))
            return
        if mn in (M.MOVZX, M.MOVSX):
            n = MEMSIZE[ins.memory_size] if ins.op1_kind == OK.MEMORY else (1 if ins.op1_register in GPR8L or ins.op1_register in GPR8H else 2)
            v = self.get(ins, 1, n)
            if mn == M.MOVSX:
                v = '(uint32_t)(int32_t)(%s)(%s)' % ('int8_t' if n == 1 else 'int16_t', v)
            d = 4 if ins.op0_register in GPR32 else 2
            E(self.put(ins, 0, d, v))
            return
        if mn == M.PUSH:
            if ins.op0_kind == OK.REGISTER and ins.op0_register not in GPR32:
                raise Unhandled('push ' + RNAME[ins.op0_register])
            v = self.get(ins, 0, 4)
            if ins.op0_kind in (OK.IMMEDIATE8TO32, OK.IMMEDIATE32, OK.IMMEDIATE8):
                v = '0x%xu' % (ins.immediate(0) & 0xffffffff)
            E('{uint32_t v_=%s;esp-=4;WR32(esp,v_);}' % v)
            return
        if mn == M.POP:
            if ins.op0_kind == OK.REGISTER:
                if ins.op0_register not in GPR32:
                    raise Unhandled('pop ' + RNAME[ins.op0_register])
                r = GPR32[ins.op0_register]
                E('{uint32_t v_=RD32(esp);esp+=4;%s=v_;}' % r)
            else:
                E('{uint32_t v_=RD32(esp);esp+=4;%s}' % self.put(ins, 0, 4, 'v_'))
            return
        if mn == M.XCHG:
            n = self.size_of(ins)
            E('{uint32_t a_=%s,b_=%s;%s%s}' % (self.get(ins, 0, n), self.get(ins, 1, n), self.put(ins, 0, n, 'b_'), self.put(ins, 1, n, 'a_')))
            return
        if mn == M.CDQ:
            E('edx=(uint32_t)((int32_t)eax>>31);')
            return
        if mn == M.CWDE:
            E('eax=(uint32_t)(int32_t)(int16_t)eax;')
            return
        if mn == M.CBW:
            E('eax=(eax&0xffff0000u)|(uint16_t)(int16_t)(int8_t)eax;')
            return
        if mn == M.LEAVE:
            E('esp=ebp;ebp=RD32(esp);esp+=4;')
            return
        if mn == M.LAHF:
            E('eax=(eax&0xffff00ffu)|((uint32_t)((sf<<7)|(zf<<6)|(af<<4)|(pf<<2)|2|cf)<<8);')
            return
        if mn == M.SAHF:
            E('{uint32_t h_=(eax>>8)&0xff;sf=(h_>>7)&1;zf=(h_>>6)&1;af=(h_>>4)&1;pf=(h_>>2)&1;cf=h_&1;}')
            return
        if mn == M.PUSHFD:
            E('{uint32_t f_=2|cf|(pf<<2)|(af<<4)|(zf<<6)|(sf<<7)|(c->df<<10)|(of<<11);esp-=4;WR32(esp,f_);}')
            return
        if mn == M.POPFD:
            E('{uint32_t f_=RD32(esp);esp+=4;cf=f_&1;pf=(f_>>2)&1;af=(f_>>4)&1;zf=(f_>>6)&1;sf=(f_>>7)&1;c->df=(f_>>10)&1;of=(f_>>11)&1;}')
            return
        if mn == M.PUSHAD:
            E('{uint32_t s_=esp;esp-=32;WR32(esp+28,eax);WR32(esp+24,ecx);WR32(esp+20,edx);WR32(esp+16,ebx);WR32(esp+12,s_);WR32(esp+8,ebp);WR32(esp+4,esi);WR32(esp,edi);}')
            return
        if mn == M.POPAD:
            E('edi=RD32(esp);esi=RD32(esp+4);ebp=RD32(esp+8);ebx=RD32(esp+16);edx=RD32(esp+20);ecx=RD32(esp+24);eax=RD32(esp+28);esp+=32;')
            return
        if mn in (M.CLD, M.STD):
            E('c->df=%d;' % (1 if mn == M.STD else 0))
            return
        if mn in (M.CLC, M.STC, M.CMC):
            E({M.CLC: 'cf=0;', M.STC: 'cf=1;', M.CMC: 'cf=!cf;'}[mn])
            return
        if mn == M.BSWAP:
            r = GPR32[ins.op0_register]
            E('%s=__builtin_bswap32(%s);' % (r, r))
            return
        if name.startswith('SET'):
            cc = cond_of(name)
            E(self.put(ins, 0, 1, '(%s)?1:0' % self.fused.pop(va, COND[cc])))
            return
        if name.startswith('CMOV'):
            cc = cond_of(name)
            n = 4 if ins.op0_register in GPR32 else 2
            E('if(%s){%s}' % (self.fused.pop(va, COND[cc]), self.put(ins, 0, n, self.get(ins, 1, n))))
            return

        # ---- integer arithmetic
        if mn in (M.ADD, M.SUB, M.CMP, M.ADC, M.SBB):
            n = self.size_of(ins)
            m = (1 << (8 * n)) - 1
            T = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}[n]
            a, b = self.get(ins, 0, n), self.get(ins, 1, n)
            if mn == M.CMP and va in self.fusable:
                return                                        # folded into the consumer
            out = ['{%s a_=%s,b_=%s;' % (T, a, b)]
            if mn == M.ADD: out.append('%s r_=(%s)(a_+b_);' % (T, T))
            elif mn == M.ADC: out.append('%s r_=(%s)(a_+b_+cf);' % (T, T))
            elif mn == M.SBB: out.append('%s r_=(%s)(a_-b_-cf);' % (T, T))
            else: out.append('%s r_=(%s)(a_-b_);' % (T, T))
            fl = []
            sb = 8 * n - 1
            if need & CF:
                fl.append({M.ADD: 'cf=r_<a_;', M.ADC: 'cf=((uint64_t)a_+b_+cf)>0x%xu;' % m, M.SUB: 'cf=a_<b_;', M.CMP: 'cf=a_<b_;',
                           M.SBB: 'cf=(uint64_t)a_<(uint64_t)b_+cf;'}[mn])
            if need & OF:
                if mn in (M.ADD, M.ADC): fl.append('of=((~(a_^b_)&(a_^r_))>>%d)&1;' % sb)
                else: fl.append('of=(((a_^b_)&(a_^r_))>>%d)&1;' % sb)
            if need & AF: fl.append('af=((a_^b_^r_)>>4)&1;')
            # cf must be computed before r_ is stored only for adc/sbb which read the old cf: done above with r_
            out += self.flags_szp('r_', n, need)
            out = out[:2] + [f for f in fl] + out[2:]
            if mn != M.CMP:
                out.append(self.put(ins, 0, n, 'r_'))
            out.append('}')
            if mn in (M.ADC, M.SBB) and need & CF:
                # the carry formula reads the old cf: compute it before r_ uses... r_ already used old cf; reorder
                pass
            E(''.join(out))
            return
        if mn in (M.AND, M.OR, M.XOR, M.TEST):
            n = self.size_of(ins)
            T = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}[n]
            if mn == M.TEST and va in self.fusable:
                return
            if mn == M.XOR and ins.op0_kind == OK.REGISTER and ins.op1_kind == OK.REGISTER and ins.op0_register == ins.op1_register:
                E(self.put(ins, 0, n, '0') + ''.join(self.flags_logic('0u', n, need)))
                return
            op = {M.AND: '&', M.OR: '|', M.XOR: '^', M.TEST: '&'}[mn]
            out = '{%s r_=(%s)(%s%s%s);' % (T, T, self.get(ins, 0, n), op, self.get(ins, 1, n))
            out += ''.join(self.flags_logic('r_', n, need))
            if mn != M.TEST:
                out += self.put(ins, 0, n, 'r_')
            E(out + '}')
            return
        if mn in (M.INC, M.DEC):
            n = self.size_of(ins)
            T = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}[n]
            sm = 1 << (8 * n - 1)
            out = '{%s a_=%s;%s r_=(%s)(a_%s1);' % (T, self.get(ins, 0, n), T, T, '+' if mn == M.INC else '-')
            if need & OF: out += 'of=r_==0x%xu;' % sm if mn == M.INC else 'of=a_==0x%xu;' % sm
            if need & AF: out += 'af=((a_^r_^1)>>4)&1;'
            out += ''.join(self.flags_szp('r_', n, need))
            E(out + self.put(ins, 0, n, 'r_') + '}')
            return
        if mn in (M.NEG, M.NOT):
            n = self.size_of(ins)
            T = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}[n]
            if mn == M.NOT:
                E(self.put(ins, 0, n, '~%s' % self.get(ins, 0, n)))
                return
            sm = 1 << (8 * n - 1)
            out = '{%s a_=%s;%s r_=(%s)(0u-a_);' % (T, self.get(ins, 0, n), T, T)
            if need & CF: out += 'cf=a_!=0;'
            if need & OF: out += 'of=a_==0x%xu;' % sm
            if need & AF: out += 'af=((a_^r_)>>4)&1;'
            out += ''.join(self.flags_szp('r_', n, need))
            E(out + self.put(ins, 0, n, 'r_') + '}')
            return
        if mn in (M.SHL, M.SHR, M.SAR, M.ROL, M.ROR, M.SAL):
            n = self.size_of(ins)
            T = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}[n]
            bits = 8 * n
            cnt = self.get(ins, 1, 1) if ins.op1_kind == OK.REGISTER else '%du' % (ins.immediate(1) & 0xff)
            out = '{%s a_=%s;uint32_t k_=(%s)&31;if(k_){%s r_;' % (T, self.get(ins, 0, n), cnt, T)
            if mn in (M.SHL, M.SAL):
                out += 'r_=(%s)((uint32_t)a_<<k_);' % T
                if need & CF: out += 'cf=k_<=%d?(((uint32_t)a_>>(%d-k_))&1):0;' % (bits, bits)
                if need & OF: out += 'of=((r_>>%d)&1)^(k_<=%d?(((uint32_t)a_>>(%d-k_))&1):0);' % (bits - 1, bits, bits)
            elif mn == M.SHR:
                out += 'r_=(%s)(k_<%d?((uint32_t)a_>>k_):0);' % (T, bits)
                if need & CF: out += 'cf=((uint32_t)a_>>(k_-1))&1;'
                if need & OF: out += 'of=(a_>>%d)&1;' % (bits - 1)
            elif mn == M.SAR:
                ST = {1: 'int8_t', 2: 'int16_t', 4: 'int32_t'}[n]
                out += 'r_=(%s)((int32_t)(%s)a_>>(k_<%d?k_:%d));' % (T, ST, bits, bits - 1)
                if need & CF: out += 'cf=((int32_t)(%s)a_>>(k_-1<%d?k_-1:%d))&1;' % (ST, bits, bits - 1)
                if need & OF: out += 'of=0;'
            elif mn == M.ROL:
                out += 'uint32_t q_=k_%%%d;r_=(%s)(q_?(((uint32_t)a_<<q_)|((uint32_t)a_>>(%d-q_))):a_);' % (bits, T, bits)
                if need & CF: out += 'cf=r_&1;'
                if need & OF: out += 'of=((r_>>%d)&1)^(r_&1);' % (bits - 1)
            elif mn == M.ROR:
                out += 'uint32_t q_=k_%%%d;r_=(%s)(q_?(((uint32_t)a_>>q_)|((uint32_t)a_<<(%d-q_))):a_);' % (bits, T, bits)
                if need & CF: out += 'cf=(r_>>%d)&1;' % (bits - 1)
                if need & OF: out += 'of=((r_>>%d)^(r_>>%d))&1;' % (bits - 1, bits - 2)
            if mn not in (M.ROL, M.ROR):
                out += ''.join(self.flags_szp('r_', n, need))
                if need & AF: out += 'af=0;'
            out += self.put(ins, 0, n, 'r_') + '}}'
            E(out)
            return
        if mn in (M.SHLD, M.SHRD):
            if self.size_of(ins) != 4: raise Unhandled('shld16')
            cnt = self.get(ins, 2, 1) if ins.op2_kind == OK.REGISTER else '%du' % (ins.immediate(2) & 0xff)
            a, b = self.get(ins, 0, 4), self.get(ins, 1, 4)
            if mn == M.SHLD:
                core = 'r_=(a_<<k_)|(b_>>(32-k_));'
                cfx = 'cf=(a_>>(32-k_))&1;'
            else:
                core = 'r_=(a_>>k_)|(b_<<(32-k_));'
                cfx = 'cf=(a_>>(k_-1))&1;'
            out = '{uint32_t a_=%s,b_=%s,k_=(%s)&31;if(k_){uint32_t r_;%s' % (a, b, cnt, core)
            if need & CF: out += cfx
            if need & OF: out += 'of=((r_^a_)>>31)&1;'
            out += ''.join(self.flags_szp('r_', 4, need))
            E(out + self.put(ins, 0, 4, 'r_') + '}}')
            return
        if mn in (M.RCR, M.RCL):
            n = self.size_of(ins)
            if n != 4 or ins.op1_kind == OK.REGISTER or (ins.immediate(1) & 31) != 1:
                raise Unhandled('rcx')
            a = self.get(ins, 0, 4)
            if mn == M.RCR:
                E('{uint32_t a_=%s;uint32_t r_=(a_>>1)|((uint32_t)cf<<31);%sof=((r_>>31)^(r_>>30))&1;cf=a_&1;%s}' % (a, '', self.put(ins, 0, 4, 'r_')))
            else:
                E('{uint32_t a_=%s;uint32_t r_=(a_<<1)|cf;cf=a_>>31;of=(r_>>31)^cf;%s}' % (a, self.put(ins, 0, 4, 'r_')))
            return
        if mn == M.IMUL:
            if ins.op_count == 1:
                n = self.size_of(ins)
                if n == 4:
                    E('{int64_t p_=(int64_t)(int32_t)eax*(int32_t)%s;eax=(uint32_t)p_;edx=(uint32_t)((uint64_t)p_>>32);cf=of=(p_!=(int32_t)p_);}' % self.get(ins, 0, 4))
                elif n == 1:
                    E('{int32_t p_=(int8_t)eax*(int8_t)%s;eax=(eax&0xffff0000u)|(uint16_t)p_;cf=of=(p_!=(int8_t)p_);}' % self.get(ins, 0, 1))
                else:
                    E('{int32_t p_=(int16_t)eax*(int16_t)%s;eax=(eax&0xffff0000u)|(uint16_t)p_;edx=(edx&0xffff0000u)|(uint16_t)(p_>>16);cf=of=(p_!=(int16_t)p_);}' % self.get(ins, 0, 2))
                return
            n = 4 if ins.op0_register in GPR32 else 2
            if n != 4: raise Unhandled('imul16')
            if ins.op_count == 2:
                a, b = self.get(ins, 0, 4), self.get(ins, 1, 4)
            else:
                a, b = self.get(ins, 1, 4), '0x%xu' % (ins.immediate(2) & 0xffffffff)
            out = '{int64_t p_=(int64_t)(int32_t)%s*(int32_t)%s;' % (a, b)
            if need & (CF | OF): out += 'cf=of=(p_!=(int32_t)p_);'
            if need & ZF: out += 'zf=((uint32_t)p_)==0;'
            if need & SF: out += 'sf=((uint32_t)p_)>>31;'
            if need & PF: out += 'pf=X86_PARITY((uint32_t)p_);'
            E(out + self.put(ins, 0, 4, '(uint32_t)p_') + '}')
            return
        if mn == M.MUL:
            n = self.size_of(ins)
            if n == 4:
                E('{uint64_t p_=(uint64_t)eax*%s;eax=(uint32_t)p_;edx=(uint32_t)(p_>>32);cf=of=(edx!=0);}' % self.get(ins, 0, 4))
            elif n == 1:
                E('{uint32_t p_=(uint8_t)eax*(uint32_t)%s;eax=(eax&0xffff0000u)|(uint16_t)p_;cf=of=(p_>>8)!=0;}' % self.get(ins, 0, 1))
            else:
                E('{uint32_t p_=(uint16_t)eax*(uint32_t)%s;eax=(eax&0xffff0000u)|(uint16_t)p_;edx=(edx&0xffff0000u)|(p_>>16);cf=of=(p_>>16)!=0;}' % self.get(ins, 0, 2))
            return
        if mn in (M.DIV, M.IDIV):
            n = self.size_of(ins)
            d = self.get(ins, 0, n)
            if n == 4:
                if mn == M.DIV:
                    E('{uint32_t d_=%s;uint64_t v_=((uint64_t)edx<<32)|eax;if(!d_)x86_unimpl(c,0x%xu,"divide by zero");eax=(uint32_t)(v_/d_);edx=(uint32_t)(v_%%d_);}' % (d, va))
                else:
                    E('{int32_t d_=(int32_t)%s;int64_t v_=(int64_t)(((uint64_t)edx<<32)|eax);if(!d_)x86_unimpl(c,0x%xu,"divide by zero");eax=(uint32_t)(int32_t)(v_/d_);edx=(uint32_t)(int32_t)(v_%%d_);}' % (d, va))
            elif n == 1:
                if mn == M.DIV:
                    E('{uint32_t d_=%s,v_=(uint16_t)eax;if(!d_)x86_unimpl(c,0x%xu,"divide by zero");eax=(eax&0xffff0000u)|((v_%%d_)<<8)|(uint8_t)(v_/d_);}' % (d, va))
                else:
                    E('{int32_t d_=(int8_t)%s,v_=(int16_t)eax;if(!d_)x86_unimpl(c,0x%xu,"divide by zero");eax=(eax&0xffff0000u)|((uint32_t)(uint8_t)(v_%%d_)<<8)|(uint8_t)(v_/d_);}' % (d, va))
            else:
                if mn == M.DIV:
                    E('{uint32_t d_=%s,v_=((edx&0xffff)<<16)|(eax&0xffff);if(!d_)x86_unimpl(c,0x%xu,"divide by zero");eax=(eax&0xffff0000u)|(uint16_t)(v_/d_);edx=(edx&0xffff0000u)|(uint16_t)(v_%%d_);}' % (d, va))
                else:
                    E('{int32_t d_=(int16_t)%s,v_=(int32_t)(((edx&0xffff)<<16)|(eax&0xffff));if(!d_)x86_unimpl(c,0x%xu,"divide by zero");eax=(eax&0xffff0000u)|(uint16_t)(v_/d_);edx=(edx&0xffff0000u)|(uint16_t)(v_%%d_);}' % (d, va))
            return
        if mn in (M.BT, M.BTS, M.BTR, M.BTC):
            n = self.size_of(ins)
            if n == 2 and ins.op0_kind == OK.REGISTER:
                # a 16-bit register's bit (bts ax,cx in Repentance+): the offset taken modulo 16
                bitx = self.get(ins, 1, 2) if ins.op1_kind == OK.REGISTER else '0x%xu' % (ins.immediate(1) & 0xff)
                op = {M.BT: '', M.BTS: self.put(ins, 0, 2, 'v_|m_'), M.BTR: self.put(ins, 0, 2, 'v_&~m_'), M.BTC: self.put(ins, 0, 2, 'v_^m_')}[mn]
                E('{uint32_t v_=%s,m_=1u<<((%s)&15);cf=(v_&m_)!=0;%s}' % (self.get(ins, 0, 2), bitx, op))
                return
            if n != 4: raise Unhandled('bt16')
            if ins.op0_kind == OK.MEMORY and ins.op1_kind == OK.REGISTER:
                # bit string addressing
                a = self.ea(ins)
                bit = GPR32[ins.op1_register]
                op = {M.BT: '', M.BTS: 'WR32(p_,v_|m_);', M.BTR: 'WR32(p_,v_&~m_);', M.BTC: 'WR32(p_,v_^m_);'}[mn]
                E('{int32_t o_=(int32_t)%s;uint32_t p_=%s+(uint32_t)((o_>>5)*4);uint32_t v_=RD32(p_),m_=1u<<(o_&31);cf=(v_&m_)!=0;%s}' % (bit, a, op))
                return
            bitx = self.get(ins, 1, 4) if ins.op1_kind == OK.REGISTER else '0x%xu' % (ins.immediate(1) & 0xff)
            op = {M.BT: '', M.BTS: self.put(ins, 0, 4, 'v_|m_'), M.BTR: self.put(ins, 0, 4, 'v_&~m_'), M.BTC: self.put(ins, 0, 4, 'v_^m_')}[mn]
            E('{uint32_t v_=%s,m_=1u<<((%s)&31);cf=(v_&m_)!=0;%s}' % (self.get(ins, 0, 4), bitx, op))
            return
        if mn in (M.BSF, M.BSR):
            v = self.get(ins, 1, 4)
            if mn == M.BSF:
                E('{uint32_t v_=%s;zf=v_==0;if(v_)%s}' % (v, self.put(ins, 0, 4, '__builtin_ctz(v_)')))
            else:
                E('{uint32_t v_=%s;zf=v_==0;if(v_)%s}' % (v, self.put(ins, 0, 4, '31-__builtin_clz(v_)')))
            return
        if mn == M.XADD:
            n = self.size_of(ins)
            if n != 4: raise Unhandled('xadd')
            out = '{uint32_t a_=%s,b_=%s,r_=a_+b_;' % (self.get(ins, 0, 4), self.get(ins, 1, 4))
            if need & CF: out += 'cf=r_<a_;'
            if need & OF: out += 'of=((~(a_^b_)&(a_^r_))>>31)&1;'
            out += ''.join(self.flags_szp('r_', 4, need))
            E(out + self.put(ins, 1, 4, 'a_') + self.put(ins, 0, 4, 'r_') + '}')
            return
        if mn == M.CMPXCHG:
            n = self.size_of(ins)
            if n != 4: raise Unhandled('cmpxchg')
            # flags as CMP eax, dest; then the exchange
            E('{uint32_t a_=eax,b_=%s,r_=a_-b_;cf=a_<b_;of=(((a_^b_)&(a_^r_))>>31)&1;af=((a_^b_^r_)>>4)&1;zf=r_==0;sf=r_>>31;pf=X86_PARITY(r_);'
              'if(zf){%s}else eax=b_;}' % (self.get(ins, 0, 4), self.put(ins, 0, 4, self.get(ins, 1, 4))))
            return
        if mn == M.CMPXCHG8B:
            # edx:eax against the quadword: equal, ecx:ebx stored and ZF set; else the quadword to edx:eax, ZF clear
            a = self.ea(ins)
            E('{uint32_t p_=%s,lo_=RD32(p_),hi_=RD32(p_+4u);zf=lo_==eax&&hi_==edx;'
              'if(zf){WR32(p_,ebx);WR32(p_+4u,ecx);}else{eax=lo_;edx=hi_;}}' % a)
            return
        if mn == M.CPUID:
            E('SPILL();x86_cpuid(c);FILL();')
            return
        if mn == M.RDTSC:
            E('SPILL();x86_unimpl(c,0x%xu,"rdtsc");' % va)
            return

        # ---- string instructions
        if cname.startswith(('STOSB', 'STOSW', 'STOSD', 'MOVSB_', 'MOVSW_', 'MOVSD_M32', 'CMPSB', 'SCASB', 'LODSB', 'LODSD')):
            rep = ins.has_rep_prefix or ins.has_repe_prefix
            repne = ins.has_repne_prefix
            step = 'c->df?-%d:%d'
            if mn in (M.STOSB, M.STOSW, M.STOSD):
                n = {M.STOSB: 1, M.STOSW: 2, M.STOSD: 4}[mn]
                body = '%s;edi+=(%s);' % ({1: 'WR8(edi,(uint8_t)eax)', 2: 'WR16(edi,(uint16_t)eax)', 4: 'WR32(edi,eax)'}[n], step % (n, n))
            elif mn in (M.MOVSB, M.MOVSW, M.MOVSD):
                n = {M.MOVSB: 1, M.MOVSW: 2, M.MOVSD: 4}[mn]
                body = '%s;esi+=(%s);edi+=(%s);' % ({1: 'WR8(edi,RD8(esi))', 2: 'WR16(edi,RD16(esi))', 4: 'WR32(edi,RD32(esi))'}[n],
                                                    step % (n, n), step % (n, n))
            elif mn == M.LODSB:
                body = 'eax=(eax&0xffffff00u)|RD8(esi);esi+=(%s);' % (step % (1, 1))
                rep = False
            elif mn == M.LODSD:
                body = 'eax=RD32(esi);esi+=(%s);' % (step % (4, 4))
                rep = False
            elif mn == M.CMPSB:
                body = '{uint8_t a_=RD8(esi),b_=RD8(edi);uint8_t r_=a_-b_;cf=a_<b_;zf=r_==0;sf=r_>>7;of=(((a_^b_)&(a_^r_))>>7)&1;pf=X86_PARITY(r_);esi+=(%s);edi+=(%s);}' % (step % (1, 1), step % (1, 1))
                if rep or repne:
                    E('while(ecx){%secx--;if(%szf)break;}' % (body, '' if repne else '!'))
                    return
                E(body)
                return
            elif mn == M.SCASB:
                body = '{uint8_t a_=(uint8_t)eax,b_=RD8(edi);uint8_t r_=a_-b_;cf=a_<b_;zf=r_==0;sf=r_>>7;of=(((a_^b_)&(a_^r_))>>7)&1;pf=X86_PARITY(r_);edi+=(%s);}' % (step % (1, 1))
                if rep or repne:
                    E('while(ecx){%secx--;if(%szf)break;}' % (body, '' if repne else '!'))
                    return
                E(body)
                return
            else:
                raise Unhandled('string ' + name)
            if rep:
                E('while(ecx){%secx--;}' % body)
            else:
                E(body)
            return

        # ---- SSE / SSE2
        r = self.sse(va, ins, name, cname, need)
        if r is not None:
            E(r)
            return
        r = self.x87(va, ins, name, cname)
        if r is not None:
            E(r)
            return
        raise Unhandled(name)

    # ------------------------------------------------------------------ SSE
    def xsrc(self, ins, i, bits):
        """Source operand i as an X86Xmm lvalue/temporary name; memory is loaded into a temporary s_ (a double from the
        image's constant data as its value: ro_double)."""
        if ins.op_kind(i) == OK.REGISTER:
            return None, self.xmm(ins, i)
        a = self.ea(ins)
        if bits == 32: return 'X86Xmm s_;s_.u[0]=RD32(%s);' % a, 's_'
        if bits == 64:
            k = self.ro_double(ins, a)
            if k is not None:
                return 'X86Xmm s_;s_.d[0]=%s;' % k, 's_'
            return 'X86Xmm s_;s_.q[0]=RD64(%s);' % a, 's_'
        return 'X86Xmm s_;RDX(%s,&s_);' % a, 's_'

    # A double from the image's constant data, as a value: on the console a load of the game's little-endian double
    # goes through a GPR and memory into a float register (a load-hit-store), where a constant is a plain lfd from
    # .rodata. An absolute address becomes its double; [r*8+K] over a two-entry table (MSVC's unsigned-int conversion:
    # shr r,31 then addsd xmm,[r*8+K] with K = {0.0, 2^32}) a select of the two, the load kept for any other r.
    @staticmethod
    def double_literal(q):
        d = struct.unpack('<d', struct.pack('<Q', q))[0]
        if d != d or d in (float('inf'), float('-inf')):
            return 'Q2D(0x%xull)' % q
        return d.hex()

    def ro_q(self, ins, off=0):
        lo, hi = self.ro_const(ins, off), self.ro_const(ins, off + 4)
        return None if lo is None or hi is None else hi << 32 | lo

    def ro_double(self, ins, ea):
        if getattr(self, 'no_fold', False) or not FOLD_DOUBLES:
            return None
        q = self.ro_q(ins)
        if q is not None:
            return self.double_literal(q)
        if (ins.memory_base == R.NONE and ins.memory_index_scale == 8 and ins.memory_index in GPR32 and
                ins.memory_segment not in (R.FS, R.GS)):
            k = ins.memory_displacement & 0xffffffff
            lo, hi = self.tr.img.ro_u32(k), self.tr.img.ro_u32(k + 4)
            lo2, hi2 = self.tr.img.ro_u32(k + 8), self.tr.img.ro_u32(k + 12)
            if None in (lo, hi, lo2, hi2) or k in self.tr.imports:
                return None
            r = GPR32[ins.memory_index]
            return '((%s)<=1u?((%s)?%s:%s):Q2D(RD64(%s)))' % (r, r, self.double_literal(hi2 << 32 | lo2),
                                                              self.double_literal(hi << 32 | lo), ea)
        return None

    def sse(self, va, ins, name, cname, need):
        if name.startswith('V'):
            return 'x86_unimpl(c,0x%xu,"%s");' % (va, name)            # AVX: behind CPUID, never taken
        if not SFO:
            return self.sse_x(va, ins, name, cname, need)
        r = self.sse_scalar(va, ins)                                   # lane 0 in xs_N where cheaper
        if r is not None:
            return r
        r = self.sse_x(va, ins, name, cname, need)
        if r is None:
            return None
        pre, wr = self.sse_other(ins)                                  # lane 0 back in x_N first
        for n in range(8):
            if wr >> n & 1:
                self.xst[n] = self.XC
        return pre + r

    def sse_x(self, va, ins, name, cname, need):
        mn = ins.mnemonic
        k0, k1 = ins.op0_kind, ins.op1_kind if ins.op_count > 1 else None
        def dst(): return self.xmm(ins, 0)
        if mn in (M.COMISS, M.UCOMISS, M.COMISD, M.UCOMISD) and va in self.fusable:
            return ''                                                 # folded into the consumer (find_fusions)
        # moves
        if mn in (M.MOVAPS, M.MOVUPS, M.MOVDQA, M.MOVDQU, M.MOVAPD, M.MOVUPD, M.LDDQU):
            if k0 == OK.MEMORY:
                return 'WRX(%s,&%s);' % (self.ea(ins), self.xmm(ins, 1))
            if k1 == OK.MEMORY:
                return 'RDX(%s,&%s);' % (self.ea(ins), dst())
            return '%s=%s;' % (dst(), self.xmm(ins, 1))
        if mn == M.MOVSS:
            if k0 == OK.MEMORY: return 'WR32(%s,%s.u[0]);' % (self.ea(ins), self.xmm(ins, 1))
            if k1 == OK.MEMORY: return '{X86Xmm* d_=&%s;d_->u[0]=RD32(%s);d_->u[1]=d_->u[2]=d_->u[3]=0;}' % (dst(), self.ea(ins))
            return '%s.u[0]=%s.u[0];' % (dst(), self.xmm(ins, 1))
        if mn == M.MOVSD and cname.startswith('MOVSD_XMM'):
            if k0 == OK.MEMORY: return 'WR64(%s,%s.q[0]);' % (self.ea(ins), self.xmm(ins, 1))
            if k1 == OK.MEMORY:
                q = self.ro_q(ins) if FOLD_DOUBLES and not getattr(self, 'no_fold', False) else None
                if q is not None:                                     # a constant of the image (ro_double)
                    return '{X86Xmm* d_=&%s;d_->q[0]=0x%xull;d_->q[1]=0;}' % (dst(), q)
                return '{X86Xmm* d_=&%s;d_->q[0]=RD64(%s);d_->q[1]=0;}' % (dst(), self.ea(ins))
            return '%s.q[0]=%s.q[0];' % (dst(), self.xmm(ins, 1))
        if mn == M.MOVD:
            if k0 == OK.REGISTER and ins.op0_register in XMM:
                return '{X86Xmm* d_=&%s;d_->u[0]=%s;d_->u[1]=d_->u[2]=d_->u[3]=0;}' % (dst(), self.get(ins, 1, 4))
            return self.put(ins, 0, 4, '%s.u[0]' % self.xmm(ins, 1))
        if mn == M.MOVQ:
            if k0 == OK.MEMORY: return 'WR64(%s,%s.q[0]);' % (self.ea(ins), self.xmm(ins, 1))
            if k1 == OK.MEMORY: return '{X86Xmm* d_=&%s;d_->q[0]=RD64(%s);d_->q[1]=0;}' % (dst(), self.ea(ins))
            return '{X86Xmm* d_=&%s;d_->q[0]=%s.q[0];d_->q[1]=0;}' % (dst(), self.xmm(ins, 1))
        if mn in (M.MOVLPD, M.MOVLPS):
            if k0 == OK.MEMORY: return 'WR64(%s,%s.q[0]);' % (self.ea(ins), self.xmm(ins, 1))
            return '%s.q[0]=RD64(%s);' % (dst(), self.ea(ins))
        if mn in (M.MOVHPD, M.MOVHPS):
            if k0 == OK.MEMORY: return 'WR64(%s,%s.q[1]);' % (self.ea(ins), self.xmm(ins, 1))
            return '%s.q[1]=RD64(%s);' % (dst(), self.ea(ins))
        if mn == M.MOVHLPS:
            return '%s.q[0]=%s.q[1];' % (dst(), self.xmm(ins, 1))
        if mn == M.MOVLHPS:
            return '%s.q[1]=%s.q[0];' % (dst(), self.xmm(ins, 1))
        if mn == M.MOVMSKPS:
            return self.put(ins, 0, 4, '((%s.u[0]>>31)|((%s.u[1]>>31)<<1)|((%s.u[2]>>31)<<2)|((%s.u[3]>>31)<<3))' % ((self.xmm(ins, 1),) * 4))
        # scalar arithmetic
        scal = {M.ADDSS: '+', M.SUBSS: '-', M.MULSS: '*', M.DIVSS: '/'}
        if mn in scal:
            pre, s = self.xsrc(ins, 1, 32)
            return '{%s%s.f[0]=%s.f[0]%s%s.f[0];}' % (pre or '', dst(), dst(), scal[mn], s)
        scald = {M.ADDSD: '+', M.SUBSD: '-', M.MULSD: '*', M.DIVSD: '/'}
        if mn in scald:
            pre, s = self.xsrc(ins, 1, 64)
            return '{%s%s.d[0]=%s.d[0]%s%s.d[0];}' % (pre or '', dst(), dst(), scald[mn], s)
        if mn in (M.MINSS, M.MAXSS):
            pre, s = self.xsrc(ins, 1, 32)
            op = '<' if mn == M.MINSS else '>'
            return '{%sfloat a_=%s.f[0],b_=%s.f[0];%s.f[0]=(a_%sb_)?a_:b_;}' % (pre or '', dst(), s, dst(), op)
        if mn in (M.MINSD, M.MAXSD):
            pre, s = self.xsrc(ins, 1, 64)
            op = '<' if mn == M.MINSD else '>'
            return '{%sdouble a_=%s.d[0],b_=%s.d[0];%s.d[0]=(a_%sb_)?a_:b_;}' % (pre or '', dst(), s, dst(), op)
        if mn == M.SQRTSS:
            pre, s = self.xsrc(ins, 1, 32)
            return '{%s%s.f[0]=sqrtf(%s.f[0]);}' % (pre or '', dst(), s)
        if mn == M.SQRTSD:
            pre, s = self.xsrc(ins, 1, 64)
            return '{%s%s.d[0]=sqrt(%s.d[0]);}' % (pre or '', dst(), s)
        if mn in (M.RCPSS, M.RSQRTSS):
            pre, s = self.xsrc(ins, 1, 32)
            f = '1.0f/%s.f[0]' if mn == M.RCPSS else '1.0f/sqrtf(%s.f[0])'
            return '{%s%s.f[0]=%s;}' % (pre or '', dst(), f % s)
        packed = {M.ADDPS: '+', M.SUBPS: '-', M.MULPS: '*', M.DIVPS: '/'}
        if mn in packed:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<4;i_++)%s.f[i_]=%s.f[i_]%s%s.f[i_];}' % (pre or '', dst(), dst(), packed[mn], s)
        packedd = {M.ADDPD: '+', M.SUBPD: '-', M.MULPD: '*', M.DIVPD: '/'}
        if mn in packedd:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<2;i_++)%s.d[i_]=%s.d[i_]%s%s.d[i_];}' % (pre or '', dst(), dst(), packedd[mn], s)
        if mn in (M.MINPS, M.MAXPS):
            pre, s = self.xsrc(ins, 1, 128)
            op = '<' if mn == M.MINPS else '>'
            return '{%sfor(int i_=0;i_<4;i_++){float a_=%s.f[i_],b_=%s.f[i_];%s.f[i_]=(a_%sb_)?a_:b_;}}' % (pre or '', dst(), s, dst(), op)
        if mn == M.SQRTPS:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<4;i_++)%s.f[i_]=sqrtf(%s.f[i_]);}' % (pre or '', dst(), s)
        bitw = {M.XORPS: '^', M.XORPD: '^', M.PXOR: '^', M.ANDPS: '&', M.ANDPD: '&', M.PAND: '&', M.ORPS: '|', M.ORPD: '|', M.POR: '|'}
        if mn in bitw:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%s%s.q[0]%s=%s.q[0];%s.q[1]%s=%s.q[1];}' % (pre or '', dst(), bitw[mn], s, dst(), bitw[mn], s)
        if mn in (M.ANDNPS, M.ANDNPD, M.PANDN):
            pre, s = self.xsrc(ins, 1, 128)
            return '{%s%s.q[0]=~%s.q[0]&%s.q[0];%s.q[1]=~%s.q[1]&%s.q[1];}' % (pre or '', dst(), dst(), s, dst(), dst(), s)
        # compares setting flags
        if mn in (M.COMISS, M.UCOMISS, M.COMISD, M.UCOMISD):
            bits = 32 if mn in (M.COMISS, M.UCOMISS) else 64
            pre, s = self.xsrc(ins, 1, bits)
            f = 'f' if bits == 32 else 'd'
            return ('{%s%s a_=%s.%s[0],b_=%s.%s[0];if(a_!=a_||b_!=b_){zf=pf=cf=1;}else{zf=a_==b_;pf=0;cf=a_<b_;}of=sf=af=0;}' %
                    (pre or '', 'float' if bits == 32 else 'double', dst(), f, s, f))
        if mn in (M.CMPSS, M.CMPPS) or (mn == M.CMPSD and cname.startswith('CMPSD_XMM')):
            imm = ins.immediate(2) & 7
            ops = ['a_==b_', 'a_<b_', 'a_<=b_', '(a_!=a_||b_!=b_)', '!(a_==b_)', '!(a_<b_)', '!(a_<=b_)', '!(a_!=a_||b_!=b_)']
            if mn == M.CMPSS:
                pre, s = self.xsrc(ins, 1, 32)
                return '{%sfloat a_=%s.f[0],b_=%s.f[0];%s.u[0]=(%s)?0xffffffffu:0;}' % (pre or '', dst(), s, dst(), ops[imm])
            if mn == M.CMPPS:
                pre, s = self.xsrc(ins, 1, 128)
                return '{%sfor(int i_=0;i_<4;i_++){float a_=%s.f[i_],b_=%s.f[i_];%s.u[i_]=(%s)?0xffffffffu:0;}}' % (pre or '', dst(), s, dst(), ops[imm])
            pre, s = self.xsrc(ins, 1, 64)
            return '{%sdouble a_=%s.d[0],b_=%s.d[0];%s.q[0]=(%s)?~0ull:0;}' % (pre or '', dst(), s, dst(), ops[imm])
        # conversions
        if mn == M.CVTSI2SS:
            return '%s.f[0]=(float)(int32_t)%s;' % (dst(), self.get(ins, 1, 4))
        if mn == M.CVTSI2SD:
            return '%s.d[0]=(double)(int32_t)%s;' % (dst(), self.get(ins, 1, 4))
        if mn in (M.CVTTSS2SI, M.CVTSS2SI):
            pre, s = self.xsrc(ins, 1, 32)
            conv = 'x86_f2i_trunc' if mn == M.CVTTSS2SI else 'x86_f2i_round'
            return '{%s%s}' % (pre or '', self.put(ins, 0, 4, '%s((double)%s.f[0])' % (conv, s)))
        if mn in (M.CVTTSD2SI, M.CVTSD2SI):
            pre, s = self.xsrc(ins, 1, 64)
            conv = 'x86_f2i_trunc' if mn == M.CVTTSD2SI else 'x86_f2i_round'
            return '{%s%s}' % (pre or '', self.put(ins, 0, 4, '%s(%s.d[0])' % (conv, s)))
        if mn == M.CVTSS2SD:
            pre, s = self.xsrc(ins, 1, 32)
            return '{%s%s.d[0]=(double)%s.f[0];}' % (pre or '', dst(), s)
        if mn == M.CVTSD2SS:
            pre, s = self.xsrc(ins, 1, 64)
            return '{%s%s.f[0]=(float)%s.d[0];}' % (pre or '', dst(), s)
        if mn == M.CVTDQ2PS:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;for(int i_=0;i_<4;i_++)t_.f[i_]=(float)%s.i[i_];%s=t_;}' % (pre or '', s, dst())
        if mn == M.CVTDQ2PD:
            pre, s = self.xsrc(ins, 1, 64)
            return '{%sX86Xmm t_;t_.d[0]=(double)%s.i[0];t_.d[1]=(double)%s.i[1];%s=t_;}' % (pre or '', s, s, dst())
        if mn == M.CVTPD2PS:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;t_.f[0]=(float)%s.d[0];t_.f[1]=(float)%s.d[1];t_.q[1]=0;%s=t_;}' % (pre or '', s, s, dst())
        if mn == M.CVTPS2PD:
            pre, s = self.xsrc(ins, 1, 64)
            return '{%sX86Xmm t_;t_.d[0]=(double)%s.f[0];t_.d[1]=(double)%s.f[1];%s=t_;}' % (pre or '', s, s, dst())
        if mn in (M.CVTTPS2DQ, M.CVTPS2DQ):
            pre, s = self.xsrc(ins, 1, 128)
            conv = 'x86_f2i_trunc' if mn == M.CVTTPS2DQ else 'x86_f2i_round'
            return '{%sX86Xmm t_;for(int i_=0;i_<4;i_++)t_.u[i_]=%s((double)%s.f[i_]);%s=t_;}' % (pre or '', conv, s, dst())
        # shuffles
        if mn == M.SHUFPS:
            imm = ins.immediate(2) & 0xff
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;t_.u[0]=%s.u[%d];t_.u[1]=%s.u[%d];t_.u[2]=%s.u[%d];t_.u[3]=%s.u[%d];%s=t_;}' % (
                pre or '', dst(), imm & 3, dst(), (imm >> 2) & 3, s, (imm >> 4) & 3, s, (imm >> 6) & 3, dst())
        if mn == M.PSHUFD:
            imm = ins.immediate(2) & 0xff
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;t_.u[0]=%s.u[%d];t_.u[1]=%s.u[%d];t_.u[2]=%s.u[%d];t_.u[3]=%s.u[%d];%s=t_;}' % (
                pre or '', s, imm & 3, s, (imm >> 2) & 3, s, (imm >> 4) & 3, s, (imm >> 6) & 3, dst())
        if mn in (M.PSHUFLW, M.PSHUFHW):
            imm = ins.immediate(2) & 0xff
            pre, s = self.xsrc(ins, 1, 128)
            o = 0 if mn == M.PSHUFLW else 4
            sel = ''.join('t_.w[%d]=%s.w[%d];' % (o + i, s, o + ((imm >> (2 * i)) & 3)) for i in range(4))
            return '{%sX86Xmm t_=%s;%s%s=t_;}' % (pre or '', s, sel, dst())
        if mn in (M.UNPCKLPS, M.PUNPCKLDQ):
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;t_.u[0]=%s.u[0];t_.u[1]=%s.u[0];t_.u[2]=%s.u[1];t_.u[3]=%s.u[1];%s=t_;}' % (pre or '', dst(), s, dst(), s, dst())
        if mn in (M.UNPCKHPS, M.PUNPCKHDQ):
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;t_.u[0]=%s.u[2];t_.u[1]=%s.u[2];t_.u[2]=%s.u[3];t_.u[3]=%s.u[3];%s=t_;}' % (pre or '', dst(), s, dst(), s, dst())
        if mn in (M.UNPCKLPD, M.PUNPCKLQDQ):
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;t_.q[0]=%s.q[0];t_.q[1]=%s.q[0];%s=t_;}' % (pre or '', dst(), s, dst())
        if mn in (M.UNPCKHPD, M.PUNPCKHQDQ):
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sX86Xmm t_;t_.q[0]=%s.q[1];t_.q[1]=%s.q[1];%s=t_;}' % (pre or '', dst(), s, dst())
        if mn in (M.PUNPCKLBW, M.PUNPCKHBW, M.PUNPCKLWD, M.PUNPCKHWD):
            pre, s = self.xsrc(ins, 1, 128)
            if mn in (M.PUNPCKLBW, M.PUNPCKHBW):
                o = 0 if mn == M.PUNPCKLBW else 8
                body = ''.join('t_.b[%d]=%s.b[%d];t_.b[%d]=%s.b[%d];' % (2 * i, dst(), o + i, 2 * i + 1, s, o + i) for i in range(8))
            else:
                o = 0 if mn == M.PUNPCKLWD else 4
                body = ''.join('t_.w[%d]=%s.w[%d];t_.w[%d]=%s.w[%d];' % (2 * i, dst(), o + i, 2 * i + 1, s, o + i) for i in range(4))
            return '{%sX86Xmm t_;%s%s=t_;}' % (pre or '', body, dst())
        if mn in (M.PSRLDQ, M.PSLLDQ):
            n = ins.immediate(1) & 0xff
            if mn == M.PSRLDQ:
                return '{X86Xmm t_;memset(&t_,0,16);for(int i_=0;i_+%d<16;i_++)t_.b[i_]=%s.b[i_+%d];%s=t_;}' % (n, dst(), n, dst())
            return '{X86Xmm t_;memset(&t_,0,16);for(int i_=%d;i_<16;i_++)t_.b[i_]=%s.b[i_-%d];%s=t_;}' % (n, dst(), n, dst())
        lane = {M.PADDB: ('b', 16, '+'), M.PADDW: ('w', 8, '+'), M.PADDD: ('u', 4, '+'), M.PADDQ: ('q', 2, '+'),
                M.PSUBB: ('b', 16, '-'), M.PSUBW: ('w', 8, '-'), M.PSUBD: ('u', 4, '-'), M.PSUBQ: ('q', 2, '-')}
        if mn in lane:
            f, n, op = lane[mn]
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<%d;i_++)%s.%s[i_]=%s.%s[i_]%s%s.%s[i_];}' % (pre or '', n, dst(), f, dst(), f, op, s, f)
        if mn in (M.PCMPEQB, M.PCMPEQW, M.PCMPEQD, M.PCMPGTD):
            f, n = {M.PCMPEQB: ('b', 16), M.PCMPEQW: ('w', 8), M.PCMPEQD: ('u', 4), M.PCMPGTD: ('i', 4)}[mn]
            pre, s = self.xsrc(ins, 1, 128)
            op = '>' if mn == M.PCMPGTD else '=='
            full = {'b': '0xff', 'w': '0xffff', 'u': '0xffffffffu', 'i': '-1'}[f]
            return '{%sfor(int i_=0;i_<%d;i_++)%s.%s[i_]=(%s.%s[i_]%s%s.%s[i_])?%s:0;}' % (pre or '', n, dst(), f, dst(), f, op, s, f, full)
        if mn in (M.PSRLW, M.PSRLD, M.PSRLQ, M.PSLLW, M.PSLLD, M.PSLLQ, M.PSRAW, M.PSRAD) and ins.op1_kind in (OK.IMMEDIATE8,):
            k = ins.immediate(1) & 0xff
            f, n, bits = {M.PSRLW: ('w', 8, 16), M.PSLLW: ('w', 8, 16), M.PSRAW: ('sw', 8, 16), M.PSRLD: ('u', 4, 32), M.PSLLD: ('u', 4, 32),
                          M.PSRAD: ('i', 4, 32), M.PSRLQ: ('q', 2, 64), M.PSLLQ: ('q', 2, 64)}[mn]
            if mn in (M.PSRAW, M.PSRAD):
                k = min(k, bits - 1)
                return 'for(int i_=0;i_<%d;i_++)%s.%s[i_]>>=%d;' % (n, dst(), f, k)
            if k >= bits:
                return 'memset(&%s,0,16);' % dst()
            op = '>>' if mn in (M.PSRLW, M.PSRLD, M.PSRLQ) else '<<'
            return 'for(int i_=0;i_<%d;i_++)%s.%s[i_]%s=%d;' % (n, dst(), f, op, k)
        if mn in (M.PSRLW, M.PSRLD, M.PSRLQ, M.PSLLW, M.PSLLD, M.PSLLQ, M.PSRAW, M.PSRAD):
            # count from an xmm register or memory: its low 64 bits
            f, n, bits = {M.PSRLW: ('w', 8, 16), M.PSLLW: ('w', 8, 16), M.PSRAW: ('sw', 8, 16), M.PSRLD: ('u', 4, 32), M.PSLLD: ('u', 4, 32),
                          M.PSRAD: ('i', 4, 32), M.PSRLQ: ('q', 2, 64), M.PSLLQ: ('q', 2, 64)}[mn]
            pre, s = self.xsrc(ins, 1, 128)
            if mn in (M.PSRAW, M.PSRAD):
                return '{%suint64_t k_=%s.q[0];if(k_>%d)k_=%d;for(int i_=0;i_<%d;i_++)%s.%s[i_]>>=(int)k_;}' % (
                    pre or '', s, bits - 1, bits - 1, n, dst(), f)
            op = '>>' if mn in (M.PSRLW, M.PSRLD, M.PSRLQ) else '<<'
            return '{%suint64_t k_=%s.q[0];if(k_>=%d)memset(&%s,0,16);else for(int i_=0;i_<%d;i_++)%s.%s[i_]%s=(int)k_;}' % (
                pre or '', s, bits, dst(), n, dst(), f, op)
        if mn in (M.PADDUSB, M.PSUBUSB):
            pre, s = self.xsrc(ins, 1, 128)
            e = 'int v_=%s.b[i_]%s%s.b[i_];%s.b[i_]=v_<0?0:v_>255?255:v_;' % (dst(), '+' if mn == M.PADDUSB else '-', s, dst())
            return '{%sfor(int i_=0;i_<16;i_++){%s}}' % (pre or '', e)
        if mn == M.PACKSSWB:
            pre, s = self.xsrc(ins, 1, 128)
            return ('{%sX86Xmm t_;for(int i_=0;i_<8;i_++){int v_=%s.sw[i_];t_.sb[i_]=v_<-128?-128:v_>127?127:v_;v_=%s.sw[i_];t_.sb[i_+8]=v_<-128?-128:v_>127?127:v_;}%s=t_;}'
                    % (pre or '', dst(), s, dst()))
        if mn == M.PCMPGTB:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<16;i_++)%s.b[i_]=(%s.sb[i_]>%s.sb[i_])?0xff:0;}' % (pre or '', dst(), dst(), s)
        if mn == M.PACKUSWB:
            pre, s = self.xsrc(ins, 1, 128)
            return ('{%sX86Xmm t_;for(int i_=0;i_<8;i_++){int v_=%s.sw[i_];t_.b[i_]=v_<0?0:v_>255?255:v_;v_=%s.sw[i_];t_.b[i_+8]=v_<0?0:v_>255?255:v_;}%s=t_;}'
                    % (pre or '', dst(), s, dst()))
        if mn == M.PMULHW:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<8;i_++)%s.sw[i_]=(int16_t)(((int32_t)%s.sw[i_]*%s.sw[i_])>>16);}' % (pre or '', dst(), dst(), s)
        if mn == M.PMULHUW:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<8;i_++)%s.w[i_]=(uint16_t)(((uint32_t)%s.w[i_]*%s.w[i_])>>16);}' % (pre or '', dst(), dst(), s)
        if mn == M.PMULLW:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<8;i_++)%s.w[i_]=(uint16_t)(%s.w[i_]*%s.w[i_]);}' % (pre or '', dst(), dst(), s)
        if mn == M.PADDSW:
            pre, s = self.xsrc(ins, 1, 128)
            return '{%sfor(int i_=0;i_<8;i_++){int v_=%s.sw[i_]+%s.sw[i_];%s.sw[i_]=v_<-32768?-32768:v_>32767?32767:v_;}}' % (pre or '', dst(), s, dst())
        if mn == M.STMXCSR:
            return 'WR32(%s,c->mxcsr);' % self.ea(ins)
        if mn == M.LDMXCSR:
            return 'c->mxcsr=RD32(%s);' % self.ea(ins)
        if name in ('PMULLD', 'PMAXSD', 'PABSD', 'PSHUFB', 'PALIGNR', 'PMADDUBSW', 'PCMPEQW', 'PSLLW', 'PSRLW'):
            return 'x86_unimpl(c,0x%xu,"%s");' % (va, name)      # SSSE3/SSE4 paths behind CPUID
        return None

    # ------------------------------------------------------------------ x87
    def fmem(self, ins):
        ms = MEMSIZE.get(ins.memory_size)
        a = self.ea(ins)
        return ms, a

    def x87(self, va, ins, name, cname):
        mn = ins.mnemonic
        def sti(i):
            r = ins.op_register(i)
            return int(RNAME[r][2:])
        memop = ins.op_count >= 1 and ins.op0_kind == OK.MEMORY
        if mn == M.FLD:
            if memop:
                n, a = self.fmem(ins)
                if n == 4: return 'X87_PUSH(c,RDF(%s));' % a
                if n == 8: return 'X87_PUSH(c,RDD(%s));' % a
                return 'X87_PUSH(c,RDF80(%s));' % a
            return '{double v_=ST(%d);X87_PUSH(c,v_);}' % sti(0)
        if mn in (M.FILD,):
            n, a = self.fmem(ins)
            t = {2: '(int16_t)RD16(%s)', 4: '(int32_t)RD32(%s)', 8: '(int64_t)RD64(%s)'}[n] % a
            return 'X87_PUSH(c,(double)%s);' % t
        if mn in (M.FST, M.FSTP):
            pop = 'X87_POP(c);' if mn == M.FSTP else ''
            if memop:
                n, a = self.fmem(ins)
                if n == 4: return 'WRF(%s,(float)ST(0));%s' % (a, pop)
                if n == 8: return 'WRD(%s,ST(0));%s' % (a, pop)
                return 'WRF80(%s,ST(0));%s' % (a, pop)
            return 'ST(%d)=ST(0);%s' % (sti(0), pop)
        if mn in (M.FIST, M.FISTP, M.FISTTP):
            n, a = self.fmem(ins)
            pop = 'X87_POP(c);' if mn != M.FIST else ''
            conv = 'x86_x87_round(c,ST(0))' if mn != M.FISTTP else 'x86_trunc(ST(0))'
            w = {2: 'WR16(%s,x86_fist16(%s));', 4: 'WR32(%s,x86_fist32(%s));', 8: 'WR64(%s,x86_fist64(%s));'}[n] % (a, conv)
            return w + pop
        if mn in (M.FLD1, M.FLDZ, M.FLDPI, M.FLDL2E, M.FLDLN2, M.FLDL2T, M.FLDLG2):
            v = {M.FLD1: '1.0', M.FLDZ: '0.0', M.FLDPI: '3.14159265358979323846', M.FLDL2E: '1.44269504088896340736',
                 M.FLDLN2: '0.693147180559945309417', M.FLDL2T: '3.32192809488736234787', M.FLDLG2: '0.301029995663981195214'}[mn]
            return 'X87_PUSH(c,%s);' % v
        arith = {M.FADD: '+', M.FMUL: '*', M.FSUB: '-', M.FDIV: '/', M.FSUBR: 'r-', M.FDIVR: 'r/',
                 M.FADDP: '+', M.FMULP: '*', M.FSUBP: '-', M.FDIVP: '/', M.FSUBRP: 'r-', M.FDIVRP: 'r/',
                 M.FIADD: '+', M.FIMUL: '*', M.FISUB: '-', M.FIDIV: '/', M.FISUBR: 'r-', M.FIDIVR: 'r/'}
        if mn in arith:
            op = arith[mn]
            rev = op.startswith('r')
            op = op[-1]
            if memop:
                n, a = self.fmem(ins)
                if mn in (M.FIADD, M.FIMUL, M.FISUB, M.FIDIV, M.FISUBR, M.FIDIVR):
                    v = {2: '(double)(int16_t)RD16(%s)', 4: '(double)(int32_t)RD32(%s)'}[n] % a
                else:
                    v = {4: '(double)RDF(%s)', 8: 'RDD(%s)'}[n] % a
                return 'ST(0)=%s;' % (('%s%s ST(0)' % (v, op)) if rev else ('ST(0)%s%s' % (op, v)))
            pop = mn in (M.FADDP, M.FMULP, M.FSUBP, M.FDIVP, M.FSUBRP, M.FDIVRP)
            if ins.op_count == 0:
                d, s = 1, 0
            else:
                d, s = sti(0), sti(1)
            expr = ('ST(%d)%sST(%d)' % (s, op, d)) if rev else ('ST(%d)%sST(%d)' % (d, op, s))
            return 'ST(%d)=%s;%s' % (d, expr, 'X87_POP(c);' if pop else '')
        if mn == M.FCHS: return 'ST(0)=-ST(0);'
        if mn == M.FABS: return 'ST(0)=fabs(ST(0));'
        if mn == M.FSQRT: return 'ST(0)=sqrt(ST(0));'
        if mn == M.FSIN: return 'ST(0)=sin(ST(0));'
        if mn == M.FCOS: return 'ST(0)=cos(ST(0));'
        if mn == M.FSINCOS: return '{double v_=ST(0);ST(0)=sin(v_);X87_PUSH(c,cos(v_));}'
        if mn == M.FPTAN: return 'ST(0)=tan(ST(0));X87_PUSH(c,1.0);'
        if mn == M.FPATAN: return '{double y_=ST(1),x_=ST(0);X87_POP(c);ST(0)=atan2(y_,x_);}'
        if mn == M.FRNDINT: return 'ST(0)=x86_x87_round(c,ST(0));'
        if mn == M.FSCALE: return 'ST(0)=ldexp(ST(0),(int)x86_trunc(ST(1)));'
        if mn == M.F2XM1: return 'ST(0)=exp2(ST(0))-1.0;'
        if mn == M.FYL2X: return '{double x_=ST(0);X87_POP(c);ST(0)=ST(0)*log2(x_);}'
        if mn == M.FPREM or mn == M.FPREM1: return 'ST(0)=fmod(ST(0),ST(1));c->fsw&=~0x400;'
        if mn == M.FXCH:
            i = sti(1) if ins.op_count == 2 else 1
            return '{double t_=ST(0);ST(0)=ST(%d);ST(%d)=t_;}' % (i, i)
        if mn in (M.FCOM, M.FCOMP, M.FCOMPP, M.FUCOM, M.FUCOMP, M.FUCOMPP, M.FICOM, M.FICOMP, M.FTST):
            if mn == M.FTST:
                v = '0.0'
            elif memop:
                n, a = self.fmem(ins)
                if mn in (M.FICOM, M.FICOMP):
                    v = {2: '(double)(int16_t)RD16(%s)', 4: '(double)(int32_t)RD32(%s)'}[n] % a
                else:
                    v = {4: '(double)RDF(%s)', 8: 'RDD(%s)'}[n] % a
            elif ins.op_count == 0:
                v = 'ST(1)'
            else:
                v = 'ST(%d)' % sti(1)
            pops = {M.FCOMP: 1, M.FUCOMP: 1, M.FICOMP: 1, M.FCOMPP: 2, M.FUCOMPP: 2}.get(mn, 0)
            return '{double a_=ST(0),b_=%s;c->fsw=(c->fsw&~0x4500)|((a_!=a_||b_!=b_)?0x4500:(a_<b_)?0x100:(a_==b_)?0x4000:0);%s}' % (
                v, 'X87_POP(c);' * pops)
        if mn in (M.FCOMI, M.FCOMIP, M.FUCOMI, M.FUCOMIP):
            i = sti(1)
            pop = 'X87_POP(c);' if mn in (M.FCOMIP, M.FUCOMIP) else ''
            return '{double a_=ST(0),b_=ST(%d);if(a_!=a_||b_!=b_){zf=pf=cf=1;}else{zf=a_==b_;pf=0;cf=a_<b_;}of=sf=af=0;%s}' % (i, pop)
        if mn == M.FNSTSW:
            v = '(uint16_t)((c->fsw&~0x3800)|((c->top&7)<<11))'
            if ins.op0_kind == OK.REGISTER:
                return 'eax=(eax&0xffff0000u)|%s;' % v
            return 'WR16(%s,%s);' % (self.ea(ins), v)
        if mn == M.FNSTCW:
            return 'WR16(%s,c->fcw);' % self.ea(ins)
        if mn == M.FLDCW:
            return 'c->fcw=RD16(%s);' % self.ea(ins)
        if mn in (M.FNINIT, M.FNCLEX):
            return 'c->fsw=0;' if mn == M.FNCLEX else 'c->fsw=0;c->fcw=0x27f;c->top=0;'
        if mn == M.FFREE or mn == M.FDECSTP or mn == M.FINCSTP:
            return {M.FFREE: '', M.FDECSTP: 'c->top=(c->top-1)&7;', M.FINCSTP: 'c->top=(c->top+1)&7;'}[mn]
        return None

    # ------------------------------------------------------------------ fusion of cmp/test with the next consumer
    def find_fusions(self):
        self.fusable = set()
        self.fused = {}
        for va in self.order:
            ins = self.insns[va]
            if ins is not None and ins.mnemonic in (M.COMISS, M.UCOMISS):
                self.fuse_float_compare(va, ins)
                continue
            if ins is None or ins.mnemonic not in (M.CMP, M.TEST):
                continue
            nxt = va + ins.len
            if self.succ.get(va) != [nxt]:
                continue
            nins = self.insns.get(nxt)
            if nins is None or nxt in self.labels:
                continue
            nm = MNAME[nins.mnemonic]
            cc = cond_of(nm) if nins.flow_control == FC.CONDITIONAL_BRANCH or nm.startswith(('SET', 'CMOV')) else None
            if not cc or nm in ('JECXZ', 'JCXZ') or nm.startswith('LOOP'):
                continue
            if self.live_out[nxt] & rf_to_mask(ins.rflags_modified):
                continue                                       # the flags are read again later
            try:
                n = self.size_of(ins)
                a, b = self.get(ins, 0, n), self.get(ins, 1, n)
            except Unhandled:
                continue
            S = {1: 'int8_t', 2: 'int16_t', 4: 'int32_t'}[n]
            U = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}[n]
            if ins.mnemonic == M.CMP:
                A, B = '(%s)(%s)' % (U, a), '(%s)(%s)' % (U, b)
                SA, SB = '(%s)%s' % (S, A), '(%s)%s' % (S, B)
                e = {'E': '%s==%s' % (A, B), 'NE': '%s!=%s' % (A, B), 'B': '%s<%s' % (A, B), 'AE': '%s>=%s' % (A, B),
                     'BE': '%s<=%s' % (A, B), 'A': '%s>%s' % (A, B), 'L': '%s<%s' % (SA, SB), 'GE': '%s>=%s' % (SA, SB),
                     'LE': '%s<=%s' % (SA, SB), 'G': '%s>%s' % (SA, SB),
                     'S': '(%s)(%s-%s)<0' % (S, A, B), 'NS': '(%s)(%s-%s)>=0' % (S, A, B)}.get(cc)
            else:
                X = '(%s)((%s)&(%s))' % (U, a, b)
                SX = '(%s)%s' % (S, X)
                e = {'E': '%s==0' % X, 'NE': '%s!=0' % X, 'S': '%s<0' % SX, 'NS': '%s>=0' % SX, 'L': '%s<0' % SX,
                     'GE': '%s>=0' % SX, 'LE': '%s<=0' % SX, 'G': '%s>0' % SX, 'BE': '%s==0' % X, 'A': '%s!=0' % X,
                     'B': '0', 'AE': '1'}.get(cc)
            if e is None:
                continue
            self.fusable.add(va)
            self.fused[nxt] = '(' + e + ')'

    def fuse_float_compare(self, va, ins):
        """comiss/ucomiss straight into a jcc, setcc or cmovcc that alone reads its flags: the condition as one compare
        (on scalar float registers a VMX compare the branch takes from CR6, no flag variables in between). The flags:
        unordered ZF PF CF 1 1 1, less 0 0 1, equal 1 0 0, greater 0 0 0."""
        nxt = va + ins.len
        if self.succ.get(va) != [nxt] or nxt in self.labels:
            return
        nins = self.insns.get(nxt)
        if nins is None:
            return
        nm = MNAME[nins.mnemonic]
        cc = cond_of(nm) if nins.flow_control == FC.CONDITIONAL_BRANCH or nm.startswith(('SET', 'CMOV')) else None
        if not cc or nm in ('JECXZ', 'JCXZ') or nm.startswith('LOOP') or self.live_out[nxt] & rf_to_mask(ins.rflags_modified):
            return
        d = XMM[ins.op0_register]
        if SFO:                                        # sse_scalar made both xs_N valid at the compare
            a, b = 'xs_%d' % d, self.xs_src(ins, 1)
            gt, ge, lt, un = 'xs_gt(%s,%s)', 'xs_ge(%s,%s)', 'xs_lt(%s,%s)', 'xs_unord(%s,%s)'
        else:
            a = 'x_%d.f[0]' % d
            b = 'x_%d.f[0]' % XMM[ins.op1_register] if ins.op1_kind == OK.REGISTER else 'RDF(%s)' % self.ea(ins)
            gt, ge, lt, un = '(%s>%s)', '(%s>=%s)', '(%s<%s)', 'x86_unord(%s,%s)'
        e = {'A': gt % (a, b), 'AE': ge % (a, b), 'B': '!' + ge % (a, b), 'BE': '!' + gt % (a, b),
             'E': '!(%s||%s)' % (gt % (a, b), lt % (a, b)), 'NE': '(%s||%s)' % (gt % (a, b), lt % (a, b)),
             'P': un % (a, b), 'NP': '!' + un % (a, b)}.get(cc)
        if e is None:
            return
        self.fusable.add(va)
        self.fused[nxt] = '(' + e + ')'

    # ------------------------------------------------------------------ the whole function
    def translate(self):
        self.discover()
        self.liveness()
        self.xmm_flow()
        self.label_states()
        self.x_reset()
        self.find_x87_pairs()
        self.find_fusions()
        name = self.tr.func_name(self.start)
        body = []
        unhandled = Counter()
        prev_falls = None
        next_of = {self.order[i]: self.order[i + 1] for i in range(len(self.order) - 1)}
        for va in self.order:
            ins = self.insns[va]
            if prev_falls is not None and prev_falls != va:
                body.append('goto L_%x;' % prev_falls if prev_falls in self.insns and self.insns[prev_falls] is not None
                            else 'x86_unreachable(c,0x%xu);' % prev_falls)
            fell_in = prev_falls == va
            prev_falls = None
            body.append('L_%x:' % va)
            if va in self.labels or not fell_in:
                self.x_reset(va)                       # a straight line starts (sse_scalar, label_states)
            if ins is None:
                body.append('x86_unreachable(c,0x%xu);' % va)
                continue
            self.out = []
            succ = self.succ.get(va, [])
            fc = ins.flow_control
            tail = bool(succ) and isinstance(succ[0], tuple)
            if SFO and not tail and (fc in (FC.CONDITIONAL_BRANCH, FC.UNCONDITIONAL_BRANCH) or
                                     (fc == FC.INDIRECT_BRANCH and self.tr.jump_tables.get(va))):
                # lane 0 as each target's straight line takes it (a fallthrough on in the same line keeps its state)
                targets = [s_ for s_ in succ if not isinstance(s_, tuple) and
                           (s_ in self.labels or s_ != next_of.get(va) or fc != FC.CONDITIONAL_BRANCH)]
                self.out = [self.x_require(targets)]
            saved = list(self.xst)
            try:
                if va in PATCHES and not TAG:
                    self.out = [PATCHES[va]]
                elif va in self.x87load:                   # a float copy's read (find_x87_pairs)
                    self.out = ['xf_=%s(%s);' % ('RD32' if self.x87load[va] == 4 else 'RD64', self.ea(ins))]
                elif va in self.x87store:                  # and its write
                    n, m = self.x87store[va]
                    v = 'xf_' if n == m else 'x86_f2d_bits((uint32_t)xf_)'
                    self.out = ['%s(%s,%s);' % ('WR32' if m == 4 else 'WR64', self.ea(ins),
                                                '(uint32_t)xf_' if m == 4 else v)]
                else:
                    self.translate_insn(va, ins, va + ins.len)
            except Unhandled as e:
                unhandled[str(e)] += 1
                self.xst = saved
                self.out = ['x86_unimpl(c,0x%xu,"%s");' % (va, str(e).replace('"', ''))]
            # lock-prefixed read-modify-writes (and xchg with memory, locked on x86) under the runtime's one guest
            # lock, which also orders memory as x86 does around them (the console's PowerPC orders more weakly)
            if ins.has_lock_prefix or (ins.mnemonic == M.XCHG and any(
                    ins.op_kind(i) == OK.MEMORY for i in range(ins.op_count))):
                self.out = ['x86_lock();'] + self.out + ['x86_unlock();']
            body.append(''.join(self.out))
            if fc in (FC.NEXT, FC.CALL, FC.INDIRECT_CALL, FC.CONDITIONAL_BRANCH) and succ and not isinstance(succ[0], tuple):
                prev_falls = va + ins.len
                if SFO and (prev_falls in self.labels or next_of.get(va) != prev_falls):
                    body.append(self.x_require([prev_falls]))   # the straight line ends here
                    self.x_reset()
            elif succ and isinstance(succ[0], tuple) and fc == FC.NEXT:
                n = self.tr.func_name(succ[0][1])
                sp = self.regcheck(va) + spill_of(self.site(va), True) + self.xspill()
                body.append(sp + self.tail_fast(n, succ[0][1]) if FAST else '%s%s(c);return;' % (sp, n))
                self.x_reset()
            else:
                self.x_reset()
        if prev_falls is not None:
            body.append('goto L_%x;' % prev_falls if prev_falls in self.insns and self.insns[prev_falls] is not None
                        else 'x86_unreachable(c,0x%xu);' % prev_falls)
        text = '\n'.join(body)
        refs = set(int(x, 16) for x in re.findall(r'L_([0-9a-f]+);', text)) | {self.start} | self.keep_labels
        # drop labels nobody jumps to (keeps compilers quiet and the files smaller)
        lines = []
        for line in body:
            if line.startswith('L_') and line.endswith(':'):
                va = int(line[2:-1], 16)
                if va not in refs:
                    continue
            lines.append(line)
        # code below the entry (a shared tail reached by a jump) comes first in address order: enter at the start
        entry = '' if self.order and self.order[0] == self.start else 'goto L_%x;\n' % self.start
        if self.start in TRACE:
            entry = 'x86_trace_enter(c,0x%xu);\n' % self.start + entry
        host = HOST.get(self.start) if not TAG else None
        pre = ('int %s(X86* c);\n' % host) if host else ''
        hook = ('if(%s(c))return;\n' % host) if host else ''
        keep = 'uint32_t e_[8]={eax,ecx,edx,ebx,esp,ebp,esi,edi};\n' if self.checked() else ''
        if FAST:
            # a hook reads and writes the CPU state: ecx and esp go there first, and come back if it declined
            hook = ('c->r[1]=ecx;c->r[4]=esp;if(%s(c))return X86_CRV(c);ecx=c->r[1];esp=c->r[4];\n' % host
                    if host else '')
            # everything but the entry, for share_regions: equal for each entry of a region, one body serves them all
            self.shared = None if host or keep or self.start in TRACE else (self.xdecls(), '\n'.join(lines))
            hot = self.start in HOT_FUNCS and not TAG
            src = pre + ('X86_HOT("%s_f") ' % name if hot else '') + \
                'uint64_t %s_f(X86* X86_RESTRICT c,uint32_t ecx,uint32_t esp){%sREGSF();X86_ENTER(c,0x%xu);%s\n%s%s%s\n' \
                'return X86_CRV(c);\n}\n' % (name, hook, self.start, self.xdecls(), keep, entry, '\n'.join(lines))
            src += ('X86_HOT("%s") ' % name if hot else '') + 'void %s(X86* c){%s_f(c,c->r[1],c->r[4]);}\n' % (name, name)
            return src, unhandled
        src = pre + 'void %s(X86* c){%sREGS();X86_ENTER(c,0x%xu);%s\n%s%s%s\n}\n' % (
            name, hook, self.start, self.xdecls(), keep, entry, '\n'.join(lines))
        return src, unhandled


MEMSIZE = {}


NAMES8 = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']


def spill_of(site, call=False):
    """The CPU state a call or exit writes from the locals: the registers and flags its site names, or all."""
    if site is None or (site[0] == 0xff and site[1] == ALLF):
        return 'SPILL();'
    regs, flags = site[0], site[1]
    text = (''.join('c->r[%d]=%s;' % (i, NAMES8[i]) for i in range(8) if regs >> i & 1) +
            ''.join('c->%s=%s;' % (FLAGNAME[b], FLAGNAME[b]) for b in (CF, PF, AF, ZF, SF, OF) if flags & b))
    if POISON and call:
        text += (''.join('c->r[%d]=0xdead000%du;' % (i, i) for i in range(8) if not regs >> i & 1) +
                 ''.join('c->%s=0x5a;' % FLAGNAME[b] for b in (CF, PF, AF, ZF, SF, OF) if not flags & b))
    return text


def fill_of(site, va=None):
    """The locals a call reloads from the CPU state after it: the registers its site names, or all and the flags."""
    text = 'FILL();' if site is None else ''.join('%s=c->r[%d];' % (NAMES8[i], i) for i in range(8) if site[2] >> i & 1)
    if POISON and va is not None:
        text += 'x86_espcheck(c,esp,0x%xu);' % va
    return text


def init_memsize():
    for n, v in vars(ix.MemorySize).items():
        if n.startswith('_'):
            continue
        size = None
        if n in ('UINT8', 'INT8'): size = 1
        elif n in ('UINT16', 'INT16', 'WORD_OFFSET'): size = 2
        elif n in ('UINT32', 'INT32', 'DWORD_OFFSET', 'FLOAT32', 'SEG_PTR16'): size = 4
        elif n in ('UINT64', 'INT64', 'FLOAT64', 'QWORD_OFFSET', 'SEG_PTR32'): size = 8
        elif n in ('FLOAT80', 'BCD', 'PACKED80'): size = 10
        elif n in ('UINT128', 'PACKED128_FLOAT32', 'PACKED128_FLOAT64', 'PACKED128_UINT8'): size = 16
        if size:
            MEMSIZE[v] = size


class Translator:
    def __init__(self):
        init_memsize()
        self.img = Img()
        p = json.load(open(PROG))
        # the analysis must be of this very image: the DLLs are analysed rebased (build/recomp/dlls), and the original
        # at its own base decodes silently as garbage (negative offsets read from the end of the image)
        if int(str(p['image_base']), 0) != self.img.base:
            raise SystemExit('%s is based at 0x%x, its analysis %s at 0x%x: translate the image analyze.py read'
                             % (EXE, self.img.base, PROG, int(str(p['image_base']), 0)))
        self.p = p
        self.text_lo, self.text_hi = p['text']
        self.funcs = {int(k, 16) for k in p['functions']}
        self.jump_tables = {int(k, 16): v for k, v in p['jump_tables'].items()}
        self.imports = {int(k, 16): v for k, v in p['imports'].items()}
        self.noreturn_calls = set(p['noreturn_calls'])
        self.noreturn_funcs = set()
        self.table_bytes = set(p.get('table_bytes', []))
        self.code = self.img.data[self.text_lo - self.img.base:self.text_hi - self.img.base]
        self.rf = None
        self.inline = set()                         # functions whose direct calls use their inline copy (F_x_fi)
        self.fns = {}

    def in_text(self, va):
        return self.text_lo <= va < self.text_hi

    def decode(self, va):
        o = va - self.text_lo
        return ix.Decoder(32, self.code[o:o + 16], ip=va).decode()

    def func_name(self, va):
        return 'F_%x' % va if va in self.funcs else None

    def inline_math_of_slot(self, slot):
        """The INLINE_MATH name of the import in an IAT slot, or None."""
        name = self.imports.get(slot, '').split('!')[-1]
        return name if name in INLINE_MATH else None

    def inline_math_of_thunk(self, va):
        """The INLINE_MATH name of the import a thunk (jmp [slot]) at va jumps to, or None."""
        if not INLINE_MATH or not self.in_text(va):
            return None
        ins = self.decode(va)
        if (ins.mnemonic != M.JMP or ins.op0_kind != OK.MEMORY or ins.memory_base != R.NONE or
                ins.memory_index != R.NONE):
            return None
        return self.inline_math_of_slot(ins.memory_displacement & 0xffffffff)

    def is_setjmp_import(self, slot):
        return self.imports.get(slot, '').split('!')[-1] in ('_setjmp3', '_setjmp')

    def is_setjmp(self, va):
        """va is a thunk that jumps through a setjmp import (jmp [slot])."""
        if not self.in_text(va):
            return False
        ins = self.decode(va)
        return (ins.mnemonic == M.JMP and ins.op0_kind == OK.MEMORY and ins.memory_base == R.NONE and
                ins.memory_index == R.NONE and self.is_setjmp_import(ins.memory_displacement & 0xffffffff))

    def compute_xmm_reach(self):
        """Each function's XMM registers with everything it calls (0xff: unknown, through a pointer or an import):
        a direct call stores and reloads only those of the caller's (Fn.xspill, xfill). Before, every call stored
        every XMM register the caller wrote and reloaded every one live after it, ~10 memory operations a call,
        whose reloads right after the stores stall on the console when the callee is short (most are leaves)."""
        rf = self.rf
        reach = {}
        for st, f in rf.flows.items():
            reach[st] = 0xff if f.opaque or f.has_icall or f.has_itail or (not TAG and st in HOST) else f.xmm
        changed = True
        while changed:
            changed = False
            for st, f in rf.flows.items():
                m = reach[st]
                if m == 0xff:
                    continue
                for g in f.callees | f.tails:
                    m |= reach.get(g, 0xff)
                if m != reach[st]:
                    reach[st] = m
                    changed = True
        self.xmm_reach = reach

    def exit_mask(self, start):
        """FAST: the registers a return of the function at start writes to the CPU state (Fn.exit_regs); None: all."""
        rf = self.rf
        f = rf.flows.get(start) if rf else None
        if f is None or f.opaque:
            return None
        m = regflow.regs_of(rf.cl.get(start, regflow.REGSL)) | regflow.ESP
        for g in f.callees | f.tails:
            m |= regflow.regs_of(rf.cl.get(g, regflow.REGSL))
        if f.has_icall or f.has_itail:
            m |= regflow.IND
        return m


PRELUDE = '''#include "x86.h"
#define REGS() uint8_t* const mem_=g_mem;(void)mem_;uint32_t eax=c->r[0],ecx=c->r[1],edx=c->r[2],ebx=c->r[3],esp=c->r[4],ebp=c->r[5],esi=c->r[6],edi=c->r[7];\\
    uint8_t cf=c->cf,pf=c->pf,af=c->af,zf=c->zf,sf=c->sf,of=c->of;(void)cf;(void)pf;(void)af;(void)zf;(void)sf;(void)of
#define SPILL() (c->r[0]=eax,c->r[1]=ecx,c->r[2]=edx,c->r[3]=ebx,c->r[4]=esp,c->r[5]=ebp,c->r[6]=esi,c->r[7]=edi,\\
    c->cf=cf,c->pf=pf,c->af=af,c->zf=zf,c->sf=sf,c->of=of)
#define FILL() (eax=c->r[0],ecx=c->r[1],edx=c->r[2],ebx=c->r[3],esp=c->r[4],ebp=c->r[5],esi=c->r[6],edi=c->r[7],\\
    cf=c->cf,pf=c->pf,af=c->af,zf=c->zf,sf=c->sf,of=c->of)
#ifndef X86_ENTER
#define X86_ENTER(c, a) ((void)0)
#endif
/* the CPU state is host memory, never guest memory: its stores and guest memory's are told apart (translate.py) */
#ifndef X86_RESTRICT
#define X86_RESTRICT __restrict
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#define X86_INLINE static __forceinline
#else
#define X86_INLINE static inline __attribute__((always_inline))
#endif
/* the console's hot code in sections of their own name (translate.py HOT_FUNCS) */
#if defined(__XSDK__)
#define X86_HOT(n) __attribute__((section(".text.hot." n)))
#else
#define X86_HOT(n)
#endif
#define REGSF() uint8_t* const mem_=g_mem;(void)mem_;uint32_t eax=c->r[0],edx=c->r[2],ebx=c->r[3],ebp=c->r[5],esi=c->r[6],edi=c->r[7];\\
    uint8_t cf=c->cf,pf=c->pf,af=c->af,zf=c->zf,sf=c->sf,of=c->of;(void)cf;(void)pf;(void)af;(void)zf;(void)sf;(void)of
#define X86_RV(a, s) (((uint64_t)(uint32_t)(s) << 32) | x86_zext32(a))
#define X86_CRV(c) X86_RV((c)->r[0], (c)->r[4])
#undef X86_MEMBASE
#define X86_MEMBASE mem_
'''

# An XMM register's canonical form is its two 64-bit halves as native integers (RDX/WRX), so narrower lanes are
# found through x86.h's X32/X16/X8, which flip the index within each half on a big-endian host (the console).
# Both member forms count: a movss/movd load writes through a pointer (d_->u[0]), and missing those left every such
# load in lane 1 on the console (lane 0 read as zero) while the PC, where X32(i) is i, never showed it.
LANES = [(re.compile(r'(\.|->)(u|i|f)\[(?!X32\()([^\[\]]+)\]'), r'\1\2[X32(\3)]'),
         (re.compile(r'(\.|->)(w|sw)\[(?!X16\()([^\[\]]+)\]'), r'\1\2[X16(\3)]'),
         (re.compile(r'(\.|->)(b|sb)\[(?!X8\()([^\[\]]+)\]'), r'\1\2[X8(\3)]')]
UNMAPPED = re.compile(r'(\.|->)(u|i|f|w|sw|b|sb)\[(?!X(32|16|8)\()')


def lanes(text):
    for pattern, repl in LANES:
        text = pattern.sub(repl, text)
    left = UNMAPPED.search(text)
    if left:
        raise SystemExit('lane access without X32/X16/X8: ' + text[max(0, left.start() - 80):left.end() + 40])
    return text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--only', default='')
    ap.add_argument('--per-file', type=int, default=150)
    args = ap.parse_args()
    tr = Translator()
    starts = sorted(tr.funcs)
    # every function's graph and register flow first (tools/recomp/regflow.py): a call saves and reloads only what
    # its callee reads or changes
    rf = regflow.RegFlow()
    for i, st in enumerate(starts):
        fn = Fn(tr, st)
        fn.discover()
        tr.fns[st] = fn
        opaque = not TAG and any(va in PATCHES for va in fn.insns)
        rf.add(regflow.Flow(fn, tr, lambda ins: (rf_to_mask(ins.rflags_read), rf_to_mask(ins.rflags_modified)), opaque,
                            not TAG and st in HOST))
        if i % 4000 == 0:
            print('flow %d/%d' % (i, len(starts)), file=sys.stderr)
    key = hashlib.sha256()
    for path in (EXE, PROG, __file__, regflow.__file__):
        key.update(open(path, 'rb').read())
    key.update(repr((TAG, REGCHECK, FAST, sorted(TRACE))).encode())
    steps = rf.run_cached(os.path.join(os.path.dirname(PROG), 'regflow.pickle'), key.hexdigest())
    tr.rf = rf
    tr.compute_xmm_reach()
    if FAST and not TAG:
        for st in INLINE_HOT:
            f = rf.flows.get(st)
            if (f is not None and not f.tails and not f.has_itail and st not in f.callees and not f.opaque and
                    not f.hooked and not f.seh and not f.capture and st not in HOST and st not in TRACE and
                    len(tr.fns[st].order) <= INLINE_MAX):
                tr.inline.add(st)
        # no cycle through the copies (each would inline the next for ever): drop a copy that reaches itself
        def reaches_self(st):
            seen, todo = set(), [g for g in rf.flows[st].callees if g in tr.inline]
            while todo:
                g = todo.pop()
                if g == st:
                    return True
                if g not in seen:
                    seen.add(g)
                    todo.extend(h for h in rf.flows[g].callees if h in tr.inline)
            return False
        for st in sorted(tr.inline):
            if reaches_self(st):
                tr.inline.discard(st)
        leaves = sum(1 for st in tr.inline if rf.flows[st].leaf)
        print('inline copies: %d of the %d hot functions are small (%d leaves), into %d hot callers' % (
            len(tr.inline), len(INLINE_HOT), leaves, len(HOT_CALLERS)), file=sys.stderr)
    kinds = {int(k, 16): v.get('kind') for k, v in tr.p['functions'].items()}
    odd = rf.report(kinds)
    print('register flow: %d steps; %d address-taken functions read or change past eax/ecx/edx or read flags'
          % (steps, len(odd)), file=sys.stderr)
    if args.only:
        starts = [int(x, 16) for x in args.only.split(',')]
    os.makedirs(OUT, exist_ok=True)
    total = Counter()
    files = []
    decls = []
    chunk = []
    nfile = 0

    def flush():
        nonlocal chunk, nfile
        if not chunk:
            return
        path = os.path.join(OUT, 'f%03d.c' % nfile)
        text = (PRELUDE + '#include "decls.h"\n#include "inline.h"\n' + lanes(''.join(chunk))).encode()
        # unchanged files keep their time stamps, so the build recompiles only what changed
        if not os.path.exists(path) or open(path, 'rb').read() != text:
            with open(path, 'wb') as fp:
                fp.write(text)
        files.append(path)
        nfile += 1
        chunk = []

    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(OUT, 'regflow.txt'), 'w', newline='\n') as fp:
        for st, extra_in, extra_cl, fin in odd:
            fp.write('F_%x %s: reads %s, changes %s, flags in %x\n' % (
                st, kinds.get(st), regflow.mask_names(extra_in) or '-', regflow.mask_names(extra_cl) or '-', fin))
    # Entries into one region: the analysis gives them the same blocks, as when code is reached through addresses in
    # data. Each was a whole copy of the region entered at its own label: 338 of them over one region near the game's
    # GL set-up came to 24 MB of the console's ~96 MB of translated code. Where the copies come out the same but for
    # their entry, one body (S_x_f, x its first entry) serves them all, entered through a switch on the entry each
    # function passes it. ISAAC360_SHARE_REGIONS=0: a copy each.
    shared_src, shared_skip = {}, set()
    if FAST and not TAG and os.environ.get('ISAAC360_SHARE_REGIONS', '1') != '0':
        regions = {}
        for st in starts:
            v = tr.p['functions'].get('%08x' % st)
            if v is not None:
                regions.setdefault(tuple(sorted(v['blocks'])), []).append(st)
        n_regions = n_entries = 0
        for members in regions.values():
            if len(members) < 2 or any(m in tr.inline for m in members):
                continue
            members.sort()
            for m in members:
                tr.fns[m].keep_labels = set(members)
            done = [tr.fns[m].translate() for m in members]
            bodies = [tr.fns[m].shared for m in members]
            if (any(b is None for b in bodies) or any(b != bodies[0] for b in bodies[1:]) or
                    any('\nL_%x:\n' % m not in '\n' + bodies[0][1] + '\n' for m in members)):
                for m in members:
                    tr.fns[m].keep_labels = set()
                continue
            first = members[0]
            xdecls, lines = bodies[0]
            enter = 'switch(entry_){%sdefault:goto L_%x;}\n' % (
                ''.join('case 0x%xu:goto L_%x;' % (m, m) for m in members), first)
            src = ('static uint64_t S_%x_f(X86* X86_RESTRICT c,uint32_t ecx,uint32_t esp,uint32_t entry_){REGSF();'
                   'X86_ENTER(c,entry_);%s\n%s%s\nreturn X86_CRV(c);\n}\n' % (first, xdecls, enter, lines))
            for m in members:
                src += ('uint64_t F_%x_f(X86* X86_RESTRICT c,uint32_t ecx,uint32_t esp){return S_%x_f(c,ecx,esp,0x%xu);}\n'
                        'void F_%x(X86* c){F_%x_f(c,c->r[1],c->r[4]);}\n' % (m, first, m, m, m))
            shared_src[first] = (src, done[0][1])
            shared_skip.update(members[1:])
            n_regions += 1
            n_entries += len(members)
        print('shared regions: %d bodies serve %d entries' % (n_regions, n_entries), file=sys.stderr)
    inline_src = {}
    for i, s in enumerate(starts):
        if s in shared_skip:                        # its wrapper went with its region's body
            decls.append('void F_%x(X86* c);' % s)
            continue
        src, unh = shared_src[s] if s in shared_src else tr.fns[s].translate()
        total.update(unh)
        if s in tr.inline:
            head = 'uint64_t F_%x_f(X86* X86_RESTRICT c,uint32_t ecx,uint32_t esp){' % s
            body = src[len('X86_HOT("F_%x_f") ' % s):] if src.startswith('X86_HOT(') else src
            end = body.index('\nX86_HOT("F_%x") void F_%x(X86* c){' % (s, s)) if s in HOT_FUNCS else \
                body.index('\nvoid F_%x(X86* c){' % s)
            assert body.startswith(head), 'F_%x: no inline copy' % s
            inline_src[s] = 'X86_INLINE uint64_t F_%x_fi(X86* X86_RESTRICT c,uint32_t ecx,uint32_t esp){' % s + \
                body[len(head):end + 1]
        chunk.append(src)
        decls.append('void F_%x(X86* c);' % s)
        if len(chunk) >= args.per_file:
            flush()
        if i % 2000 == 0:
            print('%d/%d' % (i, len(starts)), file=sys.stderr)
    flush()
    # files from an earlier, larger translation would define functions twice
    for name in os.listdir(OUT):
        if name.startswith('f') and name.endswith('.c') and name[1:-2].isdigit() and int(name[1:-2]) >= nfile:
            os.remove(os.path.join(OUT, name))
    # declared first: a copy may call another's
    text = '#pragma once\n' + ''.join('X86_INLINE uint64_t F_%x_fi(X86* X86_RESTRICT c,uint32_t ecx,uint32_t esp);\n' % s
                                      for s in sorted(inline_src)) + \
        lanes(''.join(inline_src[s] for s in sorted(inline_src)))
    path = os.path.join(OUT, 'inline.h')
    if not os.path.exists(path) or open(path, encoding='utf-8').read() != text:
        with open(path, 'w', newline='\n') as fp:
            fp.write(text)
    with open(os.path.join(OUT, 'decls.h'), 'w', newline='\n') as fp:
        fp.write('#pragma once\n' + '\n'.join('void F_%x(X86* c);' % s for s in sorted(tr.funcs)) + '\n')
        if FAST:
            fp.write('\n'.join('uint64_t F_%x_f(X86* c,uint32_t ecx,uint32_t esp);' % s for s in sorted(tr.funcs)) + '\n')
    with open(os.path.join(OUT, 'functions.c'), 'w', newline='\n') as fp:
        fp.write('#include "x86.h"\n#include "decls.h"\n')
        fp.write('const X86FuncEntry x86_functions%s[]={\n' % SUFFIX)
        fp.write(''.join('{0x%xu,F_%x},\n' % (s, s) for s in sorted(tr.funcs)))
        fp.write('};\nconst uint32_t x86_function_count%s=%d;\n' % (SUFFIX, len(tr.funcs)))
    with open(os.path.join(OUT, 'unhandled.txt'), 'w') as fp:
        for k, v in total.most_common():
            fp.write('%6d %s\n' % (v, k))
    print('files %d, unhandled forms: %s' % (len(files), ', '.join('%s:%d' % kv for kv in total.most_common(25))))


if __name__ == '__main__':
    main()
