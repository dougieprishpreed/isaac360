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
// later start-up loads them from there before anything else. ISAAC360_IMAGE_CACHE=MB sets the memory cache (default
// 16, 0: off, the drive's too); ISAAC360_IMAGE_DISK=0 leaves the drive out; ISAAC360_IMAGE_CHECK=1 decodes every load
// as the game does and compares the pixels and the image's fields with the cached copy (logged when they differ).
#include "runtime.h"
#include "game_addrs.h"
#include "gl_vk.h"
#include "lz.h"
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
enum { DISK_MIN = 1u << 20, FORMAT_RGBA = 8, FIRST_LOAD_MIN = 1u << 20 };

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

// the decode's stream's file: "h1h2-size-checksum-settings", or empty (not an archive's entry)
std::string key_of(uint32_t stream) {
    if (!stream || stream + 16 > g_mem_size || RD32(stream) != kStreamVtable) return std::string();
    uint32_t entry = RD32(stream + 0xc);
    if (!entry || entry + 0x18 > g_mem_size) return std::string();
    char k[64];
    snprintf(k, sizeof(k), "%08x%08x-%08x-%08x-%02x", RD32(entry + 4), RD32(entry + 8), RD32(entry + 0x10),
             RD32(entry + 0x14), RD8(kSettings));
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
    _mkdir(disk_dir().c_str());
    FILE* f = fopen(tmp.c_str(), "wb");
    bool ok = f && fwrite(&w->bytes[0], 1, w->bytes.size(), f) == w->bytes.size();
    if (f) fclose(f);
    if (ok) {
        remove(w->path.c_str());
        ok = rename(tmp.c_str(), w->path.c_str()) == 0;
    }
#else
    mkdir(disk_dir().c_str(), 0777);
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    bool ok = fd >= 0 && write(fd, &w->bytes[0], w->bytes.size()) == (ssize_t)w->bytes.size();
    if (fd >= 0) close(fd);
    if (ok) ok = rename(tmp.c_str(), w->path.c_str()) == 0;
#endif
    if (!ok) recomp_log("image cache: %s not written", w->path.c_str());
    delete w;
}

// a large alpha copy to the drive, written on a thread of its own (the lock held)
void disk_store(const std::string& key, const CachedImage& img) {
    if (!disk_on() || !img.alpha || img.packed->size() < DISK_MIN || g_onDisk.count(key)) return;
    g_onDisk.insert(key);
    DiskWrite* w = new DiskWrite;
    w->path = disk_dir() + "/" + key + ".i360";
    w->bytes.assign(kMagic, kMagic + 8);
    const uint32_t v[8] = {img.w, img.h, img.tw, img.th, img.fmt, img.ratioX, img.ratioY, img.alpha ? 1u : 0u};
    for (int i = 0; i < 8; ++i)
        for (int k = 0; k < 4; ++k) w->bytes.push_back((uint8_t)(v[i] >> (8 * k)));
    w->bytes.insert(w->bytes.end(), img.packed->begin(), img.packed->end());
    ++g_diskWrites;
    recomp_log("image cache: %s to the drive (%ux%u, %u KB packed)", key.c_str(), img.tw, img.th,
               (unsigned)(img.packed->size() >> 10));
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
    {
        std::lock_guard<std::mutex> l(g_lock);
        std::unordered_map<std::string, CachedImage>::iterator it = g_cache.find(key);
        if (it != g_cache.end()) {
            it->second.lastUse = gl_frame_count();
            img = it->second;
            have = true;
        } else if (disk_on()) {
            disk_list();
            fromDisk = g_onDisk.count(key) != 0;
        }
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
    if (!have || checking()) {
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
    if (bytes < FIRST_LOAD_MIN && !checking()) {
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

// the room lines' counts, and the cache's share of host memory
void hle_image_stats(uint64_t* hits, uint64_t* misses, uint64_t* hitBytes, size_t* bytes) {
    std::lock_guard<std::mutex> l(g_lock);
    *hits = g_hits;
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
