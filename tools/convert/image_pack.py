"""image_pack: the prepared image pack, game/images.i360pak (360convert's last step).

Every 8-bit RGBA PNG in the game's archives, decoded as the game's ImagePng decode leaves it for its
upload and packed as the runtime packs a texture (tools/convert/imgpack.cpp says how), so the console makes each such
image from the pack at its first load instead of reading, inflating, unfiltering and premultiplying it
(src/recomp/hle_image.cpp). The file: "I360PAK1", the entry count (u32), the generator's version (u32), then 64-byte
entries sorted by their first five words, then the packed pixels. An entry: the key (the name's two
hashes, the file's size and checksum as the archive's table holds them, and the decoder's settings bits: 4,
premultiplied alpha, which the console and the PC set), w, h, tw, th, format (8), the ratios w / tw and h / th (float
bits), alpha (1: one byte a texel), the pixels' offset in the file and length, a spare word. Palette and RGB PNGs
(under 1%) are left to the game, as the runtime's cache leaves them.

    python tools/convert/image_pack.py <resources/packed folder> [more folders] <pack> [--jobs N]
    python tools/convert/image_pack.py <pack> --check <dump folder> [...]

--check compares the pack with the images the runtime decoded (ISAAC360_IMAGE_DUMP=folder: <key>.i360, "I360IMG1",
the eight fields, the packed pixels): fields and pixels must match. The slow loops are in imgpack.dll
(tools/convert/build_imgpack.cmd), which 360convert.exe carries.
"""
import ctypes
import glob
import os
import struct
import sys
import threading
import time
import zlib
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'recomp'))
import archives  # noqa: E402

MAGIC = b'I360PAK1'
VERSION = 2                                         # a pack from another version is made again (2: languages)
SETTINGS = 0x04                                     # hle_image.cpp key_of: settings & 0x0C (premultiplied, not sRGB)
# the archives with the game's images, oldest first: a name in two of them is read from the later one (the runtime's
# decodes in coverage and stress runs loaded no other copy). Then every language's archives (afterbirth_jp.a,
# repentance_de.a ...), read in that language over the others: all their images go in, each under its own key (its
# size and checksum differ from the English file's), so every language loads from the pack. Animations, config, fonts
# and rooms hold no RGBA PNG.
ARCHIVES = ['graphics.a', 'afterbirth.a', 'afterbirthp.a', 'repentance.a']
LANGUAGE_PREFIXES = ('afterbirth_', 'afterbirthp_', 'repentance_')
PNG_SIG = b'\x89PNG\r\n\x1a\n'


def helper():
    """imgpack.dll: beside the frozen exe's files, else build/convert (tools/convert/build_imgpack.cmd)."""
    places = [getattr(sys, '_MEIPASS', ''), HERE, os.path.join(ROOT, 'build', 'convert')]
    for p in places:
        path = os.path.join(p, 'imgpack.dll')
        if p and os.path.isfile(path):
            dll = ctypes.CDLL(path)
            dll.ip_checksum.restype = ctypes.c_uint32
            dll.ip_checksum.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
            dll.ip_unscramble_words.restype = None
            dll.ip_unscramble_words.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32]
            dll.ip_unscramble_blocks.restype = None
            dll.ip_unscramble_blocks.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_uint32), ctypes.c_size_t,
                                                 ctypes.c_uint32]
            dll.ip_image.restype = ctypes.POINTER(ctypes.c_uint8)
            dll.ip_image.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_int,
                                     ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_size_t)]
            dll.ip_unpack.restype = ctypes.c_int
            dll.ip_unpack.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]
            dll.ip_free.restype = None
            dll.ip_free.argtypes = [ctypes.POINTER(ctypes.c_uint8)]
            return dll
    raise SystemExit('imgpack.dll is missing: run tools\\convert\\build_imgpack.cmd')


def decode(dll, stream, version, size, hash2):
    """An entry's bytes (archives.decode_entry, the scramblers in the helper)."""
    if version == 0:
        n = (size + 3) & ~3
        buf = ctypes.create_string_buffer(archives.exact(stream, n), n)
        dll.ip_unscramble_words(buf, n, (hash2 ^ 0xf9524287) | 1)
        return buf.raw[:size]
    if version != 2:
        return archives.decode_entry(stream, version, size, hash2)
    inflater = zlib.decompressobj(-15)
    head = bytearray()
    raw, lens = [], []
    got = 0
    while got < size:
        header, = struct.unpack('<I', archives.exact(stream, 4))
        final = bool(header >> 31)
        n = header & 0x7fffffff
        if n > 2 * 1024 * 1024:
            raise ValueError('Invalid encoded block size %d' % n)
        block = archives.exact(stream, n)
        if not raw and not final and n == 1024:
            raw.append(block)                       # raw from here on (archives.py)
            lens.append(n)
            got += n
        elif raw:
            raw.append(block)
            lens.append(n)
            got += n
        else:
            chunk = inflater.decompress(block)
            if not chunk or len(chunk) > 1024:
                raise ValueError('Invalid decoded block length %d' % len(chunk))
            head += chunk
            got += len(chunk)
    if got != size:
        raise ValueError('Entry decodes to %d bytes, not %d' % (got, size))
    if not raw:
        return bytes(head)
    buf = ctypes.create_string_buffer(b''.join(raw), sum(lens))
    dll.ip_unscramble_blocks(buf, (ctypes.c_uint32 * len(lens))(*lens), len(lens), hash2)
    return bytes(head) + buf.raw


def png_rows(data):
    """(w, h, interlaced, inflated rows) of an 8-bit RGBA PNG, else None."""
    if data[:8] != PNG_SIG or data[12:16] != b'IHDR':
        return None
    w, h, depth, ctype, comp, filt, inter = struct.unpack('>IIBBBBB', data[16:29])
    if depth != 8 or ctype != 6 or comp or filt or inter > 1:
        return None
    idat = []
    i = 8
    while i + 8 <= len(data):
        n, = struct.unpack('>I', data[i:i + 4])
        kind = data[i + 4:i + 8]
        if kind == b'IDAT':
            idat.append(data[i + 8:i + 8 + n])
        elif kind == b'IEND':
            break
        i += 12 + n
    return w, h, inter, zlib.decompress(b''.join(idat))


def pack_image(dll, w, h, interlaced, rows):
    fields = (ctypes.c_uint32 * 8)()
    n = ctypes.c_size_t(0)
    p = dll.ip_image(rows, len(rows), w, h, interlaced, fields, ctypes.byref(n))
    if not p:
        return None
    try:
        return list(fields), ctypes.string_at(p, n.value)
    finally:
        dll.ip_free(p)


def archive_list(packed, languages=True):
    """ARCHIVES in a resources/packed folder, or in several (a later folder's archive replaces one of the same name:
    staging's converted archives over the game's), oldest first; then the language archives, by name."""
    found, lang = {}, {}
    for folder in ([packed] if isinstance(packed, str) else packed):
        for name in ARCHIVES:
            p = os.path.join(folder, name)
            if os.path.isfile(p):
                found[name] = p
        for p in glob.glob(os.path.join(folder, '*_*.a')):
            name = os.path.basename(p).lower()
            if name.startswith(LANGUAGE_PREFIXES):
                lang[name] = p
    out = [found[n] for n in ARCHIVES if n in found]
    return out + [lang[n] for n in sorted(lang)] if languages else out


def made_by(pack):
    """The generator version of an existing pack, or None."""
    try:
        with open(pack, 'rb') as f:
            head = f.read(16)
    except OSError:
        return None
    return struct.unpack_from('<I', head, 12)[0] if len(head) == 16 and head[:8] == MAGIC else None


def up_to_date(packed, pack):
    """A pack of this version, newer than every archive it is made from."""
    if made_by(pack) != VERSION:
        return False
    t = os.path.getmtime(pack)
    return all(os.path.getmtime(a) <= t for a in archive_list(packed))


def build(packed, pack, jobs=None, log=print):
    """Writes the pack from the archives in packed (resources/packed). Returns (images, bytes)."""
    dll = helper()
    jobs = jobs or min(16, os.cpu_count() or 4)
    latest = {}                                     # a name's copy in the latest archive (ARCHIVES) is the one read
    for path in archive_list(packed, languages=False):
        with open(path, 'rb') as f:
            version, table = archives.read_table(f, path)
        for e in table:
            latest[e[:2]] = (path, version, e)
    work = list(latest.values())
    have = set((e[0], e[1], e[3], e[4]) for _, _, e in work)
    langs = archive_list(packed)[len(archive_list(packed, languages=False)):]
    for path in langs:                              # each language's files under their own keys
        with open(path, 'rb') as f:
            version, table = archives.read_table(f, path)
        for e in table:
            k = (e[0], e[1], e[3], e[4])
            if k not in have:
                have.add(k)
                work.append((path, version, e))
    log('  %d archives (%d of them languages), %d files' % (len(archive_list(packed)), len(langs), len(work)))
    work.sort(key=lambda w: (w[0], w[2][2]))
    local = threading.local()
    counts = {'other': 0, 'bad': 0, 'done': 0}
    lock = threading.Lock()
    t0 = time.time()

    def one(item):
        path, version, (hash1, hash2, offset, size, expected) = item
        files = getattr(local, 'files', None)
        if files is None:
            files = local.files = {}
        f = files.get(path)
        if f is None:
            f = files[path] = open(path, 'rb')
        f.seek(offset)
        result = None
        try:
            data = decode(dll, f, version, size, hash2)
            if dll.ip_checksum(data, len(data)) != expected:
                raise ValueError('checksum')
            png = png_rows(data)
            if png is not None:
                packed_img = pack_image(dll, *png)
                if packed_img is None:
                    raise ValueError('rows')
                result = ((hash1, hash2, size, expected, SETTINGS), packed_img[0], packed_img[1])
            elif data[:8] == PNG_SIG:
                with lock:
                    counts['other'] += 1
        except (ValueError, zlib.error) as e:
            with lock:
                counts['bad'] += 1
                if counts['bad'] <= 5:
                    log('  %s: entry %08x%08x not read (%s)' % (os.path.basename(path), hash1, hash2, e))
        with lock:
            counts['done'] += 1
            if counts['done'] % 5000 == 0:
                log('  %d of %d files read (%.0f s)' % (counts['done'], len(work), time.time() - t0))
        return result

    images = {}
    with ThreadPoolExecutor(jobs) as pool:
        for r in pool.map(one, work, chunksize=16):
            if r is not None:
                images[r[0]] = r
    keys = sorted(images)
    tmp = pack + '.part'
    total = 0
    with open(tmp, 'wb') as out:
        out.write(MAGIC + struct.pack('<II', len(keys), VERSION))
        offset = 16 + 64 * len(keys)
        for k in keys:
            _, fields, data = images[k]
            out.write(struct.pack('<16I', *(list(k) + fields + [offset, len(data), 0])))
            offset += len(data)
        for k in keys:
            out.write(images[k][2])
            total += len(images[k][2])
    os.replace(tmp, pack)
    log('  %d images packed, %.1f MB (%d other PNGs left to the game, %d files unreadable) in %.0f s'
        % (len(keys), total / 1048576.0, counts['other'], counts['bad'], time.time() - t0))
    return len(keys), total


def read_pack(pack):
    with open(pack, 'rb') as f:
        data = f.read()
    if data[:8] != MAGIC:
        raise SystemExit('%s: not an image pack' % pack)
    count, = struct.unpack_from('<I', data, 8)
    entries = {}
    for i in range(count):
        e = struct.unpack_from('<16I', data, 16 + 64 * i)
        entries[e[:5]] = e
    return data, entries


def check(pack, folders):
    """The pack against the runtime's dumped images: 0 when every dump has a matching entry."""
    dll = helper()
    data, entries = read_pack(pack)
    seen = missing = differ = 0
    for folder in folders:
        for path in sorted(glob.glob(os.path.join(folder, '*.i360'))):
            name = os.path.basename(path)[:-5]
            try:
                h, size, cs, st = name.split('-')
                key = (int(h[:8], 16), int(h[8:], 16), int(size, 16), int(cs, 16), int(st, 16))
            except ValueError:
                continue
            seen += 1
            dump = open(path, 'rb').read()
            f = struct.unpack_from('<8I', dump, 8)
            e = entries.get(key)
            if e is None:
                missing += 1
                if missing <= 10:
                    print('  not in the pack: %s (%ux%u)' % (name, f[0], f[1]))
                continue
            w, h_, tw, th, fmt, rx, ry, al = f
            n = tw * th * (1 if al else 4)
            mine = ctypes.create_string_buffer(tw * th * (1 if e[12] else 4))
            theirs = ctypes.create_string_buffer(n)
            ok = (tuple(e[5:12]) == (w, h_, tw, th, fmt, rx, ry) and e[12] == al
                  and dll.ip_unpack(data[e[13]:e[13] + e[14]], e[14], mine, len(mine.raw))
                  and dll.ip_unpack(dump[40:], len(dump) - 40, theirs, n) and mine.raw == theirs.raw)
            if not ok:
                differ += 1
                if differ <= 10:
                    print('  differs: %s (pack %s, dump %s)' % (name, e[5:13], f))
    print('%d dumped images: %d match, %d not in the pack, %d differ' % (seen, seen - missing - differ, missing, differ))
    return missing + differ


def main():
    args = sys.argv[1:]
    jobs = None
    if '--jobs' in args:
        i = args.index('--jobs')
        jobs = int(args[i + 1])
        del args[i:i + 2]
    folders = []
    if '--check' in args:
        i = args.index('--check')
        folders = args[i + 1:]
        del args[i:]
    if folders:
        if len(args) != 1:
            raise SystemExit(__doc__)
        return 1 if check(args[0], folders) else 0
    if len(args) < 2:
        raise SystemExit(__doc__)
    build(args[:-1], args[-1], jobs)
    return 0


if __name__ == '__main__':
    sys.exit(main())
