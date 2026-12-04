// Decoded images kept across loads, and the large alpha ones (the TeamMeatEx font pages) kept on the drive too
// (translate.py HOST). Repentance+ loads a PNG through KAGE::Graphics::ImagePng (vtable 0xB9FF84): F_a118d0 finds or
// makes the image and opens the file's stream (F_a178d0), and the image's decode (slot 14, F_a64a50: this ecx, the
// stream and a word on the stack, ret 8) reads it with libpng, sets the image's size (F_a12d50(w, h, w): the size at
// +0x10/+0x14, the texture's powers of two at +0x18/+0x1C, their ratios at +0x20/+0x24), its format (+0x28: 8 RGBA,
// 6 RGB, 0 a palette's indices), takes a buffer from the game's allocator (F_a230b0(2, &size64)), fills it,
// premultiplies, and hands it to the upload (slot 22, F_a69b30(&buf): glTexImage2D of +0x18 x +0x1C, the buffer freed
// by F_a23160). v1.7.5's cache hooked that version's load-from-file and was never ported: every image decoded again
// at every load (a door's 5-14 MB of pixels), and the font pages, 21 MB of PNG and 151 MB of RGBA, at every start-up.
// A decode's stream is the archive's ArchivedFile; its entry (+0xC) holds the file's two name hashes (+4, +8), size
// (+0x10) and checksum (+0x14): the key, with the decoder's settings byte (0xC798E4: premultiplied alpha, sRGB).
//   A miss: the game decodes; at its upload (hle_image_upload) the buffer is named for gl_vk, which packs the pixels
//     (one byte a texel when they are white with their alpha) and hands the cache its copy (hle_image_store).
//   A hit: the image's size and format set as the decode sets them, a buffer from the same allocator, the upload
//     called with the texture given the packed copy (the buffer left unwritten): no reading, inflating, unfiltering
//     or premultiplying. Palette and RGB images (no named path in gl_vk) are left to the game.
// Alpha copies of DISK_MIN bytes or more also go to the save folder's imagecache/ (a host thread writes them) and a
// later start-up loads them from there before anything else.
// The prepared pack (360convert: tools/convert/image_pack.py) holds every 8-bit RGBA PNG of the game as the decode
// leaves it: game/images.i360pak (ISAAC360_IMAGE_PACK=path elsewhere), "I360PAK1", a count, the generator's version,
// then 64-byte entries sorted by the key (name hashes, size, checksum, decode bits), each with the image's fields and
// its packed pixels' place.
// Its images are made from the pack from the first load on, as the drive's copies are. The key's settings byte is
// only the decoder's bits (4 premultiplied alpha, 8 sRGB: F_a64a50 tests no other), so the PC's decodes (0x37) and the
// console's (0x77) share keys and the PC checks the pack (ISAAC360_IMAGE_CHECK=1). ISAAC360_IMAGE_DUMP=folder writes
// every decoded RGBA image there as <key>.i360 (the pack's reference). ISAAC360_IMAGE_CACHE=MB sets the memory cache (default
// 16, 0: off, the drive's too); ISAAC360_IMAGE_DISK=0 leaves the drive out; ISAAC360_IMAGE_CHECK=1 decodes every load
// as the game does and compares the pixels and the image's fields with the cached copy (logged when they differ).
#include "runtime.h"
#include "game_addrs.h"
#include "gl_vk.h"
#include "guest_lock.h"
#include "lz.h"
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#else
#include <dirent.h>
#include <malloc.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

uint32_t gl_frame_count();                          // shims_gl.cpp

namespace {
const uint32_t kImagePngVtable = game::kImagePngVtable, kSetSize = game::kImageSetSize, kTypedAlloc = game::kTypedAlloc;
const uint32_t kSettings = game::kDecoderSettings, kStreamVtable = game::kStreamVtable;
// A small image (under FIRST_LOAD_MIN of RGBA) is cached from its second load: the start-up's ~1,000 images (menus,
// the HUD, items) load once and stay, and copying them all filled newlib's arena, which keeps what it grows to (console
// boot 46: 36 MB at frame 3, 19 MB in use after); copies of FIRST_LOAD_MIN or more are the kernel's pages (big_alloc.c)
// and go back whole, and a large image's decode is the one worth sparing at its first reload.
enum { DISK_MIN = 1u << 20, FORMAT_RGBA = 8, FIRST_LOAD_MIN = 1u << 20, DECODE_BITS = 0x0c };

struct CachedImage {
    uint32_t w, h, tw, th, fmt;                     // the image's +0x10, +0x14, +0x18, +0x1C, +0x28 after its decode
    uint32_t ratioX, ratioY;                        // +0x20, +0x24 (the check)
    bool alpha;                                     // the packed copy is one byte a texel
    std::shared_ptr<const std::vector<uint8_t> > packed;
    uint32_t lastUse;
};

std::mutex g_lock;
std::unordered_map<std::string, CachedImage> g_cache;
std::unordered_map<uint32_t, std::string> g_decoding;   // image -> its key, from a missed decode to its upload
std::unordered_map<std::string, CachedImage> g_pending; // uploaded, waiting for the texture packer's copy
std::set<std::string> g_onDisk;                     // keys with a file in imagecache/ (listed at the first decode)
std::set<std::string> g_seen;                       // small images decoded once (FIRST_LOAD_MIN)
bool g_diskListed = false;
int g_check = -1;
uint64_t g_checked = 0, g_differ = 0;
size_t g_bytes = 0;
bool g_replaying = false;
uint64_t g_hits = 0, g_misses = 0, g_hitBytes = 0, g_diskHits = 0, g_diskWrites = 0;

size_t budget() {
    static const long mb = getenv("ISAAC360_IMAGE_CACHE") ? atol(getenv("ISAAC360_IMAGE_CACHE")) : 16;
    return mb > 0 ? (size_t)mb << 20 : 0;
}
bool disk_on() {
    static const bool on = budget() && (!getenv("ISAAC360_IMAGE_DISK") || atoi(getenv("ISAAC360_IMAGE_DISK")) != 0);
    return on;
}
bool checking() {
    if (g_check < 0) g_check = getenv("ISAAC360_IMAGE_CHECK") && atoi(getenv("ISAAC360_IMAGE_CHECK")) ? 1 : 0;
    return g_check != 0;
}
const char* dump_dir() {
    static const char* d = getenv("ISAAC360_IMAGE_DUMP") && *getenv("ISAAC360_IMAGE_DUMP") ? getenv("ISAAC360_IMAGE_DUMP") : 0;
    return d;
}

// the decode's stream's file: "h1h2-size-checksum-settings", or empty (not an archive's entry)
std::string key_of(uint32_t stream) {
    if (!stream || !guest_span(stream, 16) || RD32(stream) != kStreamVtable) return std::string();
    uint32_t entry = RD32(stream + 0xc);
    if (!entry || !guest_span(entry, 0x18)) return std::string();
    char k[64];
    snprintf(k, sizeof(k), "%08x%08x-%08x-%08x-%02x", RD32(entry + 4), RD32(entry + 8), RD32(entry + 0x10),
             RD32(entry + 0x14), RD8(kSettings) & DECODE_BITS);
    return k;
}

// the least recently used go until the cache fits (the lock held)
void trim(size_t keep) {
    while (g_bytes > keep && !g_cache.empty()) {
        std::unordered_map<std::string, CachedImage>::iterator oldest = g_cache.begin();
        for (std::unordered_map<std::string, CachedImage>::iterator it = g_cache.begin(); it != g_cache.end(); ++it)
            if (it->second.lastUse < oldest->second.lastUse) oldest = it;
        g_bytes -= oldest->second.packed->size();
        g_cache.erase(oldest);
    }
}

// ---- the prepared pack
// 32 bytes in memory (11,356 images: 355 KB): the file's other fields follow from w and h (checked as it is read)
struct PackEntry {
    uint32_t key[5];                                // name hashes, size, checksum, decode bits
    uint16_t w, h;
    uint32_t offset;
    uint32_t length;                                // the top bit: one byte a texel
};
const uint32_t ALPHA_BIT = 0x80000000u;

uint32_t next_pow2(uint32_t v) {
    uint32_t r = 1;
    while (r < v) r <<= 1;
    return r;
}

uint32_t ratio_bits(uint32_t n, uint32_t p) {
    float f = (float)n / (float)p;
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}
const char kPackMagic[8] = {'I', '3', '6', '0', 'P', 'A', 'K', '1'};
std::vector<PackEntry> g_pack;
bool g_packOpened = false;
#if defined(_WIN32)
FILE* g_packFile = 0;
#else
int g_packFd = -1;
#endif
uint64_t g_packHits = 0, g_packRereads = 0;   // images made from the pack; packed copies read again (gl_vk)

uint32_t le32(const uint8_t* q) { return (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24; }

bool pack_read(uint64_t offset, uint32_t length, uint8_t* out) {
#if defined(_WIN32)
    if (!g_packFile || _fseeki64(g_packFile, (long long)offset, SEEK_SET)) return false;
    return fread(out, 1, length, g_packFile) == length;
#else
    // In whole 16 KB blocks, as vfile.cpp's readers read the archives: an entry read from where it starts went at
    // ~3.8 MB/s on the console (boot 60: 306 KB in 80 ms at every floor change, a font page's 2.7 MB in 722 ms, a
    // title-screen hitch), aligned blocks at ~20 MB/s.
    if (g_packFd < 0) return false;
    enum { BLOCK = 16 << 10 };
    const uint64_t first = offset & ~(uint64_t)(BLOCK - 1);
    const uint64_t end = (offset + length + BLOCK - 1) & ~(uint64_t)(BLOCK - 1);
    const size_t span = (size_t)(end - first), skip = (size_t)(offset - first);
    uint8_t* buf = (uint8_t*)memalign(4096, span);
    if (!buf) return pread(g_packFd, out, length, (off_t)offset) == (ssize_t)length;
    const ssize_t got = pread(g_packFd, buf, span, (off_t)first);  // the last block may end past the file: short
    const bool ok = got >= 0 && (size_t)got >= skip + length;
    if (ok) memcpy(out, buf + skip, length);
    free(buf);
    return ok;
#endif
}

// the pack's index, read at the first decode (the lock held); none: every image decodes as before
void pack_open() {
    if (g_packOpened) return;
    g_packOpened = true;
    std::string path = getenv("ISAAC360_IMAGE_PACK") ? getenv("ISAAC360_IMAGE_PACK")
                                                      : recomp_config().gameDir + "/images.i360pak";
#if defined(_WIN32)
    g_packFile = fopen(path.c_str(), "rb");
#else
    g_packFd = open(path.c_str(), O_RDONLY);
#endif
    uint8_t head[16];
    if (!pack_read(0, 16, head) || memcmp(head, kPackMagic, 8)) {
        recomp_log("image cache: no prepared pack at %s (images decode as they load)", path.c_str());
        return;
    }
    const uint32_t count = le32(head + 8);
    if (count > 200000) {
        recomp_log("image cache: the prepared pack %s is unreadable", path.c_str());
        return;
    }
    // read 256 entries at a time; an entry whose fields are not what its size gives is left out (decoded as before)
    g_pack.reserve(count);
    static uint8_t raw[256 * 64];                   // one call (the lock held): off the thread's stack
    uint32_t odd = 0;
    for (uint32_t i = 0; i < count; i += 256) {
        const uint32_t n = count - i < 256 ? count - i : 256;
        if (!pack_read(16 + (uint64_t)i * 64, n * 64, raw)) {
            recomp_log("image cache: the prepared pack %s is unreadable", path.c_str());
            std::vector<PackEntry>().swap(g_pack);
            return;
        }
        for (uint32_t j = 0; j < n; ++j) {
            uint32_t f[16];
            for (int k = 0; k < 16; ++k) f[k] = le32(&raw[(size_t)j * 64 + 4 * k]);
            const uint32_t w = f[5], h = f[6];
            if (!w || !h || w > 0xffff || h > 0xffff || f[7] != next_pow2(w) || f[8] != next_pow2(h) ||
                f[9] != FORMAT_RGBA || f[10] != ratio_bits(w, f[7]) || f[11] != ratio_bits(h, f[8]) || f[12] > 1 ||
                !f[14] || (f[14] & ALPHA_BIT)) {
                ++odd;
                continue;
            }
            PackEntry e;
            memcpy(e.key, f, sizeof(e.key));
            e.w = (uint16_t)w;
            e.h = (uint16_t)h;
            e.offset = f[13];
            e.length = f[14] | (f[12] ? ALPHA_BIT : 0);
            g_pack.push_back(e);
        }
    }
    recomp_log("image cache: the prepared pack %s holds %u images (%u left out), %u KB of index",
               path.c_str(), (unsigned)g_pack.size(), odd, (unsigned)(g_pack.capacity() * sizeof(PackEntry) >> 10));
}

bool key_numbers(const std::string& key, uint32_t out[5]) {
    unsigned a, b, c, d, e;
    if (sscanf(key.c_str(), "%8x%8x-%8x-%8x-%2x", &a, &b, &c, &d, &e) != 5) return false;
    out[0] = a; out[1] = b; out[2] = c; out[3] = d; out[4] = e;
    return true;
}

const PackEntry* pack_find(const std::string& key) {
    uint32_t k[5];
    if (g_pack.empty() || !key_numbers(key, k)) return 0;
    size_t lo = 0, hi = g_pack.size();
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        const int c = memcmp(g_pack[mid].key, k, sizeof(k)) == 0 ? 0 :
            std::lexicographical_compare(g_pack[mid].key, g_pack[mid].key + 5, k, k + 5) ? -1 : 1;
        if (c == 0) return &g_pack[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

bool pack_load(const PackEntry& e, CachedImage& img) {
    const uint32_t length = e.length & ~ALPHA_BIT;
    std::vector<uint8_t> bytes(length);
    if (!length || !pack_read(e.offset, length, &bytes[0])) return false;
    img.w = e.w; img.h = e.h; img.tw = next_pow2(e.w); img.th = next_pow2(e.h); img.fmt = FORMAT_RGBA;
    img.ratioX = ratio_bits(img.w, img.tw); img.ratioY = ratio_bits(img.h, img.th); img.alpha = (e.length & ALPHA_BIT) != 0;
    img.packed = std::make_shared<std::vector<uint8_t> >(std::move(bytes));
    img.lastUse = gl_frame_count();
    return true;
}

// ---- the drive's copies: imagecache/<key>.i360, "I360IMG1", w, h, tw, th, fmt, ratioX, ratioY, alpha, the packed bytes
const char kMagic[8] = {'I', '3', '6', '0', 'I', 'M', 'G', '1'};
std::string disk_dir() { return recomp_config().saveDir + "/imagecache"; }

void disk_list() {
    if (g_diskListed) return;
    g_diskListed = true;
    std::string dir = disk_dir();
#if defined(_WIN32)
    std::string pattern = dir + "/*.i360";
    struct _finddata_t fd;
    intptr_t h = _findfirst(pattern.c_str(), &fd);
    if (h == -1) return;
    do {
        std::string n = fd.name;
        g_onDisk.insert(n.substr(0, n.size() - 5));
    } while (_findnext(h, &fd) == 0);
    _findclose(h);
#else
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() > 5 && n.compare(n.size() - 5, 5, ".i360") == 0) g_onDisk.insert(n.substr(0, n.size() - 5));
    }
    closedir(d);
#endif
}

bool read_whole(const std::string& path, std::vector<uint8_t>& out) {
#if defined(_WIN32)
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0);
    bool ok = n > 0 && fread(&out[0], 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
#else
    // one request for the whole file: newlib's stdio reads a USB drive 1 KB a request (xsdk stdio notes)
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    off_t n = lseek(fd, 0, SEEK_END);
    out.resize(n > 0 ? (size_t)n : 0);
    bool ok = n > 0 && pread(fd, &out[0], out.size(), 0) == (ssize_t)out.size();
    close(fd);
    return ok;
#endif
}

bool disk_load(const std::string& key, CachedImage& img) {
    std::vector<uint8_t> f;
    if (!read_whole(disk_dir() + "/" + key + ".i360", f) || f.size() < 8 + 4 * 8 || memcmp(&f[0], kMagic, 8))
        return false;
    uint32_t v[8];
    for (int i = 0; i < 8; ++i) v[i] = (uint32_t)f[8 + 4 * i] | (uint32_t)f[9 + 4 * i] << 8 |
                                        (uint32_t)f[10 + 4 * i] << 16 | (uint32_t)f[11 + 4 * i] << 24;
    img.w = v[0];
    img.h = v[1];
    img.tw = v[2];
    img.th = v[3];
    img.fmt = v[4];
    img.ratioX = v[5];
    img.ratioY = v[6];
    img.alpha = v[7] != 0;
    img.packed = std::make_shared<const std::vector<uint8_t> >(f.begin() + 40, f.end());
    img.lastUse = gl_frame_count();
    return true;
}

struct DiskWrite {
    std::string path;
    std::vector<uint8_t> bytes;
};
void disk_writer(void* arg) {
    DiskWrite* w = (DiskWrite*)arg;
    std::string tmp = w->path + ".part";
#if defined(_WIN32)
    _mkdir(dump_dir() ? dump_dir() : disk_dir().c_str());
    FILE* f = fopen(tmp.c_str(), "wb");
    bool ok = f && fwrite(&w->bytes[0], 1, w->bytes.size(), f) == w->bytes.size();
    if (f) fclose(f);
    if (ok) {
        remove(w->path.c_str());
        ok = rename(tmp.c_str(), w->path.c_str()) == 0;
    }
#else
    mkdir(dump_dir() ? dump_dir() : disk_dir().c_str(), 0777);
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    bool ok = fd >= 0 && write(fd, &w->bytes[0], w->bytes.size()) == (ssize_t)w->bytes.size();
    if (fd >= 0) close(fd);
    if (ok) ok = rename(tmp.c_str(), w->path.c_str()) == 0;
#endif
    if (!ok) recomp_log("image cache: %s not written", w->path.c_str());
    delete w;
}

// a large alpha copy to the drive, written on a thread of its own (the lock held); with ISAAC360_IMAGE_DUMP every
// decoded image to that folder
void disk_store(const std::string& key, const CachedImage& img) {
    const bool dump = dump_dir() != 0;
    // the pack's images are read from the pack (a decode of one happens only in the check)
    if (!dump && (!disk_on() || !img.alpha || img.packed->size() < DISK_MIN || g_onDisk.count(key) || pack_find(key)))
        return;
    if (!dump) g_onDisk.insert(key);
    DiskWrite* w = new DiskWrite;
    w->path = (dump ? std::string(dump_dir()) : disk_dir()) + "/" + key + ".i360";
    w->bytes.assign(kMagic, kMagic + 8);
    const uint32_t v[8] = {img.w, img.h, img.tw, img.th, img.fmt, img.ratioX, img.ratioY, img.alpha ? 1u : 0u};
    for (int i = 0; i < 8; ++i)
        for (int k = 0; k < 4; ++k) w->bytes.push_back((uint8_t)(v[i] >> (8 * k)));
    w->bytes.insert(w->bytes.end(), img.packed->begin(), img.packed->end());
    ++g_diskWrites;
    if (!dump)
        recomp_log("image cache: %s to the drive (%ux%u, %u KB packed)", key.c_str(), img.tw, img.th,
                   (unsigned)(img.packed->size() >> 10));
    if (dump) {
        disk_writer(w);                             // the dump's files in order, on the game's thread
        return;
    }
    if (!host_thread_start(disk_writer, w, 64u << 10, "io")) {
        g_onDisk.erase(key);                        // no thread: written at a later load
        delete w;
    }
}

// the cached copy's pixels against the guest buffer's fresh ones (ISAAC360_IMAGE_CHECK)
bool same_pixels(const CachedImage& img, uint32_t buf) {
    size_t n = (size_t)img.tw * img.th;
    std::vector<uint8_t> px(img.alpha ? n : n * 4);
    if (!lz_decompress(&(*img.packed)[0], img.packed->size(), &px[0], px.size())) return false;
    if (buf >= g_mem_size || n * 4 > g_mem_size - buf) return false;
    const uint8_t* g = g_mem + buf;
    if (!img.alpha) return !memcmp(&px[0], g, n * 4);
    for (size_t i = 0; i < n; ++i)
        if (g[4 * i] != px[i] || g[4 * i + 1] != px[i] || g[4 * i + 2] != px[i] || g[4 * i + 3] != px[i]) return false;
    return true;
}
}  // namespace

// ImagePng's decode (F_a64a50: this ecx, the stream, a word; ret 8): a cached file's image made without the file
extern "C" int hle_image_decode(X86* c) {
    // the main thread's chores (guest_lock.h) at each image too: the start-up reads images for seconds between frames
    if (g_mainChores.load(std::memory_order_relaxed) && guest_thread(c)->id == g_lockMainId) guest_lock_serve();
    if (!budget() || !gl_vk_enabled()) return 0;    // a hit leaves the buffer unwritten: gl_vk's named textures only
    const uint32_t self = c->r[1], esp = c->r[4], stream = RD32(esp + 4);
    if (!self || RD32(self) != kImagePngVtable) return 0;
    const std::string key = key_of(stream);
    {
        // an earlier image at this address whose decode never reached its upload (an error) leaves no key behind
        std::lock_guard<std::mutex> l(g_lock);
        g_decoding.erase(self);
    }
    if (key.empty()) return 0;
    CachedImage img = CachedImage();
    bool have = false, fromDisk = false;
    const PackEntry* packed = 0;
    {
        std::lock_guard<std::mutex> l(g_lock);
        std::unordered_map<std::string, CachedImage>::iterator it = g_cache.find(key);
        if (it != g_cache.end()) {
            it->second.lastUse = gl_frame_count();
            img = it->second;
            have = true;
        } else {
            pack_open();
            packed = pack_find(key);
            if (!packed && disk_on()) {
                disk_list();
                fromDisk = g_onDisk.count(key) != 0;
            }
        }
    }
    if (!have && packed && !dump_dir()) {
        MainStep step("image cache: reading an image from the prepared pack");
        have = pack_load(*packed, img);
        std::lock_guard<std::mutex> l(g_lock);
        if (have) ++g_packHits;
        else recomp_log("image cache: %s unreadable in the prepared pack", key.c_str());
    }
    if (!have && fromDisk) {
        MainStep step("image cache: reading an image's copy from the drive");
        have = disk_load(key, img);
        std::lock_guard<std::mutex> l(g_lock);
        if (have) ++g_diskHits;
        else g_onDisk.erase(key);                   // unreadable: decoded and written again
        recomp_log("image cache: %s %s from the drive (%ux%u, %u KB packed)", key.c_str(), have ? "loaded" : "unreadable",
                   img.tw, img.th, have ? (unsigned)(img.packed->size() >> 10) : 0u);
    }
    if (!have || checking() || dump_dir()) {
        std::lock_guard<std::mutex> l(g_lock);
        g_decoding[self] = key;
        ++g_misses;
        return 0;
    }
    // as the decode: the size, the format, the buffer (F_a230b0(2, &size64)), the upload with the buffer's pointer;
    // slots below the stack for the size and the buffer, the calls below them
    MainStep step("image cache: a cached image made (its size, its buffer, its upload)");
    c->r[4] = esp - 64;
    c->r[1] = self;
    const uint32_t sizeArgs[3] = {img.w, img.h, img.w};
    uint32_t ok = guest_call(c, kSetSize, 3, sizeArgs, true) & 0xff;
    if (!ok || RD32(self + 0x18) != img.tw || RD32(self + 0x1c) != img.th) {
        c->r[4] = esp;
        c->r[1] = self;
        return 0;                                   // the game's decode sets them again
    }
    WR32(self + 0x28, img.fmt);
    const uint32_t bytes = img.tw * img.th * 4;
    WR32(esp - 32, bytes);
    WR32(esp - 28, 0);
    const uint32_t allocArgs[2] = {2, esp - 32};
    uint32_t buf = guest_call(c, kTypedAlloc, 2, allocArgs, true);
    if (!buf || buf >= g_mem_size || bytes > g_mem_size - buf) {
        c->r[4] = esp;
        c->r[1] = self;
        return 0;
    }
    WR32(esp - 16, buf);
    g_replaying = true;
    gl_vk_next_pixels(buf, bytes, key, img.packed, false, img.alpha);
    c->r[1] = self;
    const uint32_t slotArg[1] = {esp - 16};
    ok = guest_call(c, RD32(RD32(self) + 0x58), 1, slotArg, true) & 0xff;
    gl_vk_next_pixels(0, 0, std::string(), std::shared_ptr<const std::vector<uint8_t> >(), false);
    g_replaying = false;
    {
        std::lock_guard<std::mutex> l(g_lock);
        ++g_hits;
        g_hitBytes += bytes;
    }
    c->r[0] = (c->r[0] & ~0xffu) | (ok ? 1u : 0u);
    c->r[4] = esp + 12;                             // the return address and the two words
    return 1;
}

// the upload (F_a69b30: this ecx, the buffer's pointer's address; ret 4): a missed decode's pixels named for the
// texture, whose packing hands the cache its copy; the game's code always runs
extern "C" int hle_image_upload(X86* c) {
    if (g_replaying || !budget() || !gl_vk_enabled()) return 0;
    const uint32_t self = c->r[1], esp = c->r[4];
    std::string key;
    {
        std::lock_guard<std::mutex> l(g_lock);
        std::unordered_map<uint32_t, std::string>::iterator it = g_decoding.find(self);
        if (it == g_decoding.end()) return 0;
        key.swap(it->second);
        g_decoding.erase(it);
    }
    CachedImage img;
    img.w = RD32(self + 0x10);
    img.h = RD32(self + 0x14);
    img.tw = RD32(self + 0x18);
    img.th = RD32(self + 0x1c);
    img.ratioX = RD32(self + 0x20);
    img.ratioY = RD32(self + 0x24);
    img.fmt = RD32(self + 0x28);
    img.alpha = false;
    img.lastUse = gl_frame_count();
    const uint32_t buf = RD32(RD32(esp + 4)), bytes = img.tw * img.th * 4;
    if (img.fmt != FORMAT_RGBA || !buf || buf >= g_mem_size || bytes > g_mem_size - buf || bytes > budget() * 4 ||
        !img.tw || !img.th)
        return 0;
    if (bytes < FIRST_LOAD_MIN && !checking() && !dump_dir()) {
        std::lock_guard<std::mutex> l(g_lock);
        if (g_seen.insert(key).second) return 0;    // its first load: not copied (a second one is)
    }
    if (checking()) {
        // this fresh decode against the cached copy (the memory's or the drive's)
        CachedImage had;
        bool have = false;
        {
            std::lock_guard<std::mutex> l(g_lock);
            std::unordered_map<std::string, CachedImage>::iterator old = g_cache.find(key);
            if (old != g_cache.end()) {
                had = old->second;
                have = true;
            } else if (const PackEntry* e = pack_find(key)) {
                have = pack_load(*e, had);
            } else if (g_onDisk.count(key)) {
                have = disk_load(key, had);
            }
        }
        if (have) {
            bool fields = had.w == img.w && had.h == img.h && had.tw == img.tw && had.th == img.th &&
                          had.fmt == img.fmt && had.ratioX == img.ratioX && had.ratioY == img.ratioY;
            bool same = fields && same_pixels(had, buf);
            std::lock_guard<std::mutex> l(g_lock);
            ++g_checked;
            if (!same && ++g_differ <= 20)
                recomp_log("image check: %s %s (%ux%u, %s)", key.c_str(), fields ? "pixels differ" : "fields differ",
                           img.tw, img.th, had.alpha ? "alpha" : "RGBA");
            if (g_checked % 200 == 0 || g_checked < 4)
                recomp_log("image check: %llu loads compared, %llu differ", (unsigned long long)g_checked,
                           (unsigned long long)g_differ);
        }
    }
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_pending[key] = img;
    }
    gl_vk_next_pixels(buf, bytes, key, std::shared_ptr<const std::vector<uint8_t> >(), true);
    return 0;
}

// the texture packer's copy of a first load's pixels (gl_vk.cpp, on the game's thread): into the cache, and a large
// alpha one to the drive
void hle_image_store(const std::string& key, const std::shared_ptr<const std::vector<uint8_t> >& packed, bool alpha) {
    std::lock_guard<std::mutex> l(g_lock);
    std::unordered_map<std::string, CachedImage>::iterator p = g_pending.find(key);
    if (p == g_pending.end()) return;
    CachedImage img = p->second;
    g_pending.erase(p);
    img.packed = packed;
    img.alpha = alpha;
    disk_store(key, img);
    std::unordered_map<std::string, CachedImage>::iterator old = g_cache.find(key);
    if (old != g_cache.end()) {
        g_bytes -= old->second.packed->size();
        g_cache.erase(old);
    }
    // the drive's copies are read from there again, and the memory keeps the smaller ones
    if (g_onDisk.count(key) || packed->size() > budget() / 2) return;
    g_bytes += packed->size();
    g_cache[key] = std::move(img);
    trim(budget());
}

// gl_vk.cpp: a texture of a file the pack holds may give its packed copy up while memory is short and read it from the
// pack again when it needs its image (console boot 53: 25 MB of packed copies held in a load that found no memory)
bool hle_image_in_pack(const std::string& key) {
    if (key.empty()) return false;
    std::lock_guard<std::mutex> l(g_lock);
    return pack_find(key) != 0;
}

bool hle_image_pack_bytes(const std::string& key, std::vector<uint8_t>& out, bool* alpha) {
    std::lock_guard<std::mutex> l(g_lock);
    const PackEntry* e = pack_find(key);
    if (!e) return false;
    const uint32_t length = e->length & ~ALPHA_BIT;
    out.resize(length);
    if (!length || !pack_read(e->offset, length, &out[0])) return false;
    *alpha = (e->length & ALPHA_BIT) != 0;
    ++g_packRereads;
    return true;
}

uint64_t hle_image_pack_rereads() {
    std::lock_guard<std::mutex> l(g_lock);
    return g_packRereads;
}

// the room lines' counts, and the cache's share of host memory
void hle_image_stats(uint64_t* hits, uint64_t* misses, uint64_t* hitBytes, size_t* bytes) {
    std::lock_guard<std::mutex> l(g_lock);
    *hits = g_hits;                                 // the pack's among them
    *misses = g_misses;
    *hitBytes = g_hitBytes;
    *bytes = g_bytes;
}

// with the console short of memory the cache gives back half of what it holds
void hle_image_trim_low() {
    std::lock_guard<std::mutex> l(g_lock);
    trim(g_bytes / 2);
}

bool hle_image_lock_free() {
    if (!g_lock.try_lock()) return false;
    g_lock.unlock();
    return true;
}
