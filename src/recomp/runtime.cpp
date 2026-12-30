// Host runtime of the recompiled game (runtime.h, docs/RECOMP_PLAN.md).
#include "runtime.h"
#include "game_addrs.h"
#include "guest_lock.h"
#include "vfile.h"
#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <new>
#include <thread>
#include <unordered_map>
#include <vector>
#include <sys/stat.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

uint8_t* g_mem = 0;
// Asked when guest memory can't be committed (out of the heap lock, then the allocation is tried once more): the GL
// layer gives back idle textures' images (gl_vk.cpp, on its own thread only). True if it freed any.
bool (*g_memoryPressureHook)() = 0;
// the program's start as its static initialisers ran (on the console: after the kernel loaded the XEX)
static const std::chrono::steady_clock::time_point g_programStart = std::chrono::steady_clock::now();
double recomp_seconds_running() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_programStart).count();
}
extern "C" const X86FuncEntry x86_functions_lua[];
extern "C" const uint32_t x86_function_count_lua;
extern "C" const X86FuncEntry x86_functions_msvcp[];
extern "C" const uint32_t x86_function_count_msvcp;
uint32_t g_mem_size = 0;

static RecompConfig g_cfg;
const RecompConfig& recomp_config() { return g_cfg; }

// The game folder stays read only: writes to it go to an overlay folder (saveDir/overlay), and reads look there
// first, so files the game writes beside itself (savedatapath.txt, mods/, data/) never touch the user's copy.
// The game opens its archives thousands of times while loading and each probe of the console's USB drive costs
// milliseconds, so lookups are remembered until the next write (the only way overlay entries appear).
static std::mutex g_pathLock;
static std::unordered_map<std::string, std::string> g_pathCache;
static std::unordered_map<std::string, bool> g_madeDirs;

// Folders known to be there or not, by their lower-case host path (FAT32 and Windows ignore case). The game checks
// each file it loads in every mod's resources folders (two a mod: resources and resources-dlc3), most of them missing,
// and each check was a stat on the console's USB drive: a file in a folder known to be missing is answered at once.
// Folders appear only through make_dirs (the game removes none).
static std::mutex g_dirLock;
static std::unordered_map<std::string, bool> g_dirThere;

static std::string dir_key(const std::string& dir) {
    std::string k = dir;
    for (size_t i = 0; i < k.size(); ++i) k[i] = (char)tolower((unsigned char)k[i]);
    while (k.size() > 1 && k[k.size() - 1] == '/') k.erase(k.size() - 1);
    return k;
}

static void dir_made(const std::string& dir) {
    std::lock_guard<std::mutex> l(g_dirLock);
    g_dirThere[dir_key(dir)] = true;
}

static bool dir_there(const std::string& dir) {
    std::string k = dir_key(dir);
    {
        std::lock_guard<std::mutex> l(g_dirLock);
        std::unordered_map<std::string, bool>::iterator it = g_dirThere.find(k);
        if (it != g_dirThere.end()) return it->second;
    }
    struct stat st;
    bool there = stat(dir.c_str(), &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
    std::lock_guard<std::mutex> l(g_dirLock);
    g_dirThere[k] = there;
    return there;
}

static void make_dirs(const std::string& path) {
    for (size_t i = 1; i < path.size(); ++i)
        if (path[i] == '/') {
            std::string dir = path.substr(0, i);
            if (g_madeDirs.count(dir)) continue;
#if defined(_WIN32)
            CreateDirectoryA(dir.c_str(), 0);
#else
            mkdir(dir.c_str(), 0777);
#endif
            g_madeDirs[dir] = true;
            dir_made(dir);
        }
}

// a file or a folder (the game checks its save folders with GetFileAttributes and _access)
bool recomp_host_exists(const std::string& path, bool* isDir) {
    if (vf_writing(path)) vf_drain();   // a file the writer thread has yet to open is still to come
    std::string p = path;
    while (p.size() > 1 && p[p.size() - 1] == '/') p.erase(p.size() - 1);
    size_t slash = p.find_last_of('/');
    if (slash != std::string::npos && slash > 0 && !dir_there(p.substr(0, slash))) return false;
    struct stat st;
    if (stat(p.c_str(), &st) != 0) return false;
    if (isDir) *isDir = (st.st_mode & S_IFMT) == S_IFDIR;
    return true;
}

// The game's current folder. Windows gives an absolute path, and the game builds its mods folder ("%s/" "mods/") and
// its mods' data folder from it, then opens absolute paths from the disk (an existence check, then the file) and
// relative ones only through the file index it made at start-up. With "." for the folder a mod's files were looked up
// in that index as "./mods/<mod>//metadata.xml", which never matches the index's "mods/<mod>/metadata.xml": no mod
// loaded, and the game wrote a new metadata.xml over the mod's own. Host paths take the root off again.
const char* recomp_game_root() { return "C:\\isaac360"; }

// s (with '/' for '\') below the game root -> relative to the game folder
static bool strip_game_root(std::string& s) {
    static const char root[] = "c:/isaac360";
    const size_t n = sizeof(root) - 1;
    if (s.size() < n || (s.size() > n && s[n] != '/')) return false;
    for (size_t i = 0; i < n; ++i)
        if (tolower((unsigned char)s[i]) != root[i]) return false;
    size_t at = n;
    while (at < s.size() && s[at] == '/') ++at;
    s.erase(0, at);
    return true;
}

// a relative path with no "./" parts or doubled slashes ("mods/<mod>//metadata.xml" is how the game spells them)
static void tidy_relative(std::string& s) {
    while (s.compare(0, 2, "./") == 0) s.erase(0, 2);
    for (size_t at; (at = s.find("//")) != std::string::npos;) s.erase(at, 1);
    for (size_t at; (at = s.find("/./")) != std::string::npos;) s.erase(at, 2);
}

// a guest path as the cache compares them: slashes, no leading "./" or trailing "/", lower case (FAT32 and Windows
// ignore case)
static std::string path_key(std::string s) {
    for (size_t i = 0; i < s.size(); ++i) s[i] = s[i] == '\\' ? '/' : (char)tolower((unsigned char)s[i]);
    strip_game_root(s);
    tidy_relative(s);
    while (!s.empty() && s[s.size() - 1] == '/') s.erase(s.size() - 1);
    return s;
}

// A write can make an overlay entry appear: the lookups of that path and of its folders go (the folders may be new
// in the overlay too). Others stay: clearing them all made every open after the game's CreateDirectory at a door
// probe the USB drive again (console boot 15's door profile: fopen 5%).
static void forget_written(const std::string& p) {
    std::string target = path_key(p);
    for (std::unordered_map<std::string, std::string>::iterator it = g_pathCache.begin(); it != g_pathCache.end();) {
        std::string k = path_key(it->first);
        if (k == target || (target.size() > k.size() && target.compare(0, k.size(), k) == 0 && target[k.size()] == '/'))
            it = g_pathCache.erase(it);
        else
            ++it;
    }
}

// The console's drives take no '+' in a name (0xC0000033, console boot 29), and Repentance+ saves in "Binding of
// Isaac Repentance+" as "rep+persistentgamedata1.dat": host names have '^' for it in every folder (no name of the
// game's has one; mods do, such as EID's "descriptions/ab+" its Lua requires, and tools/360convert.py renames them),
// and listings give it back (recomp_guest_name).
static std::string saved_name(std::string s) {
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] == '+') s[i] = '^';
    return s;
}

std::string recomp_guest_name(const std::string& hostName) {
    std::string s = hostName;
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] == '^') s[i] = '+';
    return s;
}

std::string recomp_host_path(const std::string& p, bool write) {
    std::string s = p;
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] == '\\') s[i] = '/';
    std::lock_guard<std::mutex> l(g_pathLock);
    if (write) forget_written(s);
    else {
        std::unordered_map<std::string, std::string>::iterator it = g_pathCache.find(s);
        if (it != g_pathCache.end()) return it->second;
    }
    std::string key = s, out;
    size_t mg = s.find("documents/my games/");
    if (mg == std::string::npos) mg = s.find("Documents/My Games/");
    bool rooted = mg == std::string::npos && strip_game_root(s);
    bool absolute = !rooted && ((s.size() > 1 && s[1] == ':') || (!s.empty() && s[0] == '/'));
    if (mg != std::string::npos) {
        out = g_cfg.saveDir + "/" + saved_name(s.substr(mg + 10));
        if (write) make_dirs(out);
    } else if (absolute) {
        out = s;
    } else {
        tidy_relative(s);
        s = saved_name(s);
        std::string overlay = g_cfg.saveDir + "/overlay/" + s;
        if (write) {
            make_dirs(overlay);
            return overlay;
        }
        if (recomp_host_exists(overlay, 0)) out = overlay;
        // converted data (the console's archives, tools/recomp/console_sfx.py) in place of the game's own
        else if (!g_cfg.dataOverlay.empty() && recomp_host_exists(g_cfg.dataOverlay + "/" + s, 0))
            out = g_cfg.dataOverlay + "/" + s;
        else out = g_cfg.gameDir + "/" + s;
    }
    if (!write) {
        // a path in a missing folder is not kept: the folder cache answers it as quickly, and the game probes every
        // mod's resources folders for each file it loads, which kept a path for every file loaded times every mod
        size_t slash = out.find_last_of('/');
        if (slash == std::string::npos || slash == 0 || dir_there(out.substr(0, slash))) g_pathCache[key] = out;
    }
    return out;
}

std::string recomp_host_path(const std::string& p) { return recomp_host_path(p, false); }

std::string recomp_out_dir() {
    const char* d = getenv("ISAAC360_OUT_DIR");
    return d && *d ? d : "build/recomp";
}

// a folder as the game sees it is the overlay's, the converted data's and the game folder's together (listings
// merge them, the first one holding a name wins)
std::vector<std::string> recomp_host_dirs(const std::string& p) {
    vf_drain();
    std::string s = p;
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] == '\\') s[i] = '/';
    std::vector<std::string> all, out;
    bool docs = s.find("documents/my games/") != std::string::npos || s.find("Documents/My Games/") != std::string::npos;
    bool rooted = !docs && strip_game_root(s);
    bool absolute = !rooted && ((s.size() > 1 && s[1] == ':') || (!s.empty() && s[0] == '/'));
    if (docs || absolute) {
        all.push_back(recomp_host_path(s));
    } else {
        tidy_relative(s);
        if (s.empty()) s = ".";
        s = saved_name(s);
        all.push_back(g_cfg.saveDir + "/overlay/" + s);
        if (!g_cfg.dataOverlay.empty()) all.push_back(g_cfg.dataOverlay + "/" + s);
        all.push_back(g_cfg.gameDir + "/" + s);
    }
    for (size_t i = 0; i < all.size(); ++i) {
        bool dir = false;
        if (recomp_host_exists(all[i], &dir) && dir) out.push_back(all[i]);
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ log
// Lines go to a writer thread, which writes and flushes them at once: on the console each flush is a USB write of
// milliseconds, and the 600-frame summary (sixty lines) held the game's thread ~600 ms. recomp_log_drain waits for
// the queue (before an exit or a fatal stop), five seconds at most: a writer stuck in a frozen heap kept Back + Start
// from quitting (boot 13). The writer holds the lock only to take the queue, never while it frees the lines.
// On the console a write reaches the FAT driver's cache, not the drive: a console that froze and was switched off lost
// the last seconds of the log (console boot 45 ended at a Continue's load with not one of the watchdog's lines, which
// it logs every 5 s without frames). The writer flushes the file to the drive (fsync: NtFlushBuffersFile) a second
// after it last wrote, or at once after a line that begins "watchdog" or "FATAL".
// During play the lines wait (ISAAC360_LOG_HOLD=1, the console's default): a write and its flush share the USB drive
// with the game's music stream and loads (xsdk-logging-costs: real 360 games never write to the medium they read
// from). They go when no frame has ended for 150 ms (a load, a stall, a menu's long frame), at once for an urgent
// line (watchdog, FATAL, fault, exit) or a drain, and at the latest once 30 s or 512 KB are queued.
static FILE* g_log = 0;
static std::mutex g_logLock;
static std::condition_variable g_logWake, g_logIdle;
static std::deque<std::string> g_logQueue;
static bool g_logWriter = false, g_logWriting = false;
static bool g_logUrgent = false;                    // under g_logLock: an urgent line is queued
static int g_logDrains = 0;                         // under g_logLock: drains waiting (no holding)
static size_t g_logBytes = 0;                       // under g_logLock: the queue's bytes
static std::chrono::steady_clock::time_point g_logFirst;   // under g_logLock: when the oldest queued line came
uint32_t gl_frame_count();                          // shims_gl.cpp

static bool log_hold() {
#if defined(ISAAC360_XSDK)
    static const bool hold = !getenv("ISAAC360_LOG_HOLD") || atoi(getenv("ISAAC360_LOG_HOLD")) != 0;
#else
    static const bool hold = getenv("ISAAC360_LOG_HOLD") && atoi(getenv("ISAAC360_LOG_HOLD")) != 0;
#endif
    return hold;
}

static bool log_urgent(const std::string& s) {
    return !s.compare(0, 8, "watchdog") || !s.compare(0, 5, "FATAL") || !s.compare(0, 5, "fault") ||
           !s.compare(0, 4, "exit") || !s.compare(0, 9, "game exit") || !s.compare(0, 5, "stall");
}

// the platform's thread placement, once recomp_run has it: the writer starts with the first line, before that
static void (*volatile g_logPlace)(const char* role) = 0;

static void log_sync() {
#if !defined(_WIN32)
    if (g_log) fsync(fileno(g_log));
#endif
}

static void log_writer(void*) {
    typedef std::chrono::steady_clock LogClock;
    std::unique_lock<std::mutex> l(g_logLock);
    bool unsynced = false;
    LogClock::time_point written = LogClock::now();
    for (;;) {
        while (g_logQueue.empty()) {
            if (!unsynced) {
                g_logWake.wait(l);
                continue;
            }
            if (g_logWake.wait_until(l, written + std::chrono::seconds(1)) == std::cv_status::timeout &&
                g_logQueue.empty()) {
                g_logWriting = true;
                l.unlock();
                log_sync();
                l.lock();
                g_logWriting = false;
                unsynced = false;
                g_logIdle.notify_all();
            }
        }
        if (log_hold()) {                               // during play the lines wait (above)
            const std::chrono::milliseconds gap(150);
            uint32_t seen = gl_frame_count();
            LogClock::time_point since = LogClock::now();
            while (!g_logDrains && !g_logUrgent && g_logBytes < (512u << 10) &&
                   LogClock::now() - g_logFirst < std::chrono::seconds(30)) {
                g_logWake.wait_until(l, since + gap);
                if (LogClock::now() < since + gap) continue;       // woken by a new line
                const uint32_t f = gl_frame_count();
                if (f == seen) break;                              // no frame ended in the gap: a load or a stall
                seen = f;
                since = LogClock::now();
            }
        }
        {
            std::deque<std::string> lines;
            lines.swap(g_logQueue);
            g_logUrgent = false;
            g_logBytes = 0;
            g_logWriting = true;
            l.unlock();
            static bool placed = false;
            if (!placed && g_logPlace) {                 // off the game's hardware thread (it never setjmps)
                placed = true;
                g_logPlace("io");
            }
            bool urgent = false;
            for (size_t i = 0; i < lines.size(); ++i) {
                fputs(lines[i].c_str(), stdout);
                if (g_log) fputs(lines[i].c_str(), g_log);
                if (!lines[i].compare(0, 8, "watchdog") || !lines[i].compare(0, 5, "FATAL")) urgent = true;
            }
            fflush(stdout);
            if (g_log) fflush(g_log);
            written = LogClock::now();
            unsynced = true;
            if (urgent) {
                log_sync();
                unsynced = false;
            }
        }
        l.lock();
        g_logWriting = false;
        g_logIdle.notify_all();
    }
}

void recomp_log(const char* fmt, ...) {
    char line[2048];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof(line) - 2, fmt, a);
    va_end(a);
    size_t n = strlen(line);
    if (!n || line[n - 1] != '\n') strcat(line, "\n");
    std::string text(line);
    std::lock_guard<std::mutex> g(g_logLock);
    if (!g_logWriter) {
        g_logWriter = host_thread_start(log_writer, 0, 128u << 10, "io");
        if (!g_logWriter) {
            // no thread for the writer: this line written here (host_thread_start logs nothing, so no lock is taken
            // again inside this one)
            fputs(line, stdout);
            fflush(stdout);
            if (g_log) {
                fputs(line, g_log);
                fflush(g_log);
            }
            return;
        }
    }
    if (g_logQueue.empty()) g_logFirst = std::chrono::steady_clock::now();
    g_logBytes += text.size();
    if (log_urgent(text)) g_logUrgent = true;
    g_logQueue.push_back(std::string());
    g_logQueue.back().swap(text);
    g_logWake.notify_one();
}

void recomp_log_drain() {
    std::unique_lock<std::mutex> l(g_logLock);
    std::chrono::steady_clock::time_point until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    ++g_logDrains;                                   // the writer holds nothing back now
    g_logWake.notify_one();
    bool idle = true;
    while (!g_logQueue.empty() || g_logWriting)
        if (g_logIdle.wait_until(l, until) == std::cv_status::timeout) {
            idle = false;
            break;
        }
    --g_logDrains;
    if (idle) log_sync();                            // the writer is idle: the lines to the drive before an exit
}

bool recomp_log_try_drain(int ms) {
    std::chrono::steady_clock::time_point until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    std::unique_lock<std::mutex> l(g_logLock, std::defer_lock);
    while (!l.try_lock()) {
        if (std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ++g_logDrains;
    g_logWake.notify_one();
    bool idle = true;
    while (!g_logQueue.empty() || g_logWriting)
        if (g_logIdle.wait_until(l, until) == std::cv_status::timeout) {
            idle = false;
            break;
        }
    --g_logDrains;
    if (idle) log_sync();
    return idle;
}

static uint32_t stack_scan_end(X86* c, uint32_t sp, uint32_t range);   // below: a stack scan's end
static inline bool scan_fits(uint32_t a, uint32_t n, uint32_t end);
bool guest_page_given(uint32_t a);

// guest call stack: return addresses on the guest stack that follow a call into translated code
void guest_backtrace(X86* c) {
    uint32_t sp = c->r[4], end = stack_scan_end(c, sp, 0x4000);
    int shown = 0;
    for (uint32_t a = sp; scan_fits(a, 4, end) && shown < 24; a += 4) {
        if (guest_page_given(a)) break;
        uint32_t v = RD32(a);
        if (v >= kGuestImageBase + 0x1000 && v < kGuestImageBase + 0x743000) {
            recomp_log("  [esp+%04x] %08x", a - sp, v);
            ++shown;
        }
    }
    // the frame chain (ebp, then each saved ebp): the return address of each frame, which the scan above misses past
    // its 24 values (a stack check's failure is reported from deep below the frame whose check failed)
    uint32_t bp = c->r[5];
    std::string chain;
    for (int i = 0; i < 12 && bp >= sp && !(bp & 3) && scan_fits(bp, 8, end) && !guest_page_given(bp); ++i) {
        char b[24];
        snprintf(b, sizeof(b), " %08x", RD32(bp + 4));
        chain += b;
        uint32_t next = RD32(bp);
        if (next <= bp) break;
        bp = next;
    }
    if (!chain.empty()) recomp_log("  frames (ebp chain):%s", chain.c_str());
}

// The host's memory gone (a C++ allocation failed): a line straight to the log, allocating nothing, then out to the
// dashboard. The console has no fault handler, and the abort or null pointer after a failed allocation froze it.
extern uint32_t (*g_hostFreeMemory)();               // shims_gl.cpp (set by host_xsdk.cpp)
extern uint32_t (*g_hostHeapBytes)();
extern bool (*g_hostReserveRelease)();               // shims_gl.cpp: the console's emergency reserve
extern uint32_t (*g_hostReserveUses)();
uint64_t gl_vk_image_bytes();                        // gl_vk.cpp
uint64_t gl_vk_packed_bytes();
static void out_of_host_memory() {
    static std::atomic<int> once(0);
    if (once.fetch_add(1) == 0) {
        char line[256];
        snprintf(line, sizeof(line), "FATAL out of host memory (an allocation failed): free %u MB, host heap %u MB, guest "
                 "heap %u MB, images %u MB (+%u MB packed), the emergency reserve used %u times\n",
                 g_hostFreeMemory ? g_hostFreeMemory() >> 20 : 0, g_hostHeapBytes ? g_hostHeapBytes() >> 20 : 0,
                 guest_heap_used() >> 20, (unsigned)(gl_vk_image_bytes() >> 20), (unsigned)(gl_vk_packed_bytes() >> 20),
                 g_hostReserveUses ? g_hostReserveUses() : 0);
        fputs(line, stdout);
        fflush(stdout);
        if (g_log) {
            fputs(line, g_log);
            fflush(g_log);
        }
    }
    recomp_log_drain();
    host_before_exit();
    _exit(3);
}

void esp_trace_dump();                               // below (ISAAC360_ESP_TRACE)
void recomp_fatal(X86* c, const char* fmt, ...) {
    char line[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);
    recomp_log("FATAL %s", line);
    if (c) {
        recomp_log("  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x", c->r[0], c->r[1], c->r[2],
                   c->r[3], c->r[4], c->r[5], c->r[6], c->r[7]);
        guest_backtrace(c);
    }
    esp_trace_dump();
    recomp_log_drain();
    host_before_exit();
    _exit(3);
}

void x86_unimpl(X86* c, uint32_t eip, const char* what) { recomp_fatal(c, "unimplemented %s at %08x", what, eip); }
void x86_bad_jump(X86* c, uint32_t eip, uint32_t target) { recomp_fatal(c, "switch at %08x to unknown %08x", eip, target); }
void x86_unreachable(X86* c, uint32_t eip) { recomp_fatal(c, "reached unreachable code at %08x", eip); }

void x86_espcheck(X86* c, uint32_t esp, uint32_t eip) {
    uint32_t base = RD32(c->fs_base + 4), limit = RD32(c->fs_base + 8);
    if (esp >= limit && esp <= base) return;
    recomp_fatal(c, "regcheck: the call at %08x returned esp %08x, outside the stack %08x-%08x", eip, esp, limit, base);
}

void x86_regcheck(X86* c, uint32_t fn, uint32_t eip, int reg, uint32_t entry, uint32_t now) {
    static std::mutex lock;
    static std::set<uint64_t> seen;
    static const char* const names[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    std::lock_guard<std::mutex> l(lock);
    if (!seen.insert((uint64_t)fn << 8 | (uint32_t)reg).second) return;
    recomp_log("regcheck: F_%x left by %08x changed %s (%08x -> %08x), which it is taken to preserve", fn, eip,
               names[reg & 7], entry, now);
    (void)c;
}

// ------------------------------------------------------------------------------------------------ strings
std::string guest_str(uint32_t a, size_t max) {
    if (!a || a >= g_mem_size) return std::string();
    const char* p = (const char*)g_mem + a;
    const size_t room = std::min<size_t>(max, g_mem_size - a);
    const void* z = memchr(p, 0, room);
    return std::string(p, z ? (size_t)((const char*)z - p) : room);
}

std::u16string guest_wstr(uint32_t a) {
    std::u16string s;
    if (!a) return s;
    for (;;) {
        uint16_t ch = RD16(a);
        a += 2;
        if (!ch) break;
        s += (char16_t)ch;
    }
    return s;
}

void guest_write_str(uint32_t a, const std::string& s, uint32_t cap) {
    if (!a || !cap) return;
    uint32_t n = (uint32_t)std::min<size_t>(s.size(), cap - 1);
    memcpy(g_mem + a, s.data(), n);
    g_mem[a + n] = 0;
}

// ------------------------------------------------------------------------------------------------ heap
// Blocks carry an 16-byte header in guest memory: size (bytes after the header) and a magic. Small sizes come
// from per-class free lists, large ones from an address-ordered free map with coalescing. The bookkeeping is
// host side, so a guest overflow cannot corrupt it (the magic catches a bad free).
namespace {
std::mutex g_heapLock;
uint32_t g_heapTop = 0, g_heapEnd = 0;
std::vector<std::pair<uint32_t, uint32_t> > g_reserved;      // guest ranges the heap must skip
std::vector<uint32_t> g_bins[129];                           // classes of 16 bytes up to 2048
uint32_t g_committed = 0;                                    // guest memory committed so far (reserved runs)
std::map<uint32_t, uint32_t> g_freeBig;                      // address -> size (header included)
uint32_t g_used = 0;
const uint32_t kMagic = 0x48454150;                          // 'HEAP'

// ISAAC360_HEAP_CHECK=1, a debug heap for overruns and use after free (the races a guest thread can make): each block
// keeps 16 more bytes, and the bytes past its requested size (to its end) hold 0xFD until it is freed and checked;
// a freed block is filled with 0xDD and held back from reuse until 32 MB of later frees have passed, then checked
// again before it goes back. Each failure is logged with where the block was made and freed (shims_crt.cpp).
int g_heapCheck = -1;
struct HeldBlock {
    uint32_t block, need;
};
std::deque<HeldBlock> g_held;
uint32_t g_heldBytes = 0;
std::unordered_map<uint32_t, std::string> g_heapSites;      // block -> "made from ..." (", freed from ...")
const uint32_t kFreed = 0x44454144;                          // 'DEAD': a held block
const uint32_t kHoldBytes = 32u << 20;

// Free runs given back to the console (RecompConfig::decommitMemory, the console only). The heap commits as it grows
// and kept all of it: the ending's video and credits took its high mark from 111 to 142 MB, and the menu after them
// had 33 MB of the console free when it froze (boot 26). While the console's free memory is under kGiveBackBelow
// (checked at each allocation of a megabyte or more and every 30 frames), the whole 64 KB pages of each free run of
// kGiveBackRun or more go back (Windows' heap decommits a big free block's pages the same way); a block taken from
// such a run commits its pages again first (fresh, zeroed). Nothing changes while memory is plentiful.
const uint32_t kPage = 64u << 10, kGiveBackRun = 256u << 10, kGiveBackBelow = 48u << 20;
std::vector<uint8_t> g_pageGiven;                            // per 64 KB page of guest memory: given back
// Freed memory goes back only once it has been free a while: per 64 KB page, the heap epoch (one each 30 frames,
// guest_heap_frame) of the last free that touched it, and pages freed this epoch or the one before stay committed.
// The game may read what it just freed, which Windows' heap keeps readable; a page given back faults on the console,
// and a fault there freezes it (console boot 37: a freeze at an exit to the menu, whose long load frees and gives
// back much while its frame, and so the epoch, stands still).
std::vector<uint32_t> g_pageFreedEpoch;
uint32_t g_heapEpoch = 2;
uint32_t g_givenBytes = 0;

// the pages [first, last) given back again, committed (the heap lock held). False when the console has no memory for
// them: those pages stay given back (uncommitted), and the block that wanted them isn't used. It went on before as if
// committed, and the game's first write to such a page faulted.
bool take_back_pages(uint32_t first, uint32_t last) {
    for (uint32_t p = first; p < last;) {
        if (!g_pageGiven[p]) {
            ++p;
            continue;
        }
        uint32_t q = p;
        while (q < last && g_pageGiven[q]) ++q;
        if (!g_cfg.commitMemory(g_mem, p * kPage, (q - p) * kPage)) {
            recomp_log("guest memory: committing %u KB again at %08x failed", (q - p) * (kPage >> 10), p * kPage);
            return false;
        }
        for (uint32_t i = p; i < q; ++i) g_pageGiven[i] = 0;
        g_givenBytes -= (q - p) * kPage;
        p = q;
    }
    return true;
}

// before a block [block, block + total) taken from a free run is used (the heap lock held); false: not usable
bool recommit(uint32_t block, uint32_t total) {
    if (!g_givenBytes) return true;
    return take_back_pages(block / kPage, (block + total + kPage - 1) / kPage);
}

// each free run's whole pages, for runs of kGiveBackRun or more (the heap lock held)
void give_back_runs() {
    uint32_t gave = 0;
    for (std::map<uint32_t, uint32_t>::iterator it = g_freeBig.begin(); it != g_freeBig.end(); ++it) {
        uint32_t a = (it->first + kPage - 1) / kPage, b = (it->first + it->second) / kPage;
        if (b <= a || (b - a) * kPage < kGiveBackRun) continue;
        for (uint32_t p = a; p < b;) {
            if (g_pageGiven[p]) {
                ++p;
                continue;
            }
            if (p < g_pageFreedEpoch.size() && g_pageFreedEpoch[p] + 2 > g_heapEpoch) {
                ++p;
                continue;
            }
            uint32_t q = p;
            while (q < b && !g_pageGiven[q] && !(q < g_pageFreedEpoch.size() && g_pageFreedEpoch[q] + 2 > g_heapEpoch))
                g_pageGiven[q++] = 1;
            if (g_cfg.decommitMemory(g_mem, p * kPage, (q - p) * kPage)) {
                gave += (q - p) * kPage;
            } else {
                for (uint32_t i = p; i < q; ++i) g_pageGiven[i] = 0;
            }
            p = q;
        }
    }
    g_givenBytes += gave;
    if (gave) {
        static int logged = 0;
        if (logged++ < 40)
            recomp_log("guest memory: %u MB of free runs given back to the console (%u MB given back in all)", gave >> 20,
                       g_givenBytes >> 20);
    }
}

// the check (the heap lock held)
void maybe_give_back() {
    if (!g_cfg.decommitMemory || !g_cfg.freeMemory || g_heapCheck) return;
    if (g_pageGiven.empty()) g_pageGiven.assign(g_mem_size / kPage + 1, 0);
    if (g_cfg.freeMemory() < kGiveBackBelow) give_back_runs();
}

uint32_t carve(uint32_t total) {
    for (;;) {
        uint32_t at = g_heapTop;
        bool moved = false;
        for (size_t i = 0; i < g_reserved.size(); ++i)
            if (at < g_reserved[i].second && at + total > g_reserved[i].first) {
                g_heapTop = g_reserved[i].second;
                moved = true;
            }
        if (moved) continue;
        if (at + total > g_heapEnd || at + total < at) return 0;
        if (g_cfg.commitMemory && at + total > g_committed) {
            uint32_t to = (at + total + 0xFFFFF) & ~0xFFFFFu;
            if (to > g_heapEnd) to = g_heapEnd;
            if (!g_cfg.commitMemory(g_mem, g_committed, to - g_committed)) {
                recomp_log("guest memory: committing %u MB failed", to >> 20);
                return 0;
            }
            g_committed = to;
        }
        g_heapTop = at + total;
        return at;
    }
}
}

static GuestHeapStats g_heapStats;

// Small blocks (256 bytes and less) without a header: each from a 64 KB slab of one size, its class kept per 64 KB of
// guest memory (g_slabClass), each slab's blocks in use in a bitmap (a free of a block not in use is logged and left,
// as the header's magic did). The game keeps ~850,000 blocks of 64 bytes or less (Repentance+'s room configs: a
// stress run of 12 floors held 466,894 of ~16 bytes from one site), and the 16-byte header and the rounding doubled
// them: 96.8 MB of blocks took 125 MB; console boot 44 ran out of memory at an Exit with the game's heap at 133 MB,
// 14 floor types into the stress test. ISAAC360_HEAP_CHECK (the debug heap) keeps headers on every block. A fresh
// profile's start-up failed on the PC with these slabs (a stack check in the options writer): not the slabs but
// clang's miscompiled packed return (x86.h, x86_zext32), which the main stack, moved by the slabs, brought out.
enum { kSlab = 64u << 10, kSlabMax = 256, kSlabClasses = kSlabMax / 16 };
static uint32_t g_slabMax = kSlabMax;                        // ISAAC360_SLAB_MAX (guest_heap_checking)
static std::vector<uint8_t> g_slabClass;                     // per 64 KB of guest memory: 0, or the class + 1
static std::vector<uint64_t*> g_slabUsed;                    // per 64 KB: the slab's bitmap (one bit each 16 bytes)
struct SlabClass {
    uint32_t cur, end;                                       // the newest slab's untouched blocks
    std::vector<uint32_t> free;
};
static SlabClass g_slabs[kSlabClasses];
static uint32_t g_slabBytes = 0;                             // slabs made (the memory parts)

// a free run back to the big free map, merged with its neighbours (the heap lock held)
static void free_run(uint32_t at, uint32_t size) {
    if (size < 32) return;                                   // a sliver: kept by nothing (at most once a slab)
    std::map<uint32_t, uint32_t>::iterator next = g_freeBig.lower_bound(at);
    if (next != g_freeBig.end() && next->first == at + size) {
        size += next->second;
        g_freeBig.erase(next);
    }
    std::map<uint32_t, uint32_t>::iterator prev = g_freeBig.lower_bound(at);
    if (prev != g_freeBig.begin()) {
        --prev;
        if (prev->first + prev->second == at) {
            prev->second += size;
            return;
        }
    }
    g_freeBig[at] = size;
}

// a new 64 KB slab, aligned (the heap lock held): from a free run that holds one (what a load or an Exit freed), else
// from the heap's end with only the padding its alignment needs; what is left of the run or the padding goes back to
// the free map. (Carving two slabs' worth each time and freeing the unused half left a 64 KB run behind every slab: a
// PC stress run's heap top 193 MB against 184 without slabs, with 19 MB fewer bytes in use.)
static uint32_t new_slab() {
    if (g_slabClass.empty()) {
        g_slabClass.assign(g_mem_size / kSlab + 1, 0);
        g_slabUsed.assign(g_mem_size / kSlab + 1, (uint64_t*)0);
    }
    for (std::map<uint32_t, uint32_t>::iterator it = g_freeBig.begin(); it != g_freeBig.end(); ++it) {
        const uint32_t at = it->first, n = it->second;
        const uint32_t slab = (at + kSlab - 1) & ~(kSlab - 1);
        if (slab < at || slab + kSlab > at + n) continue;
        if (!recommit(slab, kSlab)) continue;               // its pages given back and the console has none for them
        g_freeBig.erase(it);
        free_run(at, slab - at);
        free_run(slab + kSlab, at + n - (slab + kSlab));
        g_slabBytes += kSlab;
        return slab;
    }
    uint32_t total = ((kSlab - (g_heapTop & (kSlab - 1))) & (kSlab - 1)) + kSlab;
    uint32_t at = carve(total);
    if (at && ((at + kSlab - 1) & ~(kSlab - 1)) + kSlab > at + total) {   // carve stepped over a reserved range
        free_run(at, total);
        total = 2 * kSlab;
        at = carve(total);
    }
    if (!at) return 0;
    const uint32_t slab = (at + kSlab - 1) & ~(kSlab - 1);
    free_run(at, slab - at);
    free_run(slab + kSlab, at + total - (slab + kSlab));
    g_slabBytes += kSlab;
    return slab;
}

// a small block of class c (16 * (c + 1) bytes), or 0 (the heap lock held)
static uint32_t slab_take(uint32_t c) {
    SlabClass& sc = g_slabs[c];
    const uint32_t size = 16 * (c + 1);
    uint32_t p;
    if (!sc.free.empty()) {
        p = sc.free.back();
        sc.free.pop_back();
    } else {
        if (sc.cur + size > sc.end) {
            uint32_t slab = new_slab();
            if (!slab) return 0;
            g_slabClass[slab / kSlab] = (uint8_t)(c + 1);
            g_slabUsed[slab / kSlab] = new uint64_t[kSlab / 16 / 64]();
            sc.cur = slab;
            sc.end = slab + kSlab - kSlab % size;
        }
        p = sc.cur;
        sc.cur += size;
    }
    uint32_t bit = (p % kSlab) / 16;
    g_slabUsed[p / kSlab][bit >> 6] |= 1ull << (bit & 63);
    return p;
}

// a small block's class + 1, or 0 for a block with a header
static inline uint32_t slab_class_of(uint32_t p) {
    return !g_slabClass.empty() && p / kSlab < g_slabClass.size() ? g_slabClass[p / kSlab] : 0;
}

// a small block back (the heap lock held); false: not one in use
static bool slab_give(uint32_t p, uint32_t cls) {
    const uint32_t size = 16 * cls;
    uint32_t off = p % kSlab, bit = off / 16;
    uint64_t& word = g_slabUsed[p / kSlab][bit >> 6];
    if (off % size || !(word & (1ull << (bit & 63)))) return false;
    word &= ~(1ull << (bit & 63));
    g_slabs[cls - 1].free.push_back(p);
    return true;
}

static uint64_t g_slabUsedBytes = 0;                        // small blocks from slabs in use (the memory parts)

void guest_heap_parts(GuestHeapParts* out) {
    std::lock_guard<std::mutex> g(g_heapLock);
    out->slabs = g_slabBytes;
    out->slabUsed = g_slabUsedBytes;
    out->smallFree = 0;
    for (int i = 0; i < 129; ++i) out->smallFree += (uint64_t)g_bins[i].size() * (16u * i + 16);
    for (int i = 0; i < kSlabClasses; ++i) out->smallFree += (uint64_t)g_slabs[i].free.size() * (16u * (i + 1));
    out->runsFree = 0;
    for (std::map<uint32_t, uint32_t>::const_iterator it = g_freeBig.begin(); it != g_freeBig.end(); ++it)
        out->runsFree += it->second;
    out->given = g_givenBytes;
    out->top = g_heapTop - kGuestHeapLow;
}

void guest_heap_stats(GuestHeapStats* out) {
    std::lock_guard<std::mutex> g(g_heapLock);
    *out = g_heapStats;
    out->freeRuns = (uint32_t)g_freeBig.size();
}

// gives a block back to the free lists (the heap lock held)
static void release_block(uint32_t block, uint32_t need) {
    if (need <= 2048) {
        g_bins[need >> 4].push_back(block);
        return;
    }
    uint32_t total = need + (g_heapCheck ? 32 : 16);
    if (!g_pageGiven.empty()) {
        if (g_pageFreedEpoch.empty()) g_pageFreedEpoch.assign(g_pageGiven.size(), 0);
        for (uint32_t p = block / kPage, last = (block + total - 1) / kPage; p <= last && p < g_pageFreedEpoch.size(); ++p)
            g_pageFreedEpoch[p] = g_heapEpoch;
    }
    std::map<uint32_t, uint32_t>::iterator next = g_freeBig.lower_bound(block);
    if (next != g_freeBig.end() && next->first == block + total) {
        total += next->second;
        g_freeBig.erase(next);
    }
    std::map<uint32_t, uint32_t>::iterator prev = g_freeBig.lower_bound(block);
    if (prev != g_freeBig.begin()) {
        --prev;
        if (prev->first + prev->second == block) {
            prev->second += total;
            return;
        }
    }
    g_freeBig[block] = total;
}

static std::string heap_site(uint32_t block) {
    std::unordered_map<uint32_t, std::string>::iterator it = g_heapSites.find(block);
    return it == g_heapSites.end() ? std::string("made from an unknown site") : it->second;
}

// ISAAC360_HEAP_CHECK: the fill of the oldest held blocks, then their release (the heap lock held)
static void release_held(uint32_t keep) {
    while (g_heldBytes > keep && !g_held.empty()) {
        HeldBlock h = g_held.front();
        g_held.pop_front();
        g_heldBytes -= h.need + 32;
        const uint8_t* p = g_mem + h.block + 16;
        for (uint32_t i = 0; i < h.need; ++i)
            if (p[i] != 0xDD) {
                recomp_log("heap check: block %08x (%u bytes, %s) was written after it was freed: at +%u %02x %02x %02x %02x",
                           h.block + 16, h.need, heap_site(h.block).c_str(), i, p[i], i + 1 < h.need ? p[i + 1] : 0,
                           i + 2 < h.need ? p[i + 2] : 0, i + 3 < h.need ? p[i + 3] : 0);
                break;
            }
        WR32(h.block + 4, 0);
        g_heapSites.erase(h.block);
        release_block(h.block, h.need);
    }
}

bool guest_heap_checking() {
    if (g_heapCheck < 0) {
        g_heapCheck = getenv("ISAAC360_HEAP_CHECK") && atoi(getenv("ISAAC360_HEAP_CHECK")) ? 1 : 0;
        // ISAAC360_SLAB_MAX=N: blocks of N bytes and less from slabs (0: none, every block with its header, as before)
        if (const char* m = getenv("ISAAC360_SLAB_MAX")) g_slabMax = std::min<uint32_t>((uint32_t)atoi(m), kSlabMax);
    }
    return g_heapCheck != 0;
}

void guest_heap_note(uint32_t p, const char* what, const std::string& where) {
    if (!p || !g_heapCheck) return;
    std::lock_guard<std::mutex> g(g_heapLock);
    std::string& s = g_heapSites[p - 16];
    s = s.empty() ? std::string(what) + " " + where : s + ", " + what + " " + where;
}

// a block of total bytes (header included) from the free lists or the heap's end; total grows by a free run's
// remainder too small to keep (the heap lock held)
static uint32_t take_block(uint32_t need, uint32_t& total) {
    if (need <= 2048) {
        std::vector<uint32_t>& bin = g_bins[need >> 4];
        if (bin.empty()) return carve(total);
        uint32_t block = bin.back();
        bin.pop_back();
        return block;
    }
    ++g_heapStats.big;
    if (total >= (1u << 20)) maybe_give_back();
    for (std::map<uint32_t, uint32_t>::iterator it = g_freeBig.begin(); it != g_freeBig.end(); ++it, ++g_heapStats.scanned)
        if (it->second >= total) {
            uint32_t block = it->first, rest = it->second - total;
            // a run whose given-back pages can't be committed again stays free and the next one is tried (console
            // boot 35: the first fit failed and the allocation with it, though other runs needed no commit)
            if (!recommit(block, rest >= 4096 ? total : total + rest)) continue;
            g_freeBig.erase(it);
            if (rest >= 4096) g_freeBig[block + total] = rest;
            else total += rest;
            return block;
        }
    return carve(total);
}

uint32_t guest_malloc(uint32_t size) {
    if (size == 0) size = 1;
    uint32_t need = (size + 15) & ~15u;
    guest_heap_checking();
    std::unique_lock<std::mutex> g(g_heapLock);
    ++g_heapStats.allocs;
    if (need <= g_slabMax && !g_heapCheck) {                // a small block, from a slab of its size
        const uint32_t c = need / 16 - 1;
        uint32_t p = slab_take(c);
        if (!p && g_memoryPressureHook) {
            g.unlock();
            bool freed = g_memoryPressureHook();
            g.lock();
            if (freed) p = slab_take(c);
        }
        if (!p && g_hostReserveRelease && g_hostReserveRelease()) p = slab_take(c);
        if (!p) {
            recomp_log("guest heap exhausted: %u bytes requested, %u in use", size, g_used);
            return 0;
        }
        g_used += need;
        g_slabUsedBytes += need;
        return p;
    }
    uint32_t total = need + (g_heapCheck ? 32 : 16);
    uint32_t block = take_block(need, total);
    if (!block && g_heapCheck && !g_held.empty()) {
        release_held(0);                             // held blocks go back before the heap counts as full
        block = take_block(need, total);
    }
    if (!block && g_memoryPressureHook) {            // the console's memory short: the GL layer's idle images go first
        g.unlock();
        bool freed = g_memoryPressureHook();
        g.lock();
        if (freed) {
            total = need + (g_heapCheck ? 32 : 16);
            block = take_block(need, total);
        }
    }
    // the last resort, on any thread: the host's emergency reserve (the GL layer's next safe point makes room and takes
    // it back; console boot 38)
    if (!block && g_hostReserveRelease && g_hostReserveRelease()) {
        total = need + (g_heapCheck ? 32 : 16);
        block = take_block(need, total);
    }
    if (!block) {
        recomp_log("guest heap exhausted: %u bytes requested, %u in use", size, g_used);
        return 0;
    }
    uint32_t extra = g_heapCheck ? 32 : 16;
    WR32(block, total - extra);
    WR32(block + 4, kMagic);
    g_used += total;
    if (g_heapCheck) {
        need = total - extra;
        WR32(block + 8, size);
        memset(g_mem + block + 16 + size, 0xFD, need + 16 - size);
        g_heapSites.erase(block);
    }
    return block + 16;
}

// the requested size under ISAAC360_HEAP_CHECK (its 0xFD bytes follow it), else the block's whole size
uint32_t guest_block_size(uint32_t p) {
    if (!p) return 0;
    if (uint32_t cls = slab_class_of(p)) return 16 * cls;
    return RD32(p - 16 + (g_heapCheck ? 8 : 0));
}
uint32_t guest_heap_used() { return g_used; }

// every 30 frames (shims_gl.cpp): the free-memory check of maybe_give_back
void guest_heap_frame() {
    std::lock_guard<std::mutex> g(g_heapLock);
    ++g_heapEpoch;
    maybe_give_back();
}

void guest_heap_give_back() {
    std::lock_guard<std::mutex> g(g_heapLock);
    maybe_give_back();
}

// a guest address on a page given back (host code reading memory the game may have freed checks this first)
bool guest_page_given(uint32_t a) {
    uint32_t p = a / kPage;
    return g_givenBytes && p < g_pageGiven.size() && g_pageGiven[p];
}
uint32_t guest_given_bytes() { return g_givenBytes; }
uint32_t guest_heap_top() { return g_heapTop; }

void guest_free(uint32_t p) {
    if (!p) return;
    std::lock_guard<std::mutex> g(g_heapLock);
    if (uint32_t cls = slab_class_of(p)) {              // a small block from a slab
        if (slab_give(p, cls)) {
            g_used -= 16 * cls;
            g_slabUsedBytes -= 16 * cls;
        } else {
            recomp_log("guest free of a bad block %08x (a slab's, not in use)", p);
        }
        return;
    }
    uint32_t block = p - 16;
    if (RD32(block + 4) != kMagic) {
        if (g_heapCheck && RD32(block + 4) == kFreed)
            recomp_log("heap check: block %08x (%s) freed again", p, heap_site(block).c_str());
        else
            recomp_log("guest free of a bad block %08x", p);
        return;
    }
    uint32_t need = RD32(block);
    if (!g_heapCheck) {
        WR32(block + 4, 0);
        g_used -= need + 16;
        release_block(block, need);
        return;
    }
    uint32_t asked = RD32(block + 8);
    const uint8_t* tail = g_mem + p;
    for (uint32_t i = asked; i < need + 16; ++i)
        if (tail[i] != 0xFD) {
            recomp_log("heap check: block %08x (%u bytes, %s) was written %u bytes past its end", p, asked,
                       heap_site(block).c_str(), i - asked + 1);
            break;
        }
    WR32(block + 4, kFreed);
    memset(g_mem + p, 0xDD, need);
    g_used -= need + 32;
    g_held.push_back(HeldBlock{block, need});
    g_heldBytes += need + 32;
    release_held(kHoldBytes);
}

uint32_t guest_realloc(uint32_t p, uint32_t size) {
    if (!p) return guest_malloc(size);
    if (!size) {
        guest_free(p);
        return 0;
    }
    uint32_t old = guest_block_size(p);
    if (size <= old && !g_heapCheck) return p;
    uint32_t q = guest_malloc(size);
    if (q) {
        memcpy(g_mem + q, g_mem + p, std::min(old, size));
        guest_free(p);
    }
    return q;
}

uint32_t guest_calloc(uint32_t n, uint32_t size) {
    uint64_t total = (uint64_t)n * size;
    if (total > 0x7fffffff) return 0;
    uint32_t p = guest_malloc((uint32_t)total);
    if (p) memset(g_mem + p, 0, (size_t)total);
    return p;
}

// ------------------------------------------------------------------------------------------------ virtual memory
// VirtualAlloc's reservations for the game's own allocator (Repentance+ links mimalloc, which takes 4 MB segments
// from the OS, aligned to 4 MB, and commits and decommits within them). They come from the top of guest memory down,
// the heap growing up to the lowest of them (g_heapEnd). Commits are tracked per 64 KB page: a page committed is zero
// as on Windows (the host commits it fresh, or it is cleared), a page decommitted whole goes back to the host
// (RecompConfig::decommitMemory), and decommitted bytes in a page still committed are cleared, so a later commit
// finds them zero too. A release decommits the whole reservation.
namespace {
std::map<uint32_t, uint32_t> g_vmRegions;                    // reservation base -> size (64 KB multiples)
std::vector<uint8_t> g_vmCommitted;                          // per 64 KB page of guest memory
uint32_t g_vmCommittedBytes = 0;

void vm_raise_heap_end() {
    g_heapEnd = g_vmRegions.empty() ? g_mem_size : g_vmRegions.begin()->first;
}

// False when the console has no memory for them: those pages stay uncommitted and VirtualAlloc fails. Before, a
// failed commit was taken for the PC's case (no commits: the pages cleared), so the clear wrote to uncommitted
// pages and the console stopped (boot 32, the menu's load after a run).
bool vm_commit_pages(uint32_t first, uint32_t last) {
    for (uint32_t p = first; p < last;) {
        if (g_vmCommitted[p]) {
            ++p;
            continue;
        }
        uint32_t q = p;
        while (q < last && !g_vmCommitted[q]) ++q;
        if (!g_cfg.commitMemory) {
            memset(g_mem + p * kPage, 0, (size_t)(q - p) * kPage);
        } else if (!g_cfg.commitMemory(g_mem, p * kPage, (q - p) * kPage)) {
            recomp_log("guest memory: committing %u KB for VirtualAlloc at %08x failed", (q - p) * (kPage >> 10),
                       p * kPage);
            return false;
        }
        for (uint32_t i = p; i < q; ++i) g_vmCommitted[i] = 1;
        g_vmCommittedBytes += (q - p) * kPage;
        p = q;
    }
    return true;
}

void vm_decommit(uint32_t a, uint32_t size) {
    uint32_t end = a + size, first = (a + kPage - 1) / kPage, last = end / kPage;
    for (uint32_t p = a / kPage; p * kPage < end; ++p) {   // bytes of pages that stay: cleared
        if (!g_vmCommitted[p] || (p >= first && p < last)) continue;
        uint32_t s = std::max(a, p * kPage), e = std::min(end, (p + 1) * kPage);
        memset(g_mem + s, 0, e - s);
    }
    for (uint32_t p = first; p < last;) {
        if (!g_vmCommitted[p]) {
            ++p;
            continue;
        }
        uint32_t q = p;
        while (q < last && g_vmCommitted[q]) g_vmCommitted[q++] = 0;
        if (!g_cfg.decommitMemory || !g_cfg.decommitMemory(g_mem, p * kPage, (q - p) * kPage))
            memset(g_mem + p * kPage, 0, (size_t)(q - p) * kPage);
        g_vmCommittedBytes -= (q - p) * kPage;
        p = q;
    }
}

// the reservation holding a, or end
std::map<uint32_t, uint32_t>::iterator vm_region_of(uint32_t a) {
    std::map<uint32_t, uint32_t>::iterator it = g_vmRegions.upper_bound(a);
    if (it == g_vmRegions.begin()) return g_vmRegions.end();
    --it;
    return a < it->first + it->second ? it : g_vmRegions.end();
}
}  // namespace

uint32_t guest_vm_reserve(uint32_t want, uint32_t size) {
    std::lock_guard<std::mutex> g(g_heapLock);
    if (g_vmCommitted.empty()) g_vmCommitted.assign(g_mem_size / kPage + 1, 0);
    size = (size + kPage - 1) & ~(kPage - 1);
    if (!size) return 0;
    uint32_t at = 0;
    if (want) {
        want &= ~(kPage - 1);
        if (want < g_heapTop || want + size > g_mem_size || want + size < want) return 0;
        std::map<uint32_t, uint32_t>::iterator next = g_vmRegions.lower_bound(want);
        if (next != g_vmRegions.end() && next->first < want + size) return 0;
        if (next != g_vmRegions.begin()) {
            std::map<uint32_t, uint32_t>::iterator prev = next;
            --prev;
            if (prev->first + prev->second > want) return 0;
        }
        at = want;
    } else {
        // the highest gap that fits, aligned to 4 MB for 4 MB or more (mimalloc's segments), else to 64 KB
        uint32_t align = size >= (4u << 20) ? (4u << 20) : kPage;
        uint32_t top = g_mem_size;
        for (std::map<uint32_t, uint32_t>::reverse_iterator it = g_vmRegions.rbegin();; ++it) {
            uint32_t bottom = it == g_vmRegions.rend() ? g_heapTop : it->first + it->second;
            if (top >= size) {
                uint32_t cand = (top - size) & ~(align - 1);
                if (cand >= bottom && cand + size <= top) {
                    at = cand;
                    break;
                }
            }
            if (it == g_vmRegions.rend()) break;
            top = it->first;
        }
        if (!at) return 0;
    }
    g_vmRegions[at] = size;
    vm_raise_heap_end();
    return at;
}

bool guest_vm_commit(uint32_t a, uint32_t size) {
    for (int attempt = 0;; ++attempt) {
        {
            std::lock_guard<std::mutex> g(g_heapLock);
            std::map<uint32_t, uint32_t>::iterator r = vm_region_of(a);
            if (r == g_vmRegions.end() || a + size > r->first + r->second) return false;
            if (vm_commit_pages(a / kPage, (a + size + kPage - 1) / kPage)) return true;
        }
        // the console's memory short: the GL layer's idle images go (on its thread), then the host's emergency reserve
        if (attempt == 0 && g_memoryPressureHook && g_memoryPressureHook()) continue;
        if (attempt >= 2 || !g_hostReserveRelease || !g_hostReserveRelease()) return false;
        attempt = 1;
    }
}

bool guest_vm_decommit(uint32_t a, uint32_t size) {
    std::lock_guard<std::mutex> g(g_heapLock);
    std::map<uint32_t, uint32_t>::iterator r = vm_region_of(a);
    if (r == g_vmRegions.end()) return false;
    if (!size || a + size > r->first + r->second) size = r->first + r->second - a;
    vm_decommit(a, size);
    return true;
}

bool guest_vm_release(uint32_t a) {
    std::lock_guard<std::mutex> g(g_heapLock);
    std::map<uint32_t, uint32_t>::iterator r = g_vmRegions.find(a);
    if (r == g_vmRegions.end()) return false;
    vm_decommit(r->first, r->second);
    g_vmRegions.erase(r);
    vm_raise_heap_end();
    return true;
}

// VirtualQuery's view of a: 0 free, 1 reserved, 2 committed; base and size of the run of pages in that state
int guest_vm_query(uint32_t a, uint32_t* allocBase, uint32_t* base, uint32_t* size) {
    std::lock_guard<std::mutex> g(g_heapLock);
    std::map<uint32_t, uint32_t>::iterator r = vm_region_of(a);
    if (r == g_vmRegions.end()) {
        *allocBase = 0;
        *base = a & ~(kPage - 1);
        *size = kPage;
        return 0;
    }
    uint32_t p = a / kPage, end = (r->first + r->second) / kPage, q = p;
    uint8_t state = g_vmCommitted[p];
    while (q < end && g_vmCommitted[q] == state) ++q;
    uint32_t s = p;
    while (s > r->first / kPage && g_vmCommitted[s - 1] == state) --s;
    *allocBase = r->first;
    *base = s * kPage;
    *size = (q - s) * kPage;
    return state ? 2 : 1;
}

uint32_t guest_vm_committed_bytes() { return g_vmCommittedBytes; }

// ------------------------------------------------------------------------------------------------ images
namespace {
struct Image {
    std::string path;
    uint32_t base, size;
    uint32_t entry;
    uint32_t tlsStart, tlsEnd, tlsIndex, tlsZero;
    std::vector<std::pair<uint32_t, std::string> > imports;   // IAT slot -> "dll!name"
    std::map<std::string, uint32_t> exports;                   // name -> address
};
std::vector<Image> g_images;

uint32_t le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

// Repentance+ ships in Steam's DRM wrapper (SteamStub 3.1): the entry point is the stub's, in .bind, which checks
// that Steam runs and jumps to the program's own entry. Its header is the 0xF0 bytes before the stub's entry, each
// word XORed with the one before it (the first is the key); with the signature 0xC0DEC0DF, the program's entry is at
// +0x20 and the flags at +0x3C (4: the code is not encrypted, as v1.9.7.17's). The run starts at the program's entry.
void steamstub_entry(Image& im) {
    uint32_t h = im.entry - 0xF0;
    if (im.entry < im.base + 0x1000 || h < im.base) return;
    uint32_t words[0xF0 / 4], key = RD32(h);
    for (uint32_t i = 1; i < 0xF0 / 4; ++i) {
        uint32_t v = RD32(h + 4 * i);
        words[i] = v ^ key;
        key = v;
    }
    if (words[1] != 0xC0DEC0DFu) return;
    uint32_t oep = words[8], flags = words[15];
    if (!(flags & 4)) {
        recomp_log("%s: Steam DRM with an encrypted code section (flags %x): not supported", im.path.c_str(), flags);
        return;
    }
    recomp_log("%s: Steam DRM wrapper (flags %x): the program's entry %08x, not the stub's %08x", im.path.c_str(), flags,
               im.base + oep, im.entry);
    im.entry = im.base + oep;
}

bool load_image(const std::string& path, Image* out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> file((size_t)n);
    bool ok = fread(&file[0], 1, file.size(), f) == file.size();
    fclose(f);
    if (!ok || n < 0x200) return false;
    const uint8_t* d = &file[0];
    uint32_t pe = le32(d + 0x3c);
    const uint8_t* coff = d + pe + 4;
    uint16_t nsec = le16(coff + 2), optSize = le16(coff + 16);
    const uint8_t* opt = coff + 20;
    Image im;
    im.path = path;
    im.entry = le32(opt + 16);
    im.base = le32(opt + 28);
    im.size = le32(opt + 56);
    uint32_t headers = le32(opt + 60);
    if (im.base + im.size > g_mem_size) return false;
    memcpy(g_mem + im.base, d, headers);
    const uint8_t* sec = opt + optSize;
    for (int i = 0; i < nsec; ++i, sec += 40) {
        uint32_t vsize = le32(sec + 8), va = le32(sec + 12), rsize = le32(sec + 16), raw = le32(sec + 20);
        memset(g_mem + im.base + va, 0, vsize);
        memcpy(g_mem + im.base + va, d + raw, std::min(vsize ? vsize : rsize, rsize));
    }
    im.entry += im.base;
    steamstub_entry(im);
    const uint8_t* dirs = opt + 96;
    // imports
    uint32_t impRva = le32(dirs + 8);
    if (impRva) {
        for (uint32_t desc = im.base + impRva; RD32(desc + 12); desc += 20) {
            std::string dll = guest_str(im.base + RD32(desc + 12));
            for (size_t k = 0; k < dll.size(); ++k) dll[k] = (char)tolower((unsigned char)dll[k]);
            uint32_t names = RD32(desc) ? RD32(desc) : RD32(desc + 16);
            uint32_t iat = im.base + RD32(desc + 16);
            for (uint32_t i = 0;; ++i) {
                uint32_t e = RD32(im.base + names + 4 * i);
                if (!e) break;
                std::string name;
                if (e & 0x80000000u) {
                    char ord[16];
                    sprintf(ord, "#%u", e & 0xffff);
                    name = ord;
                } else {
                    name = guest_str(im.base + e + 2);
                }
                im.imports.push_back(std::make_pair(iat + 4 * i, dll + "!" + name));
            }
        }
    }
    // exports
    uint32_t expRva = le32(dirs + 0);
    if (expRva) {
        uint32_t e = im.base + expRva;
        uint32_t nNames = RD32(e + 24), funcs = im.base + RD32(e + 28), names = im.base + RD32(e + 32), ords = im.base + RD32(e + 36);
        for (uint32_t i = 0; i < nNames; ++i) {
            std::string n = guest_str(im.base + RD32(names + 4 * i));
            uint16_t ord = RD16(ords + 2 * i);
            im.exports[n] = im.base + RD32(funcs + 4 * ord);
        }
    }
    // static TLS
    uint32_t tlsRva = le32(dirs + 9 * 8);
    im.tlsStart = im.tlsEnd = im.tlsIndex = im.tlsZero = 0;
    if (tlsRva) {
        uint32_t t = im.base + tlsRva;
        im.tlsStart = RD32(t);
        im.tlsEnd = RD32(t + 4);
        im.tlsIndex = RD32(t + 8);
        im.tlsZero = RD32(t + 16);
    }
    *out = im;
    return true;
}
}

// ------------------------------------------------------------------------------------------------ dispatch
namespace {
struct Thunk {
    ShimFn fn;
    std::string name;
};
std::vector<Thunk> g_thunks;
std::mutex g_thunkLock;
std::unordered_map<std::string, ShimFn> g_shims;
std::unordered_map<uint32_t, uint32_t> g_slotThunk;          // IAT slot -> thunk index

void missing_import(X86* c) { recomp_fatal(c, "call to an import without a shim (see the thunk name above)"); }

uint32_t add_thunk(ShimFn fn, const std::string& name) {
    std::lock_guard<std::mutex> g(g_thunkLock);
    g_thunks.push_back(Thunk());
    g_thunks.back().fn = fn;
    g_thunks.back().name = name;
    return kThunkBase + 16 * (uint32_t)(g_thunks.size() - 1);
}
}

bool shim_module_known(const std::string& module) {
    std::string prefix = module + "!";
    for (std::unordered_map<std::string, ShimFn>::iterator it = g_shims.begin(); it != g_shims.end(); ++it)
        if (it->first.compare(0, prefix.size(), prefix) == 0) return true;
    return false;
}

ShimFn shim_lookup(const std::string& fullname) {
    std::unordered_map<std::string, ShimFn>::iterator it = g_shims.find(fullname);
    return it == g_shims.end() ? 0 : it->second;
}

void shim_register(const ShimDef* defs, int count) {
    for (int i = 0; i < count; ++i) g_shims[defs[i].name] = defs[i].fn;
}

uint32_t thunk_for(ShimFn fn, const char* name) { return add_thunk(fn, name); }

// Per guest thread, beside its CPU state (make_cpu): GCC for the console has no native TLS, and each thread_local
// access there is a call to __emutls_get_address; the dispatcher below touched five per import call.
struct HostCpu {
    X86 cpu;                                // first: an X86* is its HostCpu*
    GuestThread thread;
};
GuestThread* guest_thread(X86* c) { return &((HostCpu*)c)->thread; }
static X86* thread_cpu();
const char* current_thunk_name() {
    X86* c = thread_cpu();
    return c ? guest_thread(c)->thunkName : "";
}

// what each guest thread is in, for the console's watchdog (recomp_sample_threads): its CPU and the shim it is in
static const int kSampledThreads = 8;
static X86* volatile g_sampleCpu[kSampledThreads];
static const char* volatile g_sampleThunk[kSampledThreads];
static const char* g_sampleName[kSampledThreads];
// Import-call diagnostics, read once (call_thunk is hot: a function-local static's guard is a check each call).
// ISAAC360_ESP_TRACE=1: the main thread's last kEspRing import calls, dumped at a FATAL or at the call numbered
// ISAAC360_ESP_TRACE_AT, each with esp, ebp and its return address, to line two runs up where their stacks part.
// ISAAC360_STACK_WATCH=<hex address>: a change of the 4 bytes there, seen before and after each import call, logged
// with the import, the bytes around it and the stack. Both found the miscompiled return of x86.h's x86_zext32.
struct EspTraceRow {
    const char* name;
    uint32_t esp, ebp, ret;
};
enum { kEspRing = 4096 };
static EspTraceRow* g_espRing = 0;
static uint32_t g_espCount = 0, g_espTraceAt = 0, g_stackWatch = 0, g_stackWatched = 0;
static bool g_callDiagnostics = false;
static void call_diagnostics_init() {
    if (getenv("ISAAC360_ESP_TRACE") && atoi(getenv("ISAAC360_ESP_TRACE"))) g_espRing = new EspTraceRow[kEspRing]();
    if (getenv("ISAAC360_ESP_TRACE_AT")) g_espTraceAt = (uint32_t)strtoul(getenv("ISAAC360_ESP_TRACE_AT"), 0, 10);
    if (getenv("ISAAC360_STACK_WATCH")) g_stackWatch = (uint32_t)strtoul(getenv("ISAAC360_STACK_WATCH"), 0, 16);
    g_callDiagnostics = g_espRing || g_stackWatch;
}
void esp_trace_dump() {
    if (!g_espRing || !g_espCount) return;
    uint32_t first = g_espCount > kEspRing ? g_espCount - kEspRing : 0;
    for (uint32_t i = first; i < g_espCount; ++i) {
        const EspTraceRow& r = g_espRing[i % kEspRing];
        recomp_log("esp trace %u: %s esp %08x ebp %08x return %08x", i + 1, r.name, r.esp, r.ebp, r.ret);
    }
}
static void call_diagnostics_before(X86* c, const Thunk& t, const GuestThread* th) {
    if (g_espRing && th->sampleSlot <= 0) {
        EspTraceRow& r = g_espRing[g_espCount % kEspRing];
        r.name = t.name.c_str();
        r.esp = c->r[4];
        r.ebp = c->r[5];
        r.ret = RD32(c->r[4]);
        if (++g_espCount == g_espTraceAt) esp_trace_dump();
    }
    if (g_stackWatch && RD32(g_stackWatch) != g_stackWatched) {
        recomp_log("stack watch: %08x is %08x before %s (changed by translated code since the last import call; call %u, "
                   "esp %08x, return %08x)", g_stackWatch, RD32(g_stackWatch), t.name.c_str(), g_espCount, c->r[4],
                   RD32(c->r[4]));
        g_stackWatched = RD32(g_stackWatch);
    }
}
static void call_diagnostics_after(X86* c, const Thunk& t) {
    if (!g_stackWatch || RD32(g_stackWatch) == g_stackWatched) return;
    std::string bytes;
    for (uint32_t a = g_stackWatch - 48; a < g_stackWatch + 16; ++a) {
        uint8_t v = RD8(a);
        bytes += v >= 32 && v < 127 ? (char)v : '.';
    }
    recomp_log("stack watch: %08x is %08x after %s (return %08x); 48 bytes before it and 16 after: %s", g_stackWatch,
               RD32(g_stackWatch), t.name.c_str(), RD32(c->r[4]), bytes.c_str());
    recomp_log("stack watch: esp %08x ebp %08x, arguments %08x %08x %08x %08x %08x %08x", c->r[4], c->r[5],
               RD32(c->r[4] + 4), RD32(c->r[4] + 8), RD32(c->r[4] + 12), RD32(c->r[4] + 16), RD32(c->r[4] + 20),
               RD32(c->r[4] + 24));
    guest_backtrace(c);
    g_stackWatched = RD32(g_stackWatch);
}
// native Lua's error exits (shims_lua.cpp): the import the thread was in when the protected call began
void guest_set_thunk_name(X86* c, const char* name) {
    GuestThread* th = guest_thread(c);
    th->thunkName = name;
    if (th->sampleSlot >= 0) g_sampleThunk[th->sampleSlot] = name;
}

static void call_thunk(X86* c, uint32_t target) {
    uint32_t i = (target - kThunkBase) / 16;
    if (i >= g_thunks.size()) recomp_fatal(c, "call to a bad thunk %08x", target);
    Thunk& t = g_thunks[i];
    if (t.fn == missing_import) recomp_fatal(c, "import %s has no shim", t.name.c_str());
    GuestThread* th = guest_thread(c);
    const char* outer = th->thunkName;
    th->thunkName = t.name.c_str();
    if (th->sampleSlot >= 0) g_sampleThunk[th->sampleSlot] = th->thunkName;
    if (g_callDiagnostics) call_diagnostics_before(c, t, th);
    t.fn(c);
    if (g_callDiagnostics) call_diagnostics_after(c, t);
    th->thunkName = outer;
    if (th->sampleSlot >= 0) g_sampleThunk[th->sampleSlot] = outer;
}

static void sample_register(X86* c, const char* name) {
    static std::atomic<int> next(0);
    int slot = next++;
    if (slot >= kSampledThreads) return;
    g_sampleName[slot] = name;
    g_sampleThunk[slot] = "";
    g_sampleCpu[slot] = c;
    guest_thread(c)->sampleSlot = slot;
    if (slot == 0) guest_lock_set_main(guest_thread(c)->id);   // its critical sections start biased to it
}

bool recomp_is_main_cpu(X86* c) { return g_sampleCpu[0] == c; }

static bool guest_code(uint32_t v) {
    return (v >= kGuestImageBase + 0x1000 && v < kGuestImageBase + 0x743000) || (v >= 0x00D61000 && v < 0x00E36000);
}

// A return address on a guest stack is a word in game code that is no function's entry: a call returns past its
// call instruction. An entry there is a pointer the code pushed, mostly the handler an exception frame registers in
// the prologue of every function that has one: the profile took those for return addresses, and the handler most
// such frames share stood for ~11% of the console's game-code samples ("at 00af0cf0", boot 67) instead of the
// functions running.
static const X86FuncEntry* find_function(uint32_t target);
static bool return_address(uint32_t v) { return guest_code(v) && !find_function(v); }

// one line a guest thread: the shim it is in and the return addresses on its stack, innermost first. Read while
// the threads run: a sample, not a consistent snapshot (esp is the value at the thread's last call).
void recomp_sample_threads(void (*line)(const char*)) {
    for (int i = 0; i < kSampledThreads; ++i) {
        X86* c = g_sampleCpu[i];
        if (!c) continue;
        char buf[512];
        int n = snprintf(buf, sizeof(buf), "  %s: in %s; stack", g_sampleName[i], g_sampleThunk[i][0] ? g_sampleThunk[i] : "game code");
        uint32_t sp = c->r[4], end = stack_scan_end(c, sp, 0x2000);
        int shown = 0;
        for (uint32_t a = sp; scan_fits(a, 4, end) && shown < 12 && n < (int)sizeof(buf) - 12; a += 4) {
            if (guest_page_given(a)) break;
            uint32_t v = RD32(a);
            if (return_address(v)) {
                n += snprintf(buf + n, sizeof(buf) - n, " %08x", v);
                ++shown;
            }
        }
        line(buf);
    }
}

// ISAAC360_PROFILE=1: a host thread samples every guest thread each millisecond, as the watchdog does: the shim it is
// in and the guest code that called it, or in game code the innermost return address on its stack (the call site
// of the function running, as of its last call). recomp_profile_dump logs each thread's most frequent and starts
// again; tools/recomp/profile_report.py names the functions behind the addresses.
struct ProfileKey {
    int slot;
    const char* thunk;      // 0 in game code
    uint32_t at;            // the innermost guest return address (0: none found)
    bool operator<(const ProfileKey& o) const {
        if (slot != o.slot) return slot < o.slot;
        if (thunk != o.thunk) return thunk < o.thunk;
        return at < o.at;
    }
};
// ISAAC360_PROFILE=slow keeps only the samples of frames that turn out slow (recomp_profile_frame: the slow frame
// lines' test), to see what a door's or a load's frame does; the main thread's samples also count each call on its
// frame chain once (frame_returns; "incl" lines: a function's share with all it calls).
static std::mutex g_profileLock;
static std::map<ProfileKey, uint32_t> g_profileCounts, g_frameCounts;
static std::map<uint32_t, uint32_t> g_profileIncl, g_frameIncl;
static uint32_t g_profileSamples[kSampledThreads], g_frameSamples[kSampledThreads];
static bool g_profileSlow = false;
// ISAAC360_PROFILE=room samples everything as =1 but logs each room's samples when the game leaves it (shims_gl.cpp's
// room lines), with the main thread's inclusive shares, instead of each 600 frames
static bool g_profileRoom = false;

// Where a host scan of a guest thread's stack from sp stops: the stack's top (its TIB's stack base) or sp + range,
// whichever comes first. The stacks are guest heap blocks, and past a stack's top lies other heap memory, which may be
// pages given back to the console: a read there faults, and on the console that froze it with nothing logged (boot 37:
// the watchdog's 8 KB scan of a shallow thread stack, once an exit to the menu's load passed 5 s). The scans also stop
// at any page given back. An sp outside the thread's stack (its TIB's limit and base) scans nothing: the registers are
// read while the thread runs, and console boot 48 faulted in the profiler's frame walk on ebp 0xFFFFFFFF (the game
// uses ebp as a plain register; "ebp + 8 > end" wrapped and passed), a read one byte before guest memory.
static uint32_t stack_scan_end(X86* c, uint32_t sp, uint32_t range) {
    if (!c->fs_base || c->fs_base >= g_mem_size || g_mem_size - c->fs_base < 12) return sp;
    const uint32_t top = RD32(c->fs_base + 4), limit = RD32(c->fs_base + 8);
    if (sp < limit || sp >= top || top > g_mem_size) return sp;
    return top - sp > range ? sp + range : top;
}

// [a, a + n) lies below end, without wrapping
static inline bool scan_fits(uint32_t a, uint32_t n, uint32_t end) { return a < end && end - a >= n; }

int recomp_guest_returns(X86* c, uint32_t* out, int n) {
    int found = 0;
    uint32_t sp = c->r[4], end = stack_scan_end(c, sp, 0x800);
    for (uint32_t a = sp; scan_fits(a, 4, end) && found < n; a += 4) {
        if (guest_page_given(a)) break;
        uint32_t v = RD32(a);
        if (return_address(v)) out[found++] = v;
    }
    return found;
}

static uint32_t innermost_return(X86* c) {
    uint32_t sp = c->r[4], end = stack_scan_end(c, sp, 0x400);
    for (uint32_t a = sp; scan_fits(a, 4, end); a += 4) {
        if (guest_page_given(a)) break;
        uint32_t v = RD32(a);
        if (return_address(v)) return v;
    }
    return 0;
}

// the main thread's calls for the inclusive shares: the innermost return address, then the ebp chain (each frame's
// saved ebp and return address, as the game's functions with frames push them). A stack scan also finds return
// addresses calls left behind, and gave the inclusive lines functions that had long returned.
static int frame_returns(X86* c, uint32_t* out, int n) {
    int found = 0;
    uint32_t first = innermost_return(c);
    if (first) out[found++] = first;
    uint32_t esp = c->r[4], ebp = c->r[5], end = stack_scan_end(c, esp, 1u << 20);
    for (int depth = 0; found < n && depth < 64; ++depth) {
        if (ebp < esp || (ebp & 3) || !scan_fits(ebp, 8, end) || guest_page_given(ebp)) break;
        uint32_t ret = RD32(ebp + 4), next = RD32(ebp);
        if (guest_code(ret) && ret != first) out[found++] = ret;
        if (next <= ebp) break;
        ebp = next;
    }
    return found;
}

static void profile_thread(void*) {
    if (g_cfg.threadStarted) g_cfg.threadStarted("profiler");
    std::map<ProfileKey, uint32_t>& counts = g_profileSlow ? g_frameCounts : g_profileCounts;
    std::map<uint32_t, uint32_t>& incl = g_profileSlow ? g_frameIncl : g_profileIncl;
    uint32_t* samples = g_profileSlow ? g_frameSamples : g_profileSamples;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::lock_guard<std::mutex> lock(g_profileLock);
        for (int i = 0; i < kSampledThreads; ++i) {
            X86* c = g_sampleCpu[i];
            if (!c) continue;
            const char* thunk = g_sampleThunk[i];
            ProfileKey k = {i, thunk && thunk[0] ? thunk : 0, innermost_return(c)};
            ++counts[k];
            ++samples[i];
            if (i == 0) {
                uint32_t rets[48];
                int n = frame_returns(c, rets, 48);
                std::sort(rets, rets + n);
                for (int j = 0; j < n; ++j)
                    if (!j || rets[j] != rets[j - 1]) ++incl[rets[j]];
            }
        }
    }
}

static bool g_countSlow;
static bool g_countMark = false;                   // ISAAC360_COUNT_CALLS=mark (recomp_count_mark)
static bool g_countIncl = false;                   // ISAAC360_COUNT_INCL=1: inclusive counts (count_incl)
static const char* g_countFile = 0;                 // ISAAC360_COUNT_FILE: the run's counts (count_file_write)
static bool g_countOn = false;
void recomp_profile_start() {
#if defined(_WIN32)
    const char* counting = getenv("ISAAC360_COUNT_CALLS");
    x86_counting = counting && (atoi(counting) != 0 || !strcmp(counting, "slow") || !strcmp(counting, "mark"));
    g_countMark = counting && !strcmp(counting, "mark");
    g_countSlow = counting && (!strcmp(counting, "slow") || g_countMark);
    g_countIncl = getenv("ISAAC360_COUNT_INCL") && atoi(getenv("ISAAC360_COUNT_INCL")) != 0;
    g_countFile = x86_counting && getenv("ISAAC360_COUNT_FILE") && *getenv("ISAAC360_COUNT_FILE") ? getenv("ISAAC360_COUNT_FILE") : 0;
#endif
    const char* mode = getenv("ISAAC360_PROFILE");
    if (!mode) return;
    g_profileSlow = !strcmp(mode, "slow");
    g_profileRoom = !strcmp(mode, "room");
    host_thread_start(profile_thread, 0, 256u << 10);
}

bool recomp_profile_by_room() { return g_profileRoom; }

void recomp_profile_clear() {
    std::lock_guard<std::mutex> lock(g_profileLock);
    g_profileCounts.clear();
    g_profileIncl.clear();
    memset(g_profileSamples, 0, sizeof(g_profileSamples));
}

void recomp_profile_frame(bool slow) {
    if (!g_profileSlow) return;
    std::lock_guard<std::mutex> lock(g_profileLock);
    if (slow) {
        for (std::map<ProfileKey, uint32_t>::iterator it = g_frameCounts.begin(); it != g_frameCounts.end(); ++it)
            g_profileCounts[it->first] += it->second;
        for (std::map<uint32_t, uint32_t>::iterator it = g_frameIncl.begin(); it != g_frameIncl.end(); ++it)
            g_profileIncl[it->first] += it->second;
        for (int i = 0; i < kSampledThreads; ++i) g_profileSamples[i] += g_frameSamples[i];
    }
    g_frameCounts.clear();
    g_frameIncl.clear();
    memset(g_frameSamples, 0, sizeof(g_frameSamples));
}

void recomp_profile_dump(void (*line)(const char*)) {
    std::map<ProfileKey, uint32_t> counts;
    std::map<uint32_t, uint32_t> incl;
    uint32_t totals[kSampledThreads];
    {
        std::lock_guard<std::mutex> lock(g_profileLock);
        counts.swap(g_profileCounts);
        incl.swap(g_profileIncl);
        memcpy(totals, g_profileSamples, sizeof(totals));
        memset(g_profileSamples, 0, sizeof(g_profileSamples));
    }
    char buf[256];
    for (int t = 0; t < kSampledThreads; ++t) {
        if (!totals[t]) continue;
        std::vector<std::pair<uint32_t, ProfileKey> > top;
        uint32_t inGame = 0;
        for (std::map<ProfileKey, uint32_t>::iterator it = counts.begin(); it != counts.end(); ++it)
            if (it->first.slot == t) {
                top.push_back(std::make_pair(it->second, it->first));
                if (!it->first.thunk) inGame += it->second;
            }
        std::sort(top.begin(), top.end(), [](const std::pair<uint32_t, ProfileKey>& a, const std::pair<uint32_t, ProfileKey>& b) {
            return a.first > b.first;
        });
        snprintf(buf, sizeof(buf), "profile %s: %u samples, %.1f%% in game code", g_sampleName[t], totals[t],
                 100.0 * inGame / totals[t]);
        line(buf);
        for (size_t i = 0; i < top.size() && i < (t == 0 ? 30u : 10u); ++i) {
            const ProfileKey& k = top[i].second;
            double share = 100.0 * top[i].first / totals[t];
            if (k.thunk)
                snprintf(buf, sizeof(buf), "profile %s: %5.1f%% in %s from %08x", g_sampleName[t], share, k.thunk, k.at);
            else
                snprintf(buf, sizeof(buf), "profile %s: %5.1f%% at %08x", g_sampleName[t], share, k.at);
            line(buf);
        }
        if (t != 0 || !(g_profileSlow || g_profileRoom)) continue;
        std::vector<std::pair<uint32_t, uint32_t> > byIncl;
        for (std::map<uint32_t, uint32_t>::iterator it = incl.begin(); it != incl.end(); ++it)
            byIncl.push_back(std::make_pair(it->second, it->first));
        std::sort(byIncl.rbegin(), byIncl.rend());
        for (size_t i = 0; i < byIncl.size() && i < 60; ++i) {
            snprintf(buf, sizeof(buf), "profile %s: incl %5.1f%% at %08x", g_sampleName[t], 100.0 * byIncl[i].first / totals[t],
                     byIncl[i].second);
            line(buf);
        }
    }
}

// the function at a guest address: a binary search of the three images' tables (~25,000 functions)
static const X86FuncEntry* find_function(uint32_t target) {
    for (int t = 0; t < 3; ++t) {
        const X86FuncEntry* table = t == 0 ? x86_functions : t == 1 ? x86_functions_lua : x86_functions_msvcp;
        uint32_t count = t == 0 ? x86_function_count : t == 1 ? x86_function_count_lua : x86_function_count_msvcp;
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (table[mid].addr < target) lo = mid + 1;
            else hi = mid;
        }
        if (lo < count && table[lo].addr == target) return &table[lo];
    }
    return 0;
}

// Indirect calls (virtual functions, function pointers) find their target in a direct-mapped cache first. An entry
// is one pointer into the tables, so threads read and write it whole.
static const uint32_t kCallCacheSize = 8192;
static std::atomic<const X86FuncEntry*> g_callCache[kCallCacheSize];

static inline uint32_t call_cache_slot(uint32_t target) { return ((target >> 2) ^ (target >> 15)) & (kCallCacheSize - 1); }

// ISAAC360_COUNT_CALLS=1 (PC): every translated function's entries on the main thread, and the indirect calls
// (x86_call) and imports among them, each 600 frames as "calls" lines (recomp_count_dump): what a heavy frame
// spends its calls on, since the console pays ~50 ns a call (ISAAC360_BENCH)
#if defined(_WIN32)
extern "C" int x86_counting = 0;
#endif
struct CallCount {
    uint32_t fn;
    uint32_t n;
};
static const uint32_t kCountSlots = 1u << 16;
static CallCount g_callCounts[kCountSlots];
static uint64_t g_countedCalls = 0, g_countedIndirect = 0, g_countedImports = 0;
// ISAAC360_COUNT_CALLS=slow: each frame's calls kept apart and added to the totals only when the frame's work (its
// game part less the game's sleeps) passes ISAAC360_COUNT_SLOW_MS (6): what a door's or a load's frame runs, summed
// over the run (recomp_count_frame)
static CallCount g_frameCalls[kCountSlots];
static std::vector<uint32_t> g_frameUsed;
static uint64_t g_frameCalled = 0;
static uint32_t g_slowCounted = 0;

static void count_into(CallCount* table, uint32_t fn, uint32_t add, std::vector<uint32_t>* used) {
    uint32_t i = (fn * 2654435761u) >> 16;
    for (uint32_t n = 0; n < kCountSlots; ++n, i = (i + 1) & (kCountSlots - 1)) {
        if (table[i].fn == fn) {
            table[i].n += add;
            return;
        }
        if (!table[i].fn) {
            table[i].fn = fn;
            table[i].n = add;
            if (used) used->push_back(i);
            return;
        }
    }
}

// ISAAC360_COUNT_CALLS=mark: the slow mode between a Lua script's marks, "count: on" and "count: off"
// (recomp_count_mark), each window's totals logged at its end: one door's calls, apart from the start-up loads

// ISAAC360_COUNT_INCL=1 (with =mark): each function's calls with all it calls ("incl" lines), from a shadow stack of
// the entries' guest esp: an entry pops the frames at or below its esp (they returned) and counts once for each
// function on the stack. What a game system costs in all, as the console's time follows the translated calls.
static CallCount g_inclCalls[kCountSlots];
struct ShadowFrame {
    uint32_t fn, esp;
};
static ShadowFrame g_shadow[1024];
static int g_shadowDepth = 0;

static void count_incl(X86* c, uint32_t fn) {
    const uint32_t esp = c->r[4];
    while (g_shadowDepth && g_shadow[g_shadowDepth - 1].esp <= esp) --g_shadowDepth;
    if (g_shadowDepth < 1024) {
        g_shadow[g_shadowDepth].fn = fn;
        g_shadow[g_shadowDepth].esp = esp;
        ++g_shadowDepth;
    }
    for (int i = 0; i < g_shadowDepth; ++i) {
        bool again = false;                         // a recursive function counts once a call
        for (int j = 0; j < i && !again; ++j) again = g_shadow[j].fn == g_shadow[i].fn;
        if (!again) count_into(g_inclCalls, g_shadow[i].fn, 1, 0);
    }
}

// ISAAC360_COUNT_FILE=<path> (with ISAAC360_COUNT_CALLS): every function the main thread entered in the whole run, with
// its entries in all and inside the marked windows, rewritten at each window's end and each 600-frame dump. From
// these tools/perf/hot_order.py makes tools/recomp/hot_funcs.txt: the console's hot code, linked together (the
// console build's link order) and the only callers translate.py inlines into.
static CallCount g_runCalls[kCountSlots], g_runMarked[kCountSlots];

static void count_file_write() {
#if defined(_WIN32)
    if (!g_countFile) return;
    std::map<uint32_t, std::pair<uint32_t, uint32_t> > all;
    for (uint32_t i = 0; i < kCountSlots; ++i)
        if (g_runCalls[i].fn) all[g_runCalls[i].fn].first = g_runCalls[i].n;
    for (uint32_t i = 0; i < kCountSlots; ++i)
        if (g_runMarked[i].fn) all[g_runMarked[i].fn].second = g_runMarked[i].n;
    FILE* f = fopen(g_countFile, "w");
    if (!f) return;
    fprintf(f, "# function, entries in the run, entries in the marked windows (ISAAC360_COUNT_FILE)\n");
    for (std::map<uint32_t, std::pair<uint32_t, uint32_t> >::const_iterator it = all.begin(); it != all.end(); ++it)
        fprintf(f, "%x %u %u\n", it->first, it->second.first, it->second.second);
    fclose(f);
#endif
}

extern "C" void x86_count_enter(X86* c, uint32_t fn) {
    if (!recomp_is_main_cpu(c)) return;
    if (g_countFile) {
        count_into(g_runCalls, fn, 1, 0);
        if (g_countOn) count_into(g_runMarked, fn, 1, 0);
    }
    if (g_countMark && !g_countOn) return;
    if (g_countIncl) count_incl(c, fn);
    if (g_countSlow) {
        ++g_frameCalled;
        count_into(g_frameCalls, fn, 1, &g_frameUsed);
        return;
    }
    ++g_countedCalls;
    count_into(g_callCounts, fn, 1, 0);
}

bool recomp_count_window() { return g_countOn; }

void recomp_count_mark(bool on, void (*line)(const char*)) {
    if (!g_countMark || on == g_countOn) return;
    g_countOn = on;
    if (on) return;
    count_file_write();
    recomp_count_dump(1, line);
    memset(g_callCounts, 0, sizeof(g_callCounts));
    if (g_countIncl) {
        std::vector<std::pair<uint32_t, uint32_t> > top;
        for (uint32_t i = 0; i < kCountSlots; ++i)
            if (g_inclCalls[i].fn) top.push_back(std::make_pair(g_inclCalls[i].n, g_inclCalls[i].fn));
        std::sort(top.rbegin(), top.rend());
        char buf[160];
        for (size_t i = 0; i < top.size() && i < 150; ++i) {
            snprintf(buf, sizeof(buf), "calls: incl %10u F_%x", top[i].first, top[i].second);
            line(buf);
        }
        memset(g_inclCalls, 0, sizeof(g_inclCalls));
        g_shadowDepth = 0;
    }
    g_countedCalls = g_countedIndirect = g_countedImports = 0;
    g_slowCounted = 0;
}

void recomp_count_frame(double workMs) {
    if (!g_countSlow) return;
    static const double slowMs = getenv("ISAAC360_COUNT_SLOW_MS") ? atof(getenv("ISAAC360_COUNT_SLOW_MS")) : 6.0;
    bool keep = workMs > slowMs;
    for (size_t k = 0; k < g_frameUsed.size(); ++k) {
        CallCount& e = g_frameCalls[g_frameUsed[k]];
        if (keep) count_into(g_callCounts, e.fn, e.n, 0);
        e.fn = e.n = 0;
    }
    g_frameUsed.clear();
    if (keep) {
        g_countedCalls += g_frameCalled;
        ++g_slowCounted;
    }
    g_frameCalled = 0;
}

void recomp_count_dump(uint32_t frames, void (*line)(const char*)) {
#if defined(_WIN32)
    if (!x86_counting || !frames) return;
    if (!g_countMark) count_file_write();
    if (g_countSlow) {                              // the run's slow frames so far, averaged over them
        if (!g_slowCounted) return;
        if (g_countMark) {                          // a window's totals
            char head[96];
            snprintf(head, sizeof(head), "calls: a marked window's %u slow frames, totals:", g_slowCounted);
            line(head);
        } else {
            frames = g_slowCounted;
        }
    }
    std::vector<std::pair<uint32_t, uint32_t> > top;
    for (uint32_t i = 0; i < kCountSlots; ++i)
        if (g_callCounts[i].fn) top.push_back(std::make_pair(g_callCounts[i].n, g_callCounts[i].fn));
    std::sort(top.rbegin(), top.rend());
    char buf[200];
    snprintf(buf, sizeof(buf), "calls: %.0f a frame on the main thread (%.0f indirect, %.0f into imports), %u functions%s",
             (double)g_countedCalls / frames, (double)g_countedIndirect / frames, (double)g_countedImports / frames,
             (unsigned)top.size(), g_countSlow ? " (slow frames only)" : "");
    line(buf);
    for (size_t i = 0; i < top.size() && i < 400; ++i) {
        snprintf(buf, sizeof(buf), "calls: %8.1f a frame F_%x", (double)top[i].first / frames, top[i].second);
        line(buf);
    }
    if (g_countSlow) return;                        // the totals go on: the last block is the run's
    memset(g_callCounts, 0, sizeof(g_callCounts));
    g_countedCalls = g_countedIndirect = g_countedImports = 0;
#else
    (void)frames;
    (void)line;
#endif
}

extern "C" void x86_count_icall(X86* c) {
    if (recomp_is_main_cpu(c)) ++g_countedIndirect;
}

// an indirect call site's cache missed (x86.h X86_ICALL): the shared lookup, then the site remembers the entry
extern "C" void x86_call_site(X86* c, uint32_t target, const X86FuncEntry** site) {
    if (target >= kThunkBase && target < kThunkLimit) {
        x86_call(c, target);                          // a shim (a GL entry point through its pointer)
        return;
    }
    std::atomic<const X86FuncEntry*>& slot = g_callCache[call_cache_slot(target)];
    const X86FuncEntry* e = slot.load(std::memory_order_relaxed);
    if (!e || e->addr != target) {
        e = find_function(target);
        if (!e) recomp_fatal(c, "call to %08x, which is not a known function", target);
        slot.store(e, std::memory_order_relaxed);
    }
    *site = e;
#if defined(_WIN32)
    if (x86_counting) x86_count_icall(c);
#endif
    e->fn(c);
}

void x86_call(X86* c, uint32_t target) {
#if defined(_WIN32)
    if (x86_counting && recomp_is_main_cpu(c)) {
        ++g_countedIndirect;
        if (target >= kThunkBase && target < kThunkLimit) ++g_countedImports;
    }
#endif
    if (target >= kThunkBase && target < kThunkLimit) {
        call_thunk(c, target);
        return;
    }
    std::atomic<const X86FuncEntry*>& slot = g_callCache[call_cache_slot(target)];
    const X86FuncEntry* e = slot.load(std::memory_order_relaxed);
    if (!e || e->addr != target) {
        e = find_function(target);
        if (!e) recomp_fatal(c, "call to %08x, which is not a known function", target);
        slot.store(e, std::memory_order_relaxed);
    }
    e->fn(c);
}

// ISAAC360_BENCH=1: what the translated code's own forms cost on this host, timed before the game starts (the
// console's in-order core stalls when a load reads what a store just wrote; the PC forwards it). Each case runs
// the form as translate.py writes it.
#if defined(_MSC_VER)
#define BENCH_NOINLINE __declspec(noinline)
#else
#define BENCH_NOINLINE __attribute__((noinline))
#endif
#define BENCH_REGS() uint32_t eax=c->r[0],ecx=c->r[1],edx=c->r[2],ebx=c->r[3],esp=c->r[4],ebp=c->r[5],esi=c->r[6],edi=c->r[7];\
    uint8_t cf=c->cf,pf=c->pf,af=c->af,zf=c->zf,sf=c->sf,of=c->of;(void)cf;(void)pf;(void)af;(void)zf;(void)sf;(void)of
#define BENCH_SPILL() (c->r[0]=eax,c->r[1]=ecx,c->r[2]=edx,c->r[3]=ebx,c->r[4]=esp,c->r[5]=ebp,c->r[6]=esi,c->r[7]=edi,\
    c->cf=cf,c->pf=pf,c->af=af,c->zf=zf,c->sf=sf,c->of=of)
#define BENCH_FILL() (eax=c->r[0],ecx=c->r[1],edx=c->r[2],ebx=c->r[3],esp=c->r[4],ebp=c->r[5],esi=c->r[6],edi=c->r[7],\
    cf=c->cf,pf=c->pf,af=c->af,zf=c->zf,sf=c->sf,of=c->of)

// a callee as translated now: every register in, every register out
static BENCH_NOINLINE void bench_callee_full(X86* c) {
    BENCH_REGS();
    eax = RD32(esp + 4) + ecx;
    esp += 4;
    BENCH_SPILL();
}
// the same callee taking only what it reads and giving back only what it writes
static BENCH_NOINLINE void bench_callee_lean(X86* c) {
    uint32_t esp = c->r[4], ecx = c->r[1];
    uint32_t eax = RD32(esp + 4) + ecx;
    esp += 4;
    c->r[4] = esp;
    c->r[0] = eax;
}
static BENCH_NOINLINE void bench_nothing(X86* c) { (void)c; }
// the same callee as translate.py's direct calls now make it (FAST): ecx and esp in, eax and esp back as one value,
// every register still written to the CPU state at its exit
static BENCH_NOINLINE uint64_t bench_callee_fast(X86* c, uint32_t ecx, uint32_t esp) {
    uint32_t eax = RD32(esp + 4) + ecx;
    esp += 4;
    c->r[0] = eax;
    c->r[1] = ecx;
    c->r[4] = esp;
    return ((uint64_t)esp << 32) | eax;
}

typedef std::chrono::steady_clock BenchClock;
static double bench_ns(BenchClock::time_point t0, uint32_t n) {
    return std::chrono::duration<double, std::nano>(BenchClock::now() - t0).count() / n;
}

void shims_bench_locks(X86* c, uint32_t scratch);  // shims_kernel32.cpp

void recomp_bench(X86* c) {
    const uint32_t n = 1000000;
    uint32_t sink = 0;
    // the main thread's guest stack, below where the game will start (committed on the console, where the rest of
    // guest memory is only as the heap grows)
    const uint32_t top = c->r[4], base = top - 0x2000;
    c->r[4] = base + 0x1000;
    {   // a translated direct call: push the return address, spill, call, fill
        BENCH_REGS();
        BenchClock::time_point t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            esp -= 4; WR32(esp, 0x401000u + i); WR32(esp + 4, i);
            BENCH_SPILL(); bench_callee_full(c); BENCH_FILL();
            ecx += eax;
        }
        double full = bench_ns(t0, n);
        sink += ecx;
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            esp -= 4; WR32(esp, 0x401000u + i); WR32(esp + 4, i);
            c->r[4] = esp; c->r[1] = ecx; bench_callee_lean(c); esp = c->r[4]; eax = c->r[0];
            ecx += eax;
        }
        double lean = bench_ns(t0, n);
        sink += ecx;
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            esp -= 4; WR32(esp, 0x401000u + i); WR32(esp + 4, i);
            c->r[4] = esp; c->r[1] = ecx;
            uint64_t r = bench_callee_fast(c, ecx, esp);
            eax = (uint32_t)r; esp = (uint32_t)(r >> 32);
            ecx += eax;
        }
        double fast = bench_ns(t0, n);
        sink += ecx;
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) bench_nothing(c);
        double bare = bench_ns(t0, n);
        recomp_log("bench: a translated call %.1f ns, spilling only what it uses %.1f ns, with ecx and esp passed and "
                   "eax and esp returned %.1f ns, a bare host call %.1f ns", full, lean, fast, bare);
    }
    {   // the guest stack: a push read back at once, and a store and a load of different words
        uint32_t esp = base + 0x1000, v = 0;
        BenchClock::time_point t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) { esp -= 4; WR32(esp, i); v += RD32(esp); esp += 4; }
        double back = bench_ns(t0, n);
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) { esp -= 4; WR32(esp, i); v += RD32(esp + 64); esp += 4; }
        double apart = bench_ns(t0, n);
        sink += v;
        recomp_log("bench: a guest push read back at once %.1f ns, a store and an unrelated load %.1f ns", back, apart);
    }
    {   // finding a function: the tables' binary search, and the indirect-call cache
        std::vector<uint32_t> targets;
        for (uint32_t i = 0; i < x86_function_count; i += x86_function_count / 997 + 1) targets.push_back(x86_functions[i].addr);
        uint32_t m = n / 10;
        BenchClock::time_point t0 = BenchClock::now();
        for (uint32_t i = 0; i < m; ++i) sink += (uint32_t)(uintptr_t)find_function(targets[i % targets.size()]);
        double search = bench_ns(t0, m);
        for (size_t i = 0; i < targets.size(); ++i) g_callCache[call_cache_slot(targets[i])].store(find_function(targets[i]));
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < m; ++i) {
            uint32_t tg = targets[i % targets.size()];
            const X86FuncEntry* e = g_callCache[call_cache_slot(tg)].load(std::memory_order_relaxed);
            if (!e || e->addr != tg) e = find_function(tg);
            sink += (uint32_t)(uintptr_t)e;
        }
        double cached = bench_ns(t0, m);
        recomp_log("bench: finding an indirect call's function %.1f ns by search, %.1f ns through the cache (%u targets)",
                   search, cached, (unsigned)targets.size());
    }
    {   // the game's float loads: movss from memory into an XMM lane, then out again
        X86Xmm x;
        memset(&x, 0, sizeof(x));
        const uint32_t at = base + 0x1800;
        WR32(at, 0x3f800000u);
        BenchClock::time_point t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            X86Xmm* d_ = &x; d_->u[X32(0)] = RD32(at); d_->u[X32(1)] = d_->u[X32(2)] = d_->u[X32(3)] = 0;
            x.f[X32(0)] += 1.0f;
            WR32(at, x.u[X32(0)]);
        }
        double fl = bench_ns(t0, n);
        recomp_log("bench: a float loaded from guest memory, added to and stored back %.1f ns", fl);
        // translated forms, old and new, over different words (no guest store read back): movss xmm0,[a];
        // addss xmm0,[b]; movss [d],xmm0, and a copy (movss in, movss out), with the XMM register in the CPU state
        // (as translated before boot 21) and in a local (xmm_flow); and the x87 copy fld [a]; fstp [d] as the x87
        // stack in the CPU state and as translate.py's pairs make it (one integer copy)
        const uint32_t a = base + 0x1900, b = base + 0x1904, dd = base + 0x1908;
        WR32(a, 0x3f800000u);
        WR32(b, 0x3f000000u);
        X86Xmm* xs = &c->x[0];
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            X86Xmm* d_ = xs; d_->u[X32(0)] = RD32(a); d_->u[X32(1)] = d_->u[X32(2)] = d_->u[X32(3)] = 0;
            { X86Xmm s_; s_.u[X32(0)] = RD32(b); xs->f[X32(0)] = xs->f[X32(0)] + s_.f[X32(0)]; }
            WR32(dd, xs->u[X32(0)]);
        }
        double addOld = bench_ns(t0, n);
        X86Xmm x0;
        memset(&x0, 0, sizeof(x0));
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            X86Xmm* d_ = &x0; d_->u[X32(0)] = RD32(a); d_->u[X32(1)] = d_->u[X32(2)] = d_->u[X32(3)] = 0;
            { X86Xmm s_; s_.u[X32(0)] = RD32(b); x0.f[X32(0)] = x0.f[X32(0)] + s_.f[X32(0)]; }
            WR32(dd, x0.u[X32(0)]);
        }
        double addNew = bench_ns(t0, n);
        // the same as translate.py's scalar float registers make it (x86.h's XS: VMX on the console)
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            XS v = xs_ld(a);
            v = XS_ADD(v, xs_ld(b));
            xs_st(dd, v);
        }
        double addXs = bench_ns(t0, n);
        {   // and a chain: three loads, a multiply-add and a compare that picks the store
            const uint32_t e = base + 0x190c;
            WR32(e, 0x40000000u);
            t0 = BenchClock::now();
            for (uint32_t i = 0; i < n; ++i) {
                XS v = XS_ADD(XS_MUL(xs_ld(a), xs_ld(e)), xs_ld(b));
                if (xs_gt(v, XS_K(0x3f800000u))) v = XS_SUB(v, XS_K(0x3f800000u));
                xs_st(dd, v);
            }
        }
        double chainXs = bench_ns(t0, n);
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            X86Xmm x1, x2, x3;
            x1.u[X32(0)] = RD32(a); x2.u[X32(0)] = RD32(base + 0x190c); x3.u[X32(0)] = RD32(b);
            x1.f[X32(0)] = x1.f[X32(0)] * x2.f[X32(0)] + x3.f[X32(0)];
            if (x1.f[X32(0)] > 1.0f) x1.f[X32(0)] -= 1.0f;
            WR32(dd, x1.u[X32(0)]);
        }
        double chainOld = bench_ns(t0, n);
        recomp_log("bench: movss, addss, movss %.1f ns as a scalar float register (%s); a chain of three loads, a "
                   "multiply, an add, a compare and a store %.1f ns so, %.1f ns as X86Xmm locals", addXs,
#if defined(XS_VMX)
                   "VMX",
#else
                   "a float",
#endif
                   chainXs, chainOld);
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            X86Xmm* d_ = xs; d_->u[X32(0)] = RD32(a + (i & 4)); d_->u[X32(1)] = d_->u[X32(2)] = d_->u[X32(3)] = 0;
            WR32(dd, xs->u[X32(0)]);
        }
        double copyOld = bench_ns(t0, n);
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            X86Xmm* d_ = &x0; d_->u[X32(0)] = RD32(a + (i & 4)); d_->u[X32(1)] = d_->u[X32(2)] = d_->u[X32(3)] = 0;
            WR32(dd, x0.u[X32(0)]);
        }
        double copyNew = bench_ns(t0, n);
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            X87_PUSH(c, RDF(a + (i & 4)));
            WRF(dd, (float)ST(0));
            X87_POP(c);
        }
        double x87Old = bench_ns(t0, n);
        t0 = BenchClock::now();
        for (uint32_t i = 0; i < n; ++i) {
            uint64_t xf_ = RD32(a + (i & 4));
            WR32(dd, (uint32_t)xf_);
        }
        double x87New = bench_ns(t0, n);
        sink += x0.u[0] + RD32(dd);
        recomp_log("bench: movss, addss, movss %.1f ns with the XMM register in the CPU state, %.1f in a local; a float "
                   "copy %.1f and %.1f; an x87 float copy %.1f through its stack, %.1f as one integer copy", addOld,
                   addNew, copyOld, copyNew, x87Old, x87New);
    }
    shims_bench_locks(c, base + 0x100);
    memset(g_mem + base, 0, top - base);
    c->r[4] = top;
    recomp_log("bench: done (%u)", sink & 1);
}

void x86_import(X86* c, uint32_t slot) {
    // the slot holds the thunk address unless the game rewrote it
    x86_call(c, RD32(slot));
}

// guest atomics (translate.py wraps every lock-prefixed instruction): one spin lock, acquire/release ordered,
// so they are atomic with each other and order memory around them as x86's locked instructions do
// A spin that waits long sleeps 1 ms, so a holder of any priority runs: a pure spin can hold a higher-priority
// thread on a holder's hardware thread for ever (priority inversion; big_alloc.c's lock, console boot 57's freeze).
static std::atomic_flag g_guestLock = ATOMIC_FLAG_INIT;
void x86_lock(void) {
    unsigned spins = 0;
    while (g_guestLock.test_and_set(std::memory_order_seq_cst))
        if (++spins >= 1024) {
            spins = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
}
void x86_unlock(void) { g_guestLock.clear(std::memory_order_seq_cst); }
// the stall report: the guest atomics' lock held (test and clear would take it: a peek is enough here)
bool x86_lock_held(void) {
    if (g_guestLock.test_and_set(std::memory_order_acquire)) return true;
    g_guestLock.clear(std::memory_order_release);
    return false;
}

void x86_cpuid(X86* c) {
    // a Pentium 4-class CPU: SSE and SSE2 only, so library code never takes its SSSE3/SSE4/AVX paths
    uint32_t leaf = c->r[0];
    if (leaf == 0) {
        c->r[0] = 1;
        c->r[3] = 0x756e6547;    // "GenuineIntel"
        c->r[2] = 0x49656e69;
        c->r[1] = 0x6c65746e;
    } else if (leaf == 1) {
        c->r[0] = 0x00000f29;
        c->r[3] = 0;
        c->r[1] = 0;             // no SSE3/SSSE3/SSE4/AVX/OSXSAVE
        // no MMX either (bit 23): the translator has no MMX registers, and libtheora's accelerated decoder (0xAE31xx)
        // installs MMX routines (0xB0D540-0xB0E3C0, ~1,200 untranslated instructions) when the flag is set; its C ones
        // are translated (the videos decode on the host, hle_theora.cpp, so neither should run)
        c->r[2] = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 25) | (1u << 26);
    } else {
        c->r[0] = c->r[1] = c->r[2] = c->r[3] = 0;
    }
}

uint32_t x86_div_check(X86* c, uint32_t eip) { (void)c; return eip; }

void x86_trace_enter(X86* c, uint32_t fn) {
    uint32_t sp = c->r[4];
    recomp_log("> %08x(%08x, %08x, %08x, %08x) ecx=%08x from %08x", fn, RD32(sp + 4), RD32(sp + 8), RD32(sp + 12), RD32(sp + 16),
               c->r[1], RD32(sp));
}
void x86_trace_leave(X86* c, uint32_t fn, uint32_t eax) { (void)c; recomp_log("< %08x = %08x", fn, eax); }

// ------------------------------------------------------------------------------------------------ threads
static thread_local X86* t_cpu = 0;              // (rare uses: current_cpu, current_thunk_name)
static std::mutex g_threadLock;
static uint32_t g_nextTid = 0x100;

X86* current_cpu() { return t_cpu; }
static X86* thread_cpu() { return t_cpu; }

// a TIB, a stack and the static TLS blocks of every image, all in guest memory
static X86* make_cpu(uint32_t stackSize) {
    HostCpu* hc = (HostCpu*)calloc(1, sizeof(HostCpu));
    static std::atomic<uint32_t> ids(0);
    hc->thread.thunkName = "";
    hc->thread.sampleSlot = -1;
    hc->thread.id = ++ids;
    X86* c = &hc->cpu;
    c->fcw = 0x27f;
    c->mxcsr = 0x1f80;
    uint32_t stack = guest_malloc(stackSize);
    uint32_t tib = guest_calloc(1, 0x1000);
    uint32_t tlsArray = guest_calloc(1, 64 * 4);
    if (!stack || !tib || !tlsArray) recomp_fatal(0, "no guest memory for a thread");
    WR32(tib + 0x00, 0xffffffffu);           // SEH chain end
    WR32(tib + 0x04, stack + stackSize);     // stack base
    WR32(tib + 0x08, stack);                 // stack limit
    WR32(tib + 0x18, tib);                   // self
    WR32(tib + 0x2c, tlsArray);
    {
        std::lock_guard<std::mutex> g(g_threadLock);
        WR32(tib + 0x24, g_nextTid++);
    }
    WR32(tib + 0x20, 0x4);                   // process id
    for (size_t i = 0; i < g_images.size(); ++i) {
        const Image& im = g_images[i];
        if (!im.tlsIndex) continue;
        uint32_t index = RD32(im.tlsIndex);
        uint32_t len = im.tlsEnd - im.tlsStart;
        uint32_t block = guest_calloc(1, len + im.tlsZero + 16);
        memcpy(g_mem + block, g_mem + im.tlsStart, len);
        WR32(tlsArray + 4 * index, block);
    }
    c->fs_base = tib;
    c->r[4] = (stack + stackSize - 64) & ~15u;
    // ISAAC360_STACK_SHIFT=N (a diagnostic): each thread's stack starts N bytes lower (the stack's alignment)
    if (const char* shift = getenv("ISAAC360_STACK_SHIFT")) c->r[4] -= (uint32_t)atoi(shift) & ~3u;
    return c;
}

X86* cpu_new_thread() { return make_cpu(1u << 20); }

uint32_t guest_call(X86* c, uint32_t fn, int nargs, const uint32_t* args, bool stdcall) {
    uint32_t saved[8];
    memcpy(saved, c->r, sizeof(saved));
    uint32_t sp = c->r[4];
    for (int i = nargs - 1; i >= 0; --i) {
        sp -= 4;
        WR32(sp, args[i]);
    }
    sp -= 4;
    WR32(sp, 0xF00DF00Du);                  // host return marker: never dispatched, the C call returns
    c->r[4] = sp;
    GuestThread* th = guest_thread(c);
    ++th->hostCalls;
    x86_call(c, fn);
    --th->hostCalls;
    uint32_t ret = c->r[0];
    if (!stdcall) c->r[4] += 4 + 4 * nargs;
    if (c->r[4] != saved[4]) {
        // callee-saved registers and esp come back as they were (the callee popped its own arguments)
        c->r[4] = saved[4];
    }
    c->r[3] = saved[3];
    c->r[5] = saved[5];
    c->r[6] = saved[6];
    c->r[7] = saved[7];
    return ret;
}

// ------------------------------------------------------------------------------------------------ setjmp, longjmp
// A guest thread's records are a stack by guest esp, the outermost first (x86.h X86Jmp). A setjmp call drops the
// records of functions that have returned (deeper than it) and an earlier one from the same call or on the same
// buffer, as a jmp_buf holds the last setjmp's state. The guest's jmp_buf gets what MSVC's _setjmp3 puts first
// (ebp, ebx, edi, esi, esp, eip, the exception registration); only the host's longjmp reads it back.
static const int kJmpRecords = 64;

X86Jmp* x86_setjmp_at(X86* c, uint32_t buf, uint32_t esp, uint32_t site, uint32_t ebx, uint32_t ebp, uint32_t esi,
                      uint32_t edi) {
    GuestThread* th = guest_thread(c);
    if (!th->jmps) {
        th->jmps = (X86Jmp*)calloc(kJmpRecords, sizeof(X86Jmp));
        if (!th->jmps) recomp_fatal(c, "setjmp: no host memory for its records");
    }
    int n = th->jmpCount;
    while (n > 0 && (th->jmps[n - 1].esp < esp || (th->jmps[n - 1].esp == esp && th->jmps[n - 1].site == site))) --n;
    for (int i = n - 1; i >= 0; --i)
        if (th->jmps[i].buf == buf) {
            memmove(&th->jmps[i], &th->jmps[i + 1], (size_t)(n - 1 - i) * sizeof(X86Jmp));
            --n;
        }
    if (n >= kJmpRecords) recomp_fatal(c, "setjmp at %08x: more than %d live", site, kJmpRecords);
    X86Jmp* j = &th->jmps[n];
    th->jmpCount = n + 1;
    j->buf = buf;
    j->esp = esp;
    j->ebx = ebx;
    j->ebp = ebp;
    j->esi = esi;
    j->edi = edi;
    j->site = site;
    j->seh = RD32(c->fs_base);
    j->hostCalls = th->hostCalls;
    j->value = 0;
    j->thunkName = th->thunkName;
    const uint32_t fields[7] = {ebp, ebx, edi, esi, esp - 4, site, j->seh};
    for (int i = 0; i < 7; ++i) WR32(buf + 4 * i, fields[i]);
    return j;
}

// longjmp(buf, value) from a shim: back into the translated function whose setjmp filled buf, which restores the
// guest's callee-saved registers and esp from its record and returns value (1 for 0) from that setjmp
void recomp_longjmp(X86* c, uint32_t buf, uint32_t value) {
    GuestThread* th = guest_thread(c);
    const uint32_t from = RD32(c->r[4]);
    int i = th->jmpCount - 1;
    while (i >= 0 && th->jmps[i].buf != buf) --i;
    if (i < 0) recomp_fatal(c, "longjmp from %08x to a buffer no live setjmp filled (%08x)", from, buf);
    X86Jmp* j = &th->jmps[i];
    // a longjmp from deeper than the setjmp (its esp below the one setjmp recorded), or from the setjmp's own function
    // with fewer words pushed: still under that function's frame pointer (console boot 35: the image loader F_a8c960
    // longjmps to its own setjmp when an allocation fails, two arguments pushed against setjmp's five)
    bool live = c->r[4] < j->esp || (c->r[4] < j->ebp && j->ebp - c->r[4] < (1u << 20));
    if (!live) recomp_fatal(c, "longjmp from %08x into a function that returned (setjmp at %08x)", from, j->site);
    if (j->hostCalls != th->hostCalls)
        recomp_fatal(c, "longjmp from %08x to %08x past a host function (host call depth %u -> %u)", from, j->site,
                     th->hostCalls, j->hostCalls);
    th->jmpCount = i + 1;                          // the records of the functions it leaves go with them
    static std::atomic<int> logged(0);
    uint32_t seh = RD32(c->fs_base);
    if (logged < 32) {
        ++logged;
        recomp_log("longjmp from %08x to the setjmp at %08x (value %u)%s", from, j->site, value,
                   seh != j->seh ? "; past guest exception frames, whose unwinding does not run" : "");
    }
    WR32(c->fs_base, j->seh);
    th->thunkName = j->thunkName;
    if (th->sampleSlot >= 0) g_sampleThunk[th->sampleSlot] = j->thunkName;
    j->value = value ? value : 1;
    longjmp(j->host, 1);
}

// ------------------------------------------------------------------------------------------------ threads
#if defined(_WIN32)
bool host_thread_start(void (*fn)(void*), void* arg, uint32_t stackBytes, const char* role) {
    (void)stackBytes;                                        // the PC's default (1 MB) has been enough
    (void)role;
    std::thread t(fn, arg);
    t.detach();
    return true;
}
#else
struct HostThreadStart {
    void (*fn)(void*);
    void* arg;
    const char* role;
};
static void* host_thread_main(void* p) {
    HostThreadStart s = *(HostThreadStart*)p;
    delete (HostThreadStart*)p;
    // placed before anything runs on it (a move after a setjmp would leave the jump buffer the old core's r13); the
    // threads given no role place themselves (guest threads, the packer, the mixer...)
    if (s.role && g_cfg.threadStarted) g_cfg.threadStarted(s.role);
    s.fn(s.arg);
    return 0;
}
// nothing logged here: recomp_log starts its writer through this with the log's lock taken
bool host_thread_start(void (*fn)(void*), void* arg, uint32_t stackBytes, const char* role) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stackBytes);
    pthread_t t;
    HostThreadStart* s = new HostThreadStart;
    s->fn = fn;
    s->arg = arg;
    s->role = role;
    const bool ok = pthread_create(&t, &attr, host_thread_main, s) == 0;
    if (ok) pthread_detach(t);
    else delete s;
    pthread_attr_destroy(&attr);
    return ok;
}
#endif

struct ThreadStart {
    uint32_t entry, arg, handle;
    X86* cpu;
};

static void thread_main(void* arg) {
    ThreadStart* s = (ThreadStart*)arg;
    if (g_cfg.threadStarted) g_cfg.threadStarted("guest");
    t_cpu = s->cpu;
    // numbered: the game starts two threads at one address
    static std::atomic<int> started(0);
    char name[40];
    snprintf(name, sizeof(name), "guest thread %d (%08x)", ++started, s->entry);
    sample_register(s->cpu, strdup(name));
    uint32_t args[1] = {s->arg};
    guest_call(s->cpu, s->entry, 1, args, true);
    shims_thread_exited(s->handle, s->cpu->r[0]);
    delete s;
}

uint32_t thread_create(uint32_t entry, uint32_t arg, uint32_t* tid_out) {
    ThreadStart* s = new ThreadStart;
    s->entry = entry;
    s->arg = arg;
    s->cpu = cpu_new_thread();
    if (tid_out) *tid_out = RD32(s->cpu->fs_base + 0x24);
    s->handle = 0x1000 + RD32(s->cpu->fs_base + 0x24);
    uint32_t handle = s->handle;
    shims_thread_created(handle);                   // its handle signals when it returns (WaitForSingleObject)
    host_thread_start(thread_main, s, 2u << 20);
    return handle;
}

// ------------------------------------------------------------------------------------------------ run
static bool map_imports(Image& im) {
    bool complete = true;
    for (size_t i = 0; i < im.imports.size(); ++i) {
        const std::string& name = im.imports[i].second;
        size_t bang = name.find('!');
        // the game's Lua5.3.3r.dll imports: the native Lua (shims_lua.cpp), all of them, unless ISAAC360_NATIVE_LUA=0
        if (name.compare(0, 14, "lua5.3.3r.dll!") == 0 && shims_lua_native()) {
            std::unordered_map<std::string, ShimFn>::iterator it = g_shims.find(name);
            if (it == g_shims.end()) {
                recomp_log("Lua: no native shim for %s", name.c_str());
                complete = false;
            }
            WR32(im.imports[i].first, add_thunk(it != g_shims.end() ? it->second : missing_import, name));
            continue;
        }
        bool bound = false;
        for (size_t k = 0; k < g_images.size() && !bound; ++k) {
            std::string file = g_images[k].path.substr(g_images[k].path.find_last_of("/\\") + 1);
            for (size_t j = 0; j < file.size(); ++j) file[j] = (char)tolower((unsigned char)file[j]);
            if (file != name.substr(0, bang)) continue;
            std::map<std::string, uint32_t>::iterator e = g_images[k].exports.find(name.substr(bang + 1));
            if (e != g_images[k].exports.end()) {
                WR32(im.imports[i].first, e->second);
                bound = true;
            }
        }
        if (bound) continue;
        std::unordered_map<std::string, ShimFn>::iterator it = g_shims.find(name);
        ShimFn fn = it != g_shims.end() ? it->second : missing_import;
        if (it == g_shims.end()) complete = false;
        WR32(im.imports[i].first, add_thunk(fn, name));
    }
    return complete;
}

int recomp_run(const RecompConfig& cfg) {
    g_cfg = cfg;
    g_logPlace = cfg.threadStarted;
    if (cfg.logPath) g_log = fopen(cfg.logPath, "wt");
    std::set_new_handler(out_of_host_memory);
    g_mem_size = cfg.memSize;
    if (cfg.reserveMemory && cfg.commitMemory) {
        // the image area (isaac-ng.exe, the rebased DLLs) committed now, the heap as it grows
        g_mem = cfg.reserveMemory(g_mem_size);
        if (g_mem && !cfg.commitMemory(g_mem, 0, kGuestHeapLow)) g_mem = 0;
        g_committed = kGuestHeapLow;
        if (!g_mem) {
            recomp_log("guest memory: reserving %u MB failed; allocating it whole", g_mem_size >> 20);
            g_cfg.commitMemory = 0;
            g_cfg.decommitMemory = 0;
            g_mem = (uint8_t*)calloc(1, g_mem_size);
            g_committed = g_mem_size;
        }
    } else {
#if defined(_WIN32)
        g_mem = (uint8_t*)VirtualAlloc(0, g_mem_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
        g_mem = (uint8_t*)calloc(1, g_mem_size);
#endif
        g_committed = g_mem_size;
    }
    if (!g_mem) {
        recomp_log("no guest memory (%u MB)", g_mem_size >> 20);
        return 2;
    }
    Image exe;
    if (!load_image(cfg.gameDir + "/isaac-ng.exe", &exe)) {
        recomp_log("cannot load %s/isaac-ng.exe", cfg.gameDir.c_str());
        return 2;
    }
    // the translated code and game_addrs.h fit one version of the program only: with another's data it would crash
    // somewhere far from the cause
    uint32_t stamp = RD32(exe.base + RD32(exe.base + 0x3c) + 8);
    if (stamp != game::kExeStamp) {
        recomp_log("%s/isaac-ng.exe is another version of the game (stamp %08x; this build is made from %08x): "
                   "convert the game folder again with this build's 360convert", cfg.gameDir.c_str(), stamp,
                   game::kExeStamp);
        return 2;
    }
    g_images.push_back(exe);
    g_heapTop = kGuestHeapLow;
    g_heapEnd = g_mem_size;
    call_diagnostics_init();
    shims_after_load();
    // the game's DLLs, rebased by tools/recomp/rebase.py into the free space after isaac-ng.exe's image
    // (Lua5.3.3r.dll at 0x00D60000, msvcp140.dll at 0x00DA0000), so guest memory is 16 MB plus the heap
    const std::string dlls[2] = {cfg.dllDir + "/msvcp140.dll", cfg.dllDir + "/lua5.3.3r.dll"};
    for (int i = 0; i < 2; ++i) {
        Image dll;
        if (!load_image(dlls[i], &dll)) {
            recomp_log("cannot load %s", dlls[i].c_str());
            return 2;
        }
        g_images.push_back(dll);
        map_imports(g_images.back());
        recomp_log("%s loaded at %08x, %u exports", dlls[i].c_str(), dll.base, (unsigned)dll.exports.size());
    }
    bool complete = map_imports(g_images[0]);
    int missing = 0;
    for (size_t i = 0; i < g_images[0].imports.size(); ++i)
        if (g_shims.find(g_images[0].imports[i].second) == g_shims.end()) ++missing;
    recomp_log("isaac-ng.exe loaded at %08x, %u bytes, entry %08x; %d of %d imports without a shim",
               exe.base, exe.size, exe.entry, missing, (int)g_images[0].imports.size());
    (void)complete;
    X86* c = make_cpu(4u << 20);
    t_cpu = c;
    sample_register(c, "main");
    recomp_profile_start();
    if (getenv("ISAAC360_BENCH")) recomp_bench(c);
    for (size_t i = 1; i < g_images.size(); ++i) {           // DllMain(hinst, DLL_PROCESS_ATTACH, 0)
        uint32_t args[3] = {g_images[i].base, 1, 0};
        uint32_t ok = guest_call(c, g_images[i].entry, 3, args, true);
        recomp_log("%s DllMain -> %u", g_images[i].path.c_str(), ok);
    }
    c->r[4] -= 4;
    WR32(c->r[4], 0xF00DF00Du);
    x86_call(c, exe.entry);
    recomp_log("entry returned eax=%08x", c->r[0]);
    return (int)c->r[0];
}

// ------------------------------------------------------------------------------------------------ stall report
const char* volatile g_mainStep = 0;

// Each lock a stalled game may wait behind, tried without waiting from the console's watchdog: "taken" across two of
// its reports (5 s apart) is held by a thread that is stuck, or by the game's thread while it is stuck itself.
template <class M> static const char* lock_state(M& m) {
    if (!m.try_lock()) return "taken";
    m.unlock();
    return "free";
}
void recomp_lock_states(char* out, size_t size) {
    bool writes = false, readers = false;
    vf_lock_states(&writes, &readers);
    snprintf(out, size, "the log's %s, the guest heap's %s, the image cache's %s, the texture packer's %s, the file "
             "writer's %s, the file readers' %s", lock_state(g_logLock), lock_state(g_heapLock),
             hle_image_lock_free() ? "free" : "taken", gl_vk_pack_lock_free() ? "free" : "taken",
             writes ? "free" : "taken", readers ? "free" : "taken");
}
