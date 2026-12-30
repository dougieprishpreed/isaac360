// UCRT and VCRUNTIME imports of isaac-ng.exe (docs/RECOMP_PLAN.md). cdecl unless noted. Strings and buffers are
// guest memory; files go through the host C library with the game folder as the current directory.
#include "runtime.h"
#include "guest_lock.h"
#include "vfile.h"
#include <algorithm>
#include <chrono>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <map>
#include <set>
#include <string>
#include <vector>

void hle_vorbis_freed(uint32_t p);                  // hle_vorbis.cpp
void heap_profile_dump();                           // below

namespace {
void count_line(const char* s) { recomp_log("%s", s); }   // ISAAC360_COUNT_CALLS=mark lines

// ------------------------------------------------------------------------------------------------ files
std::mutex g_fileLock;
std::map<uint32_t, VFile*> g_files;         // guest FILE* (a small guest block) -> host stream
uint32_t g_stdio[3];
uint32_t g_errno;

VFile* host_file(uint32_t g) {
    std::lock_guard<std::mutex> l(g_fileLock);
    std::map<uint32_t, VFile*>::iterator it = g_files.find(g);
    return it == g_files.end() ? 0 : it->second;
}

std::string host_path(const std::string& p) { return recomp_host_path(p); }

// The start-up's file calls until the third frame (crt_start_files, shims_gl.cpp's "start-up files" line): console
// boot 42's game log put its archive load at 2.5 s against the PC's 0.25 (~141,000 four-byte table reads), and the
// start-up's profile 13% in fread. Main thread only; the clock read twice a call.
typedef std::chrono::steady_clock StartClock;
bool g_startFiles = true;
uint64_t g_startFreads = 0, g_startFopens = 0;
double g_startFreadMs = 0, g_startFopenMs = 0;

void s_fopen_body(X86* c);
void s_fopen(X86* c) {
    if (!g_startFiles || guest_thread(c)->id != g_lockMainId) {
        s_fopen_body(c);
        return;
    }
    StartClock::time_point t0 = StartClock::now();
    s_fopen_body(c);
    ++g_startFopens;
    g_startFopenMs += std::chrono::duration<double, std::milli>(StartClock::now() - t0).count();
}
void s_fopen_body(X86* c) {
    std::string path = guest_str(ARG(c, 0)), mode = guest_str(ARG(c, 1));
    bool write = mode.find_first_of("wa+") != std::string::npos;
    // the game's data (resources/, chiefly the archives it reopens per entry) is read through shared readers
    std::string lower = path;
    for (size_t i = 0; i < lower.size(); ++i) lower[i] = lower[i] == '\\' ? '/' : (char)tolower((unsigned char)lower[i]);
    bool shared = !write && (lower.compare(0, 10, "resources/") == 0 || lower.compare(0, 12, "./resources/") == 0);
    // the start-up's archive load (the game's "load archives": 2.5 s on the console, 0.25 on the PC): each archive's
    // first open with the time and the main thread's file work so far, so the log shows where the time goes
    if (g_startFiles && lower.size() > 2 && lower.compare(lower.size() - 2, 2, ".a") == 0) {
        static std::set<std::string> opened;
        if (opened.insert(lower).second)
            recomp_log("start-up: %s first opened at %.2f s (freads so far %.0f ms, the drive's reads %.0f ms, fopens "
                       "%llu in %.0f ms)", path.c_str(), recomp_seconds_running(), g_startFreadMs, vf_disk_ms(),
                       (unsigned long long)g_startFopens, g_startFopenMs);
    }
    VFile* f = vf_open(recomp_host_path(path, write), mode, shared);
    if (!f) {
        recomp_log("fopen %s (%s): not found", path.c_str(), mode.c_str());
        RET_CDECL(c, 0);
        return;
    }
    uint32_t g = guest_calloc(1, 32);
    static int trace = getenv("ISAAC360_TRACE_FILES") ? 1 : 0;
    if (trace) {
        char b[12];
        recomp_log("fopen %s (%s) -> %08x, from %08x", path.c_str(), mode.c_str(), g, RD32(c->r[4]));
        bool odd = false;
        for (size_t i = 0; i < path.size(); ++i) odd |= (unsigned char)path[i] < 32 || (unsigned char)path[i] > 126;
        for (uint32_t i = 0; odd && i < 192; i += 8) {      // a name that isn't text: the raw stack, to find the caller
            std::string row;
            for (uint32_t k = 0; k < 8; ++k) {
                snprintf(b, sizeof(b), " %08x", RD32(c->r[4] + 4 * (i + k)));
                row += b;
            }
            recomp_log("  [esp+%03x]%s", 4 * i, row.c_str());
        }
    }
    std::lock_guard<std::mutex> l(g_fileLock);
    g_files[g] = f;
    RET_CDECL(c, g);
}
void s_fclose(X86* c) {
    uint32_t g = ARG(c, 0);
    VFile* f = host_file(g);
    if (f && g > 3) {
        vf_close(f);
        std::lock_guard<std::mutex> l(g_fileLock);
        g_files.erase(g);
        guest_free(g);
    }
    RET_CDECL(c, f ? 0 : (uint32_t)-1);
}
// the main thread's chores (guest_lock.h) at its allocations and reads too: a load runs long stretches without a lock
inline void main_chores(X86* c) {
    if (g_mainChores.load(std::memory_order_relaxed) && guest_thread(c)->id == g_lockMainId) guest_lock_serve();
}
void s_fread(X86* c) {
    const bool timed = g_startFiles && guest_thread(c)->id == g_lockMainId;
    StartClock::time_point t0;
    if (timed) t0 = StartClock::now();
    main_chores(c);
    VFile* f = host_file(ARG(c, 3));
    uint32_t n = f ? (uint32_t)vf_read(f, G(ARG(c, 0)), ARG(c, 1), ARG(c, 2)) : 0;
    if (timed) {
        ++g_startFreads;
        g_startFreadMs += std::chrono::duration<double, std::milli>(StartClock::now() - t0).count();
    }
    RET_CDECL(c, n);
}
void s_fwrite(X86* c) {
    VFile* f = host_file(ARG(c, 3));
    uint32_t n = f ? (uint32_t)vf_write(f, G(ARG(c, 0)), ARG(c, 1), ARG(c, 2)) : 0;
    RET_CDECL(c, n);
}
void s_fseek(X86* c) {
    VFile* f = host_file(ARG(c, 0));
    RET_CDECL(c, f ? (uint32_t)vf_seek(f, (int32_t)ARG(c, 1), (int)ARG(c, 2)) : (uint32_t)-1);
}
void s_ftell(X86* c) {
    VFile* f = host_file(ARG(c, 0));
    RET_CDECL(c, f ? (uint32_t)vf_tell(f) : (uint32_t)-1);
}
// fgetpos(stream, fpos_t*) / fsetpos(stream, const fpos_t*): the position as a 64-bit offset
void s_fgetpos(X86* c) {
    VFile* f = host_file(ARG(c, 0));
    if (!f) {
        RET_CDECL(c, (uint32_t)-1);
        return;
    }
    int64_t at = vf_tell(f);
    WR32(ARG(c, 1), (uint32_t)at);
    WR32(ARG(c, 1) + 4, (uint32_t)((uint64_t)at >> 32));
    RET_CDECL(c, 0);
}
void s_fsetpos(X86* c) {
    VFile* f = host_file(ARG(c, 0));
    int64_t at = (int64_t)((uint64_t)RD32(ARG(c, 1)) | ((uint64_t)RD32(ARG(c, 1) + 4) << 32));
    RET_CDECL(c, f ? (uint32_t)vf_seek(f, at, 0) : (uint32_t)-1);
}
void s_fflush(X86* c) {
    VFile* f = host_file(ARG(c, 0));
    if (f) vf_flush(f);
    RET_CDECL(c, 0);
}
void s_fileno(X86* c) { RET_CDECL(c, 3); }
void s_get_osfhandle(X86* c) { RET_CDECL(c, 0x1234); }
void s_acrt_iob_func(X86* c) {
    uint32_t i = ARG(c, 0);
    RET_CDECL(c, i < 3 ? g_stdio[i] : 0);
}
void s_set_fmode(X86* c) { RET_CDECL(c, 0); }
uint32_t g_commode;
void s_p_commode(X86* c) {
    if (!g_commode) g_commode = guest_calloc(1, 4);
    RET_CDECL(c, g_commode);
}

// printf family: the guest format and va_list are formatted host side, argument by argument
std::string format_guest(const std::string& fmt, uint32_t va) {
    std::string out;
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') {
            out += fmt[i];
            continue;
        }
        size_t j = i + 1;
        std::string spec = "%";
        while (j < fmt.size() && strchr("-+ #0", fmt[j])) spec += fmt[j++];
        if (j < fmt.size() && fmt[j] == '*') {
            spec += std::to_string((int32_t)RD32(va));
            va += 4;
            ++j;
        }
        while (j < fmt.size() && isdigit((unsigned char)fmt[j])) spec += fmt[j++];
        if (j < fmt.size() && fmt[j] == '.') {
            spec += fmt[j++];
            if (j < fmt.size() && fmt[j] == '*') {
                spec += std::to_string((int32_t)RD32(va));
                va += 4;
                ++j;
            }
            while (j < fmt.size() && isdigit((unsigned char)fmt[j])) spec += fmt[j++];
        }
        int longs = 0;
        bool i64 = false;
        while (j < fmt.size() && strchr("hlLzjtI", fmt[j])) {
            if (fmt[j] == 'l') ++longs;
            if (fmt[j] == 'I' && j + 2 < fmt.size() && fmt[j + 1] == '6' && fmt[j + 2] == '4') {
                i64 = true;
                j += 2;
            }
            ++j;
        }
        if (longs >= 2) i64 = true;
        if (j >= fmt.size()) break;
        char conv = fmt[j];
        char buf[512];
        buf[0] = 0;
        switch (conv) {
        case '%': strcpy(buf, "%"); break;
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c':
            if (i64) {
                uint64_t v = (uint64_t)RD32(va) | ((uint64_t)RD32(va + 4) << 32);
                va += 8;
                snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), (unsigned long long)v);
            } else {
                uint32_t v = RD32(va);
                va += 4;
                snprintf(buf, sizeof(buf), (spec + conv).c_str(), v);
            }
            break;
        case 'p':
            snprintf(buf, sizeof(buf), "%08X", RD32(va));
            va += 4;
            break;
        case 'f': case 'F': case 'g': case 'G': case 'e': case 'E': case 'a': case 'A': {
            double d = RDD(va);
            va += 8;
            snprintf(buf, sizeof(buf), (spec + conv).c_str(), d);
            break;
        }
        case 's': {
            std::string s = guest_str(RD32(va));
            va += 4;
            if (!RD32(va - 4)) s = "(null)";
            snprintf(buf, sizeof(buf), (spec + "s").c_str(), s.c_str());
            break;
        }
        default:
            snprintf(buf, sizeof(buf), "<%%%c?>", conv);
        }
        out += buf;
        i = j;
    }
    return out;
}

// the game's log line for each room it enters: its format string, wherever the build keeps it
bool room_format(uint32_t a) {
    static const char kRoom[] = "Room %d.%d(%s)\n";
    return a && a + sizeof(kRoom) <= g_mem_size && !memcmp(g_mem + a, kRoom, sizeof(kRoom));
}

static void append_u32(std::string& out, uint32_t v, unsigned base, bool upper) {
    char b[12];
    int n = 0;
    const char* digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        b[n++] = digits[v % base];
        v /= base;
    } while (v);
    while (n) out += b[--n];
}

// The common formats without format_guest's strings per conversion: "Texture%d" (the sampler names the game
// formats for each draw, ~120 a frame in a crowded room) and resource paths with %s. Plain text and %d %i %u %x %X
// %c %s %% with no flags, width, precision or size; false for anything else (format_guest then).
static bool format_simple(uint32_t fmt, uint32_t va, std::string& out) {
    if (!fmt || fmt >= g_mem_size) return false;
    const char* f = (const char*)g_mem + fmt;
    const size_t room = g_mem_size - fmt;
    out.clear();
    for (size_t i = 0; i < room;) {
        size_t run = i;
        while (run < room && f[run] && f[run] != '%') ++run;
        out.append(f + i, run - i);
        if (run >= room) return false;
        if (!f[run]) return true;
        if (run + 1 >= room) return false;
        const char conv = f[run + 1];
        switch (conv) {
        case '%': out += '%'; break;
        case 'd': case 'i': {
            int32_t v = (int32_t)RD32(va);
            va += 4;
            if (v < 0) out += '-';
            append_u32(out, v < 0 ? 0u - (uint32_t)v : (uint32_t)v, 10, false);
            break;
        }
        case 'u': append_u32(out, RD32(va), 10, false); va += 4; break;
        case 'x': append_u32(out, RD32(va), 16, false); va += 4; break;
        case 'X': append_u32(out, RD32(va), 16, true); va += 4; break;
        case 'c': {                                 // a NUL adds nothing, as format_guest's snprintf
            const char ch = (char)RD32(va);
            va += 4;
            if (ch) out += ch;
            break;
        }
        case 's': {
            uint32_t a = RD32(va);
            va += 4;
            if (!a) {
                out += "(null)";
                break;
            }
            if (a >= g_mem_size) return false;
            const char* p = (const char*)g_mem + a;
            const void* z = memchr(p, 0, g_mem_size - a);
            out.append(p, z ? (size_t)((const char*)z - p) : g_mem_size - a);
            break;
        }
        default: return false;
        }
        i = run + 2;
    }
    return false;
}

// the game's formatted strings (its log lines among them): traced and watched, then written to buf (count bytes at most)
uint32_t vsprintf_common(X86* c, uint32_t buf, uint32_t count, uint32_t fmt, uint32_t va, std::string& s) {
    if (!format_simple(fmt, va, s)) s = format_guest(guest_str(fmt), va);
    // ISAAC360_TRACE_PRINTF=1 logs the first 3000 strings, =N the first N; ISAAC360_TRACE_PRINTF_ONLY="a,b" only those
    // holding one of the words (a whole run's game log lines without its file lookups)
    static int trace = getenv("ISAAC360_TRACE_PRINTF") ? (atoi(getenv("ISAAC360_TRACE_PRINTF")) > 1 ? atoi(getenv("ISAAC360_TRACE_PRINTF")) : 3000) : 0;
    static int traced = 0;
    static std::vector<std::string> only;
    static bool onlyParsed = false;
    if (!onlyParsed) {
        onlyParsed = true;
        std::string list = getenv("ISAAC360_TRACE_PRINTF_ONLY") ? getenv("ISAAC360_TRACE_PRINTF_ONLY") : "";
        for (size_t at = 0; at < list.size();) {
            size_t comma = list.find(',', at);
            if (comma == std::string::npos) comma = list.size();
            if (comma > at) only.push_back(list.substr(at, comma - at));
            at = comma + 1;
        }
    }
    bool wanted = only.empty();
    for (size_t i = 0; i < only.size() && !wanted; ++i) wanted = s.find(only[i]) != std::string::npos;
    if (traced < trace && wanted) {
        ++traced;
        recomp_log("printf> %s", s.substr(0, 200).c_str());
    }
    // the game's log line for each room it enters ("Room %d.%d(%s)\n" in isaac-ng.exe): the room lines' boundary
    if (room_format(fmt)) {
        gl_room_entered(s.c_str());
        looks_room_entered();
    }
    warm_log_line(s.c_str());
    if (s.find("Creating video from data source") != std::string::npos) gl_video_created();
    // test scripts' lines (Lua's Isaac.DebugString): looked for only in those, not in every string the game formats
    const size_t lua = s.find("Lua Debug: ");
    if (lua != std::string::npos) {
        const char* l = s.c_str() + lua + 11;
        // an audit script's marks ("audit: <what>"): the frames since the last one get their line (shims_gl.cpp)
        if (!strncmp(l, "audit: ", 7)) gl_audit_mark(l + 7);
        if (!strncmp(l, "shot: ", 6)) gl_shot_named(l + 6);
        if (!strncmp(l, "looks: probe ", 13)) looks_probe(l + 13);
        // a test script's pad presses ("isaac360 pad: <steps>", shims_input.cpp): the way out to the menu and back
        if (!strncmp(l, "isaac360 pad: ", 14)) shims_pad_macro(l + 14);
        if (!strncmp(l, "count: on", 9)) recomp_count_mark(true, count_line);
        // a test script's serial mode (gl_vk.cpp): each GPU command and each line of the game's log to the drive at once
        if (!strncmp(l, "isaac360 serial: on", 19)) gl_vk_serial(true);
        if (!strncmp(l, "isaac360 serial: off", 20)) gl_vk_serial(false);
        if (!strncmp(l, "isaac360 flight: on", 19)) gl_vk_flight(true);
        if (!strncmp(l, "isaac360 flight: off", 20)) gl_vk_flight(false);
    }
    gl_vk_serial_note(s.c_str());
    if (lua != std::string::npos && !strncmp(s.c_str() + lua + 11, "count: off", 10)) recomp_count_mark(false, count_line);
    if (buf && count) guest_write_str(buf, s, count);
    return (uint32_t)s.size();
}
// __stdio_common_vsprintf(options(8), buffer, count, format, locale, va_list) -> int
void s_vsprintf(X86* c) {
    std::string s;
    RET_CDECL(c, vsprintf_common(c, ARG(c, 2), ARG(c, 3), ARG(c, 4), ARG(c, 6), s));
}
void s_vsprintf_s(X86* c) { s_vsprintf(c); }
// __stdio_common_vsnprintf_s(options(8), buffer, size, count, format, locale, va_list) -> int: at most count characters
// (_TRUNCATE: as many as fit), -1 when cut short
void s_vsnprintf_s(X86* c) {
    uint32_t size = ARG(c, 3), count = ARG(c, 4);
    uint32_t cap = count == 0xffffffffu || count >= size ? size : count + 1;
    std::string s;
    uint32_t n = vsprintf_common(c, ARG(c, 2), cap, ARG(c, 5), ARG(c, 7), s);
    RET_CDECL(c, n < cap ? n : 0xffffffffu);
}
// __stdio_common_vfprintf(options(8), stream, format, locale, va_list)
void s_vfprintf(X86* c) {
    std::string s = format_guest(guest_str(ARG(c, 3)), ARG(c, 5));
    VFile* f = host_file(ARG(c, 2));
    if (f) vf_puts(s.c_str(), f);
    RET_CDECL(c, (uint32_t)s.size());
}
// __stdio_common_vsscanf(options(8), buffer, count, format, locale, va_list): the formats the game uses. sscanf_s
// (options bit 0, _CRT_INTERNAL_SCANF_SECURECRT) passes each %s buffer's size after it; a word that doesn't fit
// empties the buffer and ends the scan, as the CRT does.
void s_vsscanf(X86* c) {
    std::string in = guest_str(ARG(c, 2)), fmt = guest_str(ARG(c, 4));
    bool secure = (ARG(c, 0) & 1) != 0;
    uint32_t va = ARG(c, 6);
    const char* p = in.c_str();
    int assigned = 0;
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (isspace((unsigned char)fmt[i])) {
            while (isspace((unsigned char)*p)) ++p;
            continue;
        }
        if (fmt[i] != '%') {
            if (*p != fmt[i]) break;
            ++p;
            continue;
        }
        ++i;
        bool l = false;
        while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h')) l = fmt[i++] == 'l' || l;
        char conv = fmt[i];
        char* end = 0;
        if (conv == 'd' || conv == 'i') {
            long v = strtol(p, &end, conv == 'i' ? 0 : 10);
            if (end == p) break;
            WR32(RD32(va), (uint32_t)v);
        } else if (conv == 'u' || conv == 'x' || conv == 'X') {
            unsigned long v = strtoul(p, &end, conv == 'u' ? 10 : 16);
            if (end == p) break;
            WR32(RD32(va), (uint32_t)v);
        } else if (conv == 'f' || conv == 'g' || conv == 'e') {
            double v = strtod(p, &end);
            if (end == p) break;
            if (l) WRD(RD32(va), v);
            else WRF(RD32(va), (float)v);
        } else if (conv == 's') {
            while (isspace((unsigned char)*p)) ++p;
            const char* s = p;
            while (*p && !isspace((unsigned char)*p)) ++p;
            if (p == s) break;
            std::string w(s, p);
            if (secure) {
                uint32_t room = RD32(va + 4);
                va += 4;
                if (w.size() + 1 > room) {
                    if (room) WR8(RD32(va - 4), 0);
                    break;
                }
            }
            memcpy(g_mem + RD32(secure ? va - 4 : va), w.c_str(), w.size() + 1);
            end = (char*)p;
        } else {
            recomp_log("sscanf: %%%c not handled (%s)", conv, fmt.c_str());
            break;
        }
        va += 4;
        p = end;
        ++assigned;
    }
    RET_CDECL(c, (uint32_t)assigned);
}

// ------------------------------------------------------------------------------------------------ heap
void big_alloc_log(X86* c, uint32_t size) {
    if (size < (4u << 20)) return;
    recomp_log("alloc %u KB from %08x (heap %u MB)", size >> 10, RD32(c->r[4]), guest_heap_used() >> 20);
    // ISAAC360_ALLOC_TRACE_MB=N (a diagnostic): the guest call stack of each allocation of N MB or more
    static const uint32_t traceMb = getenv("ISAAC360_ALLOC_TRACE_MB") ? (uint32_t)atoi(getenv("ISAAC360_ALLOC_TRACE_MB")) : 0;
    if (traceMb && size >= (traceMb << 20)) guest_backtrace(c);
}
// ISAAC360_HEAP_PROFILE=frame: live heap bytes by allocation site (the first three return addresses in
// isaac-ng.exe found on the stack), written to build/recomp/heap_profile.txt at that presented frame
bool g_heapProfile = getenv("ISAAC360_HEAP_PROFILE") != 0;
std::map<uint32_t, std::pair<std::string, uint32_t> > g_live;
std::mutex g_liveLock;
// the first return addresses in isaac-ng.exe's code on c's stack: three, or ISAAC360_HEAP_PROFILE_DEPTH
std::string stack_site(X86* c) {
    static const int depth = getenv("ISAAC360_HEAP_PROFILE_DEPTH") ? atoi(getenv("ISAAC360_HEAP_PROFILE_DEPTH")) : 3;
    std::string site;
    char b[16];
    int found = 0;
    for (int i = 0; i < 256 && found < depth; ++i) {
        uint32_t v = RD32(c->r[4] + 4 * i);
        if (v >= 0x00401000 && v < 0x00B43000) {
            sprintf(b, found ? " %08x" : "%08x", v);
            site += b;
            ++found;
        }
    }
    return site;
}
void profile_alloc(X86* c, uint32_t p, uint32_t size) {
    if (!p) return;
    std::string site = stack_site(c);
    std::lock_guard<std::mutex> lock(g_liveLock);
    g_live[p] = std::make_pair(site, size);
}
void profile_free(uint32_t p) {
    if (!p) return;
    std::lock_guard<std::mutex> lock(g_liveLock);
    g_live.erase(p);
}
uint32_t traced_alloc(X86* c, uint32_t p, uint32_t size) {
    if (g_heapProfile) profile_alloc(c, p, size);
    static std::atomic<bool> dumped(false);
    if (!p && size && g_heapProfile && !dumped.exchange(true)) heap_profile_dump();   // the heap full: what holds it
    if (guest_heap_checking()) guest_heap_note(p, "made from", stack_site(c));
    return p;
}
void s_malloc(X86* c) {
    main_chores(c);
    // ISAAC360_FAIL_IMAGE_LOAD=N (a test): the Nth pixel buffer the game's image loader asks for (F_a8c960's call at
    // 0xa8cce3, whose failure it answers with a longjmp to its own setjmp: console boot 35) is refused
    static int failLoad = getenv("ISAAC360_FAIL_IMAGE_LOAD") ? atoi(getenv("ISAAC360_FAIL_IMAGE_LOAD")) : 0;
    if (failLoad > 0) {
        uint32_t r[6];
        int n = recomp_guest_returns(c, r, 6);
        for (int i = 0; i < n; ++i)
            if (r[i] == 0xa8cce8) {
                if (--failLoad == 0) {
                    recomp_log("test: the image loader's allocation of %u bytes refused", ARG(c, 0));
                    RET_CDECL(c, 0);
                    return;
                }
                break;
            }
    }
    big_alloc_log(c, ARG(c, 0));
    RET_CDECL(c, traced_alloc(c, guest_malloc(ARG(c, 0)), ARG(c, 0)));
}
void s_free(X86* c) {
    main_chores(c);
    if (g_heapProfile) profile_free(ARG(c, 0));
    if (guest_heap_checking()) guest_heap_note(ARG(c, 0), "freed from", stack_site(c));
    hle_vorbis_freed(ARG(c, 0));                    // a music decoder the host serves goes with its object
    guest_free(ARG(c, 0));
    RET_CDECL(c, 0);
}
// The game's allocator on the host (translate.py HOST). Every new and delete goes through F_a8c750 (cl: 0 allocate, 1
// free, 2 add a total; edx the alignment; on the stack the 64-bit size, then the block; cdecl): it takes size +
// alignment + 7 bytes from malloc, aligns the block past two words in front of it (malloc's pointer at -8, the bytes
// taken at -4), and counts the bytes in a 64-bit total ([0xCACF70] + 0x30, else 0xCAE748). guest_malloc's blocks are
// 16-byte aligned, so the host takes size + 8 for an alignment up to 8: 7 bytes less a block, freed alike by both.
// operator new (F_a30a30, cdecl size) and the deletes (F_a30a70: p, inside an SEH frame; F_b18109: p and a size) call
// it. A busy room's frame made ~2,300 such calls on the PC, each one through three or four translated frames, the
// import's dispatch and the shims (console boot 44's Caves room: ~8% of its samples in malloc and free). Here each is
// one host call. ISAAC360_HEAP_PROFILE, ISAAC360_HEAP_CHECK and ISAAC360_FAIL_IMAGE_LOAD keep the game's own path.
namespace {
int g_gameAllocHost = -1;                           // the host path allowed (none of the diagnostics above)
bool game_alloc_host() {
    if (g_gameAllocHost < 0)
        g_gameAllocHost = !g_heapProfile && !guest_heap_checking() && !getenv("ISAAC360_FAIL_IMAGE_LOAD") &&
                          !(getenv("ISAAC360_GAME_ALLOC") && !atoi(getenv("ISAAC360_GAME_ALLOC")));
    return g_gameAllocHost != 0;
}
inline uint32_t game_alloc_total() { uint32_t g = RD32(0xcacf70); return g ? g + 0x30 : 0xcae748; }
// the 64-bit total plus (or minus) n
inline void game_alloc_count(uint32_t n, bool add) {
    uint32_t t = game_alloc_total();
    uint64_t v = ((uint64_t)RD32(t + 4) << 32 | RD32(t)) + (add ? (uint64_t)n : (uint64_t)0 - n);
    WR32(t, (uint32_t)v);
    WR32(t + 4, (uint32_t)(v >> 32));
}
// a block of size bytes as F_a8c750 makes it (0: none, the game's own path then runs and reports the failure)
uint32_t game_alloc(X86* c, uint32_t size, uint32_t align) {
    if (!align) align = 1;
    if (align > 16 || (align & (align - 1))) return 0;
    const uint32_t head = align > 8 ? align : 8, total = size + head;
    if (total < size) return 0;
    big_alloc_log(c, total);
    uint32_t p = guest_malloc(total);
    if (!p) return 0;
    game_alloc_count(total, true);
    const uint32_t q = p + head;
    WR32(q - 8, p);
    WR32(q - 4, total);
    return q;
}
void game_free(uint32_t q) {
    if (!q) return;
    const uint32_t p = RD32(q - 8);
    game_alloc_count(RD32(q - 4), false);
    hle_vorbis_freed(p);
    guest_free(p);
}
}  // namespace

void s_realloc(X86* c) {
    big_alloc_log(c, ARG(c, 1));
    if (g_heapProfile) profile_free(ARG(c, 0));
    if (guest_heap_checking() && ARG(c, 0)) guest_heap_note(ARG(c, 0), "moved from", stack_site(c));
    RET_CDECL(c, traced_alloc(c, guest_realloc(ARG(c, 0), ARG(c, 1)), ARG(c, 1)));
}
void s_calloc(X86* c) { big_alloc_log(c, ARG(c, 0) * ARG(c, 1)); RET_CDECL(c, traced_alloc(c, guest_calloc(ARG(c, 0), ARG(c, 1)), ARG(c, 0) * ARG(c, 1))); }
void s_callnewh(X86* c) { RET_CDECL(c, 0); }
void s_set_new_mode(X86* c) { RET_CDECL(c, 0); }

// ------------------------------------------------------------------------------------------------ strings
void s_memcpy(X86* c) { memmove(G(ARG(c, 0)), G(ARG(c, 1)), ARG(c, 2)); RET_CDECL(c, ARG(c, 0)); }
void s_memmove(X86* c) { memmove(G(ARG(c, 0)), G(ARG(c, 1)), ARG(c, 2)); RET_CDECL(c, ARG(c, 0)); }
void s_memset(X86* c) { memset(G(ARG(c, 0)), (int)ARG(c, 1), ARG(c, 2)); RET_CDECL(c, ARG(c, 0)); }
void s_memchr(X86* c) {
    const void* p = memchr(G(ARG(c, 0)), (int)ARG(c, 1), ARG(c, 2));
    RET_CDECL(c, p ? (uint32_t)((const uint8_t*)p - g_mem) : 0);
}
void s_strchr(X86* c) {
    const char* p = strchr((const char*)G(ARG(c, 0)), (int)(uint8_t)ARG(c, 1));
    RET_CDECL(c, p ? (uint32_t)((const uint8_t*)p - g_mem) : 0);
}
void s_strstr(X86* c) {
    const char* p = strstr((const char*)G(ARG(c, 0)), (const char*)G(ARG(c, 1)));
    RET_CDECL(c, p ? (uint32_t)((const uint8_t*)p - g_mem) : 0);
}
void s_strpbrk(X86* c) {
    const char* p = strpbrk((const char*)G(ARG(c, 0)), (const char*)G(ARG(c, 1)));
    RET_CDECL(c, p ? (uint32_t)((const uint8_t*)p - g_mem) : 0);
}
void s_strncmp(X86* c) { RET_CDECL(c, (uint32_t)strncmp((const char*)G(ARG(c, 0)), (const char*)G(ARG(c, 1)), ARG(c, 2))); }
void s_strnicmp(X86* c) {
    const char* a = (const char*)G(ARG(c, 0));
    const char* b = (const char*)G(ARG(c, 1));
    uint32_t n = ARG(c, 2);
    int r = 0;
    for (uint32_t i = 0; i < n; ++i) {
        int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]);
        if (x != y || !x) {
            r = x - y;
            break;
        }
    }
    RET_CDECL(c, (uint32_t)r);
}
void s_strncpy(X86* c) { strncpy((char*)G(ARG(c, 0)), (const char*)G(ARG(c, 1)), ARG(c, 2)); RET_CDECL(c, ARG(c, 0)); }
void s_strcpy_s(X86* c) {
    std::string s = guest_str(ARG(c, 2));
    if (s.size() + 1 > ARG(c, 1)) { RET_CDECL(c, 34); return; }
    guest_write_str(ARG(c, 0), s, ARG(c, 1));
    RET_CDECL(c, 0);
}
void s_strncpy_s(X86* c) {
    std::string s = guest_str(ARG(c, 2));
    uint32_t n = ARG(c, 3);
    if (n != 0xffffffffu && s.size() > n) s.resize(n);
    guest_write_str(ARG(c, 0), s, ARG(c, 1));
    RET_CDECL(c, 0);
}
void s_strcat_s(X86* c) {
    std::string s = guest_str(ARG(c, 0)) + guest_str(ARG(c, 2));
    guest_write_str(ARG(c, 0), s, ARG(c, 1));
    RET_CDECL(c, 0);
}
void s_strdup(X86* c) {
    std::string s = guest_str(ARG(c, 0));
    uint32_t p = guest_malloc((uint32_t)s.size() + 1);
    memcpy(G(p), s.c_str(), s.size() + 1);
    RET_CDECL(c, p);
}
void s_tolower(X86* c) { RET_CDECL(c, (uint32_t)tolower((int)ARG(c, 0))); }
void s_toupper(X86* c) { RET_CDECL(c, (uint32_t)toupper((int)ARG(c, 0))); }
void s_isdigit(X86* c) { RET_CDECL(c, (uint32_t)isdigit((int)(ARG(c, 0) & 0xff))); }
void s_isspace(X86* c) { RET_CDECL(c, (uint32_t)isspace((int)(ARG(c, 0) & 0xff))); }
void s_ispunct(X86* c) { RET_CDECL(c, (uint32_t)ispunct((int)(ARG(c, 0) & 0xff))); }
void s_atoi(X86* c) { RET_CDECL(c, (uint32_t)atoi((const char*)G(ARG(c, 0)))); }
void s_atof(X86* c) { RET_ST0(c, atof((const char*)G(ARG(c, 0)))); }
void s_strtoull(X86* c) {
    char* end = 0;
    const char* s = (const char*)G(ARG(c, 0));
    unsigned long long v = strtoull(s, &end, (int)ARG(c, 2));
    if (ARG(c, 1)) WR32(ARG(c, 1), ARG(c, 0) + (uint32_t)(end - s));
    RET_CDECL64(c, v);
}
// mbstowcs_s(size_t* converted, wchar_t* dst, size_t dstWords, const char* src, size_t count): a null dst asks
// for the length the conversion needs (terminator included)
void s_mbstowcs_s(X86* c) {
    std::string s = guest_str(ARG(c, 3));
    uint32_t dst = ARG(c, 1), cap = ARG(c, 2), count = ARG(c, 4);
    if (count != 0xffffffffu && count < s.size()) s.resize(count);
    if (!dst) {
        if (ARG(c, 0)) WR32(ARG(c, 0), (uint32_t)s.size() + 1);
        RET_CDECL(c, 0);
        return;
    }
    uint32_t n = 0;
    for (; n < s.size() && n + 1 < cap; ++n) WR16(dst + 2 * n, (uint8_t)s[n]);
    if (cap) WR16(dst + 2 * n, 0);
    if (ARG(c, 0)) WR32(ARG(c, 0), n + 1);
    RET_CDECL(c, 0);
}
// wcstombs_s(size_t* converted, char* dst, size_t dstBytes, const wchar_t* src, size_t count)
void s_wcstombs_s(X86* c) {
    std::u16string w = guest_wstr(ARG(c, 3));
    uint32_t dst = ARG(c, 1), cap = ARG(c, 2), count = ARG(c, 4);
    if (count != 0xffffffffu && count < w.size()) w.resize(count);
    if (!dst) {
        if (ARG(c, 0)) WR32(ARG(c, 0), (uint32_t)w.size() + 1);
        RET_CDECL(c, 0);
        return;
    }
    uint32_t n = 0;
    for (; n < w.size() && n + 1 < cap; ++n) WR8(dst + n, w[n] < 128 ? (uint8_t)w[n] : '?');
    if (cap) WR8(dst + n, 0);
    if (ARG(c, 0)) WR32(ARG(c, 0), n + 1);
    RET_CDECL(c, 0);
}

// ------------------------------------------------------------------------------------------------ math
// _libm_sse2_*_precise: argument and result in xmm0 (double)
#define LIBM1(name, expr) void name(X86* c) { double x = c->x[0].d[0]; c->x[0].d[0] = (expr); RET_CDECL(c, c->r[0]); }
LIBM1(s_sin, sin(x))
LIBM1(s_cos, cos(x))
LIBM1(s_acos, acos(x))
LIBM1(s_asin, asin(x))
LIBM1(s_atan, atan(x))
LIBM1(s_exp, exp(x))
LIBM1(s_log, log(x))
LIBM1(s_log10, log10(x))
LIBM1(s_sqrt, sqrt(x))
void s_pow(X86* c) { c->x[0].d[0] = pow(c->x[0].d[0], c->x[1].d[0]); RET_CDECL(c, c->r[0]); }
// _CIatan2/_CIfmod: arguments on the x87 stack (ST1 op ST0), result in ST0
void s_CIatan2(X86* c) { double x = X87_POP(c); ST(0) = atan2(ST(0), x); RET_CDECL(c, c->r[0]); }
void s_CIfmod(X86* c) { double y = X87_POP(c); ST(0) = fmod(ST(0), y); RET_CDECL(c, c->r[0]); }
void s_ceil(X86* c) { RET_ST0(c, x86_ceil(ARGD(c, 0))); }       // x86.h: no library call on the console
void s_floor(X86* c) { RET_ST0(c, x86_floor(ARGD(c, 0))); }
void s_ldexp(X86* c) { RET_ST0(c, ldexp(ARGD(c, 0), (int)ARG(c, 2))); }
void s_modf(X86* c) {
    double ip;
    double f = modf(ARGD(c, 0), &ip);
    WRD(ARG(c, 2), ip);
    RET_ST0(c, f);
}
void s_roundf(X86* c) { RET_ST0(c, (double)x86_roundf(ARGF(c, 0))); }     // x86.h: no library call
void s_copysignf(X86* c) { RET_ST0(c, (double)copysignf(ARGF(c, 0), ARGF(c, 1))); }
void s_fdclass(X86* c) {
    float f = ARGF(c, 0);
    int k = isnan(f) ? 2 : isinf(f) ? 1 : f == 0 ? 0 : fpclassify(f) == FP_SUBNORMAL ? -2 : -1;
    RET_CDECL(c, (uint32_t)k);
}
void s_setusermatherr(X86* c) { RET_CDECL(c, 0); }
void s_controlfp_s(X86* c) {
    if (ARG(c, 0)) WR32(ARG(c, 0), 0x0009001f);
    RET_CDECL(c, 0);
}

// ------------------------------------------------------------------------------------------------ runtime
uint32_t g_argc, g_argv, g_envp;
void s_p_argc(X86* c) { RET_CDECL(c, g_argc); }
void s_p_argv(X86* c) { RET_CDECL(c, g_argv); }
void s_ret0(X86* c) { RET_CDECL(c, 0); }
void s_ret1(X86* c) { RET_CDECL(c, 1); }
void s_get_env(X86* c) { RET_CDECL(c, g_envp); }
// _initterm(first, last): every non-null function pointer in [first, last)
void s_initterm(X86* c) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1);
    for (; a < b; a += 4) {
        uint32_t fn = RD32(a);
        if (fn) guest_call(c, fn, 0, 0, false);
    }
    RET_CDECL(c, 0);
}
void s_initterm_e(X86* c) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1), r = 0;
    for (; a < b && !r; a += 4) {
        uint32_t fn = RD32(a);
        if (fn) r = guest_call(c, fn, 0, 0, false);
    }
    RET_CDECL(c, r);
}
std::vector<uint32_t> g_atexit;
void s_crt_atexit(X86* c) { g_atexit.push_back(ARG(c, 0)); RET_CDECL(c, 0); }
void s_register_onexit(X86* c) { g_atexit.push_back(ARG(c, 1)); RET_CDECL(c, 0); }
void s_errno(X86* c) {
    static uint32_t e = 0;
    if (!e) e = guest_calloc(1, 4);
    RET_CDECL(c, e);
}
void s_set_errno(X86* c) { RET_CDECL(c, 0); }
void s_exit(X86* c) {
    gl_game_exiting();                  // the last room's line
    recomp_log("game exit(%d)", (int)ARG(c, 0));
    vf_drain();                        // the files the game wrote reach the drive
    recomp_log_drain();
    host_before_exit();
    _exit((int)ARG(c, 0));
}
void s_abort(X86* c) { recomp_fatal(c, "abort()"); }
void s_terminate(X86* c) { recomp_fatal(c, "terminate()"); }
void s_invalid_param(X86* c) { recomp_fatal(c, "_invalid_parameter_noinfo_noreturn"); }
void s_wassert(X86* c) {
    std::u16string m = guest_wstr(ARG(c, 0)), f = guest_wstr(ARG(c, 1));
    std::string ms(m.begin(), m.end()), fs(f.begin(), f.end());
    recomp_fatal(c, "assert %s (%s:%u)", ms.c_str(), fs.c_str(), ARG(c, 2));
}
void s_perror(X86* c) { recomp_log("perror %s", guest_str(ARG(c, 0)).c_str()); RET_CDECL(c, 0); }
void s_beginthreadex(X86* c) {
    uint32_t tid = 0;
    uint32_t h = thread_create(ARG(c, 2), ARG(c, 3), &tid);
    if (ARG(c, 5)) WR32(ARG(c, 5), tid);
    RET_CDECL(c, h);
}
void s_getenv(X86* c) {
    std::string n = guest_str(ARG(c, 0));
    static std::map<std::string, uint32_t> cache;
    if (n == "USERPROFILE") {
        if (!cache.count(n)) {
            std::string v = recomp_config().saveDir;
            uint32_t p = guest_malloc((uint32_t)v.size() + 1);
            memcpy(G(p), v.c_str(), v.size() + 1);
            cache[n] = p;
        }
        RET_CDECL(c, cache[n]);
        return;
    }
    recomp_log("getenv %s -> null", n.c_str());
    RET_CDECL(c, 0);
}
void s_access(X86* c) {
    std::string p = host_path(guest_str(ARG(c, 0)));
    if (getenv("ISAAC360_TRACE_FILES")) recomp_log("_access %s", p.c_str());
    RET_CDECL(c, recomp_host_exists(p, 0) ? 0 : (uint32_t)-1);
}
void s_remove(X86* c) {
    std::string p = recomp_host_path(guest_str(ARG(c, 0)), true);
    if (vf_writing(p)) vf_drain();      // its writes first (an exit's remove waited ~200 ms behind other files' saves)
    RET_CDECL(c, (uint32_t)remove(p.c_str()));
}
void s_qsort(X86* c) {
    uint32_t base = ARG(c, 0), n = ARG(c, 1), size = ARG(c, 2), cmp = ARG(c, 3);
    // insertion sort with the guest comparator (cdecl, (a, b)): stable enough and simple
    std::vector<uint8_t> tmp(size);
    for (uint32_t i = 1; i < n; ++i) {
        memcpy(&tmp[0], g_mem + base + i * size, size);
        uint32_t j = i;
        uint32_t key = guest_malloc(size);
        memcpy(g_mem + key, &tmp[0], size);
        while (j > 0) {
            uint32_t args[2] = {base + (j - 1) * size, key};
            if ((int32_t)guest_call(c, cmp, 2, args, false) <= 0) break;
            memmove(g_mem + base + j * size, g_mem + base + (j - 1) * size, size);
            --j;
        }
        memcpy(g_mem + base + j * size, g_mem + key, size);
        guest_free(key);
    }
    RET_CDECL(c, 0);
}

// ------------------------------------------------------------------------------------------------ time
void s_time64(X86* c) {
    time_t t = time(0);
    if (ARG(c, 0)) WR64(ARG(c, 0), (uint64_t)t);
    RET_CDECL64(c, (uint64_t)t);
}
uint32_t g_tm;
void fill_tm(const struct tm* t) {
    if (!g_tm) g_tm = guest_calloc(1, 64);
    int v[9] = {t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst};
    for (int i = 0; i < 9; ++i) WR32(g_tm + 4 * i, (uint32_t)v[i]);
}
void read_tm(uint32_t a, struct tm* t) {
    memset(t, 0, sizeof(*t));
    t->tm_sec = (int)RD32(a); t->tm_min = (int)RD32(a + 4); t->tm_hour = (int)RD32(a + 8); t->tm_mday = (int)RD32(a + 12);
    t->tm_mon = (int)RD32(a + 16); t->tm_year = (int)RD32(a + 20); t->tm_wday = (int)RD32(a + 24); t->tm_yday = (int)RD32(a + 28);
    t->tm_isdst = (int)RD32(a + 32);
}
void s_localtime64(X86* c) {
    time_t t = (time_t)RD64(ARG(c, 0));
    struct tm* tm = localtime(&t);
    if (!tm) { RET_CDECL(c, 0); return; }
    fill_tm(tm);
    RET_CDECL(c, g_tm);
}
void s_gmtime64(X86* c) {
    time_t t = (time_t)RD64(ARG(c, 0));
    struct tm* tm = gmtime(&t);
    if (!tm) { RET_CDECL(c, 0); return; }
    fill_tm(tm);
    RET_CDECL(c, g_tm);
}
void s_mkgmtime64(X86* c) {
    struct tm t;
    read_tm(ARG(c, 0), &t);
#if defined(_WIN32)
    RET_CDECL64(c, (uint64_t)_mkgmtime(&t));
#else
    RET_CDECL64(c, (uint64_t)mktime(&t));
#endif
}
void s_strftime(X86* c) {
    struct tm t;
    read_tm(ARG(c, 3), &t);
    char buf[512];
    size_t n = strftime(buf, sizeof(buf), guest_str(ARG(c, 2)).c_str(), &t);
    guest_write_str(ARG(c, 0), std::string(buf, n), ARG(c, 1));
    RET_CDECL(c, (uint32_t)n);
}

// translate.py turns each direct call to setjmp into the host's (x86_setjmp_at): this import only runs for a call
// through a pointer, which records nothing, so a longjmp to its buffer stops with a FATAL line
void s_setjmp3(X86* c) { RET_CDECL(c, 0); }
void s_longjmp(X86* c) { recomp_longjmp(c, ARG(c, 0), ARG(c, 1)); }

const ShimDef kCrt[] = {
    {"vcruntime140.dll!_setjmp3", s_setjmp3},
    {"vcruntime140.dll!longjmp", s_longjmp},
    {"api-ms-win-crt-stdio-l1-1-0.dll!fopen", s_fopen},
    {"api-ms-win-crt-stdio-l1-1-0.dll!fclose", s_fclose},
    {"api-ms-win-crt-stdio-l1-1-0.dll!fread", s_fread},
    {"api-ms-win-crt-stdio-l1-1-0.dll!fwrite", s_fwrite},
    {"api-ms-win-crt-stdio-l1-1-0.dll!fseek", s_fseek},
    {"api-ms-win-crt-stdio-l1-1-0.dll!fgetpos", s_fgetpos}, {"api-ms-win-crt-stdio-l1-1-0.dll!fsetpos", s_fsetpos},
    {"api-ms-win-crt-stdio-l1-1-0.dll!ftell", s_ftell},
    {"api-ms-win-crt-stdio-l1-1-0.dll!fflush", s_fflush},
    {"api-ms-win-crt-stdio-l1-1-0.dll!_fileno", s_fileno},
    {"api-ms-win-crt-stdio-l1-1-0.dll!_get_osfhandle", s_get_osfhandle},
    {"api-ms-win-crt-stdio-l1-1-0.dll!__acrt_iob_func", s_acrt_iob_func},
    {"api-ms-win-crt-stdio-l1-1-0.dll!_set_fmode", s_set_fmode},
    {"api-ms-win-crt-stdio-l1-1-0.dll!__p__commode", s_p_commode},
    {"api-ms-win-crt-stdio-l1-1-0.dll!__stdio_common_vsprintf", s_vsprintf},
    {"api-ms-win-crt-stdio-l1-1-0.dll!__stdio_common_vsnprintf_s", s_vsnprintf_s},
    {"api-ms-win-crt-stdio-l1-1-0.dll!__stdio_common_vsprintf_s", s_vsprintf_s},
    {"api-ms-win-crt-stdio-l1-1-0.dll!__stdio_common_vfprintf", s_vfprintf},
    {"api-ms-win-crt-stdio-l1-1-0.dll!__stdio_common_vsscanf", s_vsscanf},
    {"api-ms-win-crt-heap-l1-1-0.dll!malloc", s_malloc},
    {"api-ms-win-crt-heap-l1-1-0.dll!free", s_free},
    {"api-ms-win-crt-heap-l1-1-0.dll!realloc", s_realloc},
    {"api-ms-win-crt-heap-l1-1-0.dll!calloc", s_calloc},
    {"api-ms-win-crt-heap-l1-1-0.dll!_callnewh", s_callnewh},
    {"api-ms-win-crt-heap-l1-1-0.dll!_set_new_mode", s_set_new_mode},
    {"vcruntime140.dll!memcpy", s_memcpy},
    {"vcruntime140.dll!memmove", s_memmove},
    {"vcruntime140.dll!memset", s_memset},
    {"vcruntime140.dll!memchr", s_memchr},
    {"vcruntime140.dll!strchr", s_strchr},
    {"vcruntime140.dll!strstr", s_strstr},
    {"api-ms-win-crt-string-l1-1-0.dll!strpbrk", s_strpbrk},
    {"api-ms-win-crt-string-l1-1-0.dll!strncmp", s_strncmp},
    {"api-ms-win-crt-string-l1-1-0.dll!_strnicmp", s_strnicmp},
    {"api-ms-win-crt-string-l1-1-0.dll!strncpy", s_strncpy},
    {"api-ms-win-crt-string-l1-1-0.dll!strcpy_s", s_strcpy_s},
    {"api-ms-win-crt-string-l1-1-0.dll!strncpy_s", s_strncpy_s},
    {"api-ms-win-crt-string-l1-1-0.dll!strcat_s", s_strcat_s},
    {"api-ms-win-crt-string-l1-1-0.dll!_strdup", s_strdup},
    {"api-ms-win-crt-string-l1-1-0.dll!tolower", s_tolower},
    {"api-ms-win-crt-string-l1-1-0.dll!toupper", s_toupper},
    {"api-ms-win-crt-string-l1-1-0.dll!isdigit", s_isdigit},
    {"api-ms-win-crt-string-l1-1-0.dll!isspace", s_isspace},
    {"api-ms-win-crt-string-l1-1-0.dll!ispunct", s_ispunct},
    {"api-ms-win-crt-convert-l1-1-0.dll!atoi", s_atoi},
    {"api-ms-win-crt-convert-l1-1-0.dll!atof", s_atof},
    {"api-ms-win-crt-convert-l1-1-0.dll!strtoull", s_strtoull},
    {"api-ms-win-crt-convert-l1-1-0.dll!mbstowcs_s", s_mbstowcs_s},
    {"api-ms-win-crt-convert-l1-1-0.dll!wcstombs_s", s_wcstombs_s},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_sin_precise", s_sin},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_cos_precise", s_cos},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_acos_precise", s_acos},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_asin_precise", s_asin},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_atan_precise", s_atan},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_exp_precise", s_exp},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_log_precise", s_log},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_log10_precise", s_log10},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_sqrt_precise", s_sqrt},
    {"api-ms-win-crt-math-l1-1-0.dll!_libm_sse2_pow_precise", s_pow},
    {"api-ms-win-crt-math-l1-1-0.dll!_CIatan2", s_CIatan2},
    {"api-ms-win-crt-math-l1-1-0.dll!_CIfmod", s_CIfmod},
    {"api-ms-win-crt-math-l1-1-0.dll!ceil", s_ceil},
    {"api-ms-win-crt-math-l1-1-0.dll!floor", s_floor},
    {"api-ms-win-crt-math-l1-1-0.dll!ldexp", s_ldexp},
    {"api-ms-win-crt-math-l1-1-0.dll!modf", s_modf},
    {"api-ms-win-crt-math-l1-1-0.dll!roundf", s_roundf},
    {"api-ms-win-crt-math-l1-1-0.dll!copysignf", s_copysignf},
    {"api-ms-win-crt-math-l1-1-0.dll!_fdclass", s_fdclass},
    {"api-ms-win-crt-math-l1-1-0.dll!__setusermatherr", s_setusermatherr},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_controlfp_s", s_controlfp_s},
    {"api-ms-win-crt-runtime-l1-1-0.dll!__p___argc", s_p_argc},
    {"api-ms-win-crt-runtime-l1-1-0.dll!__p___argv", s_p_argv},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_configure_narrow_argv", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_initialize_narrow_environment", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_get_initial_narrow_environment", s_get_env},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_initialize_onexit_table", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_register_onexit_function", s_register_onexit},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_crt_atexit", s_crt_atexit},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_initterm", s_initterm},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_initterm_e", s_initterm_e},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_set_app_type", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_seh_filter_exe", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_register_thread_local_exe_atexit_callback", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_c_exit", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_cexit", s_ret0},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_errno", s_errno},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_set_errno", s_set_errno},
    {"api-ms-win-crt-runtime-l1-1-0.dll!exit", s_exit},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_exit", s_exit},
    {"api-ms-win-crt-runtime-l1-1-0.dll!abort", s_abort},
    {"api-ms-win-crt-runtime-l1-1-0.dll!terminate", s_terminate},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_invalid_parameter_noinfo_noreturn", s_invalid_param},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_wassert", s_wassert},
    {"api-ms-win-crt-runtime-l1-1-0.dll!perror", s_perror},
    {"api-ms-win-crt-runtime-l1-1-0.dll!_beginthreadex", s_beginthreadex},
    {"api-ms-win-crt-environment-l1-1-0.dll!getenv", s_getenv},
    {"api-ms-win-crt-filesystem-l1-1-0.dll!_access", s_access},
    {"api-ms-win-crt-filesystem-l1-1-0.dll!remove", s_remove},
    {"api-ms-win-crt-locale-l1-1-0.dll!_configthreadlocale", s_ret0},
    {"api-ms-win-crt-utility-l1-1-0.dll!qsort", s_qsort},
    {"api-ms-win-crt-time-l1-1-0.dll!_time64", s_time64},
    {"api-ms-win-crt-time-l1-1-0.dll!_localtime64", s_localtime64},
    {"api-ms-win-crt-time-l1-1-0.dll!_gmtime64", s_gmtime64},
    {"api-ms-win-crt-time-l1-1-0.dll!_mkgmtime64", s_mkgmtime64},
    {"api-ms-win-crt-time-l1-1-0.dll!strftime", s_strftime},
};
}

void shims_crt_init() {
    // argv: "isaac-ng.exe"; stdin/stdout/stderr get guest handles of their own
    uint32_t name = guest_malloc(16);
    memcpy(G(name), "isaac-ng.exe", 13);
    g_argv = guest_calloc(2, 4);
    WR32(g_argv, name);
    uint32_t argc = guest_calloc(1, 4);
    WR32(argc, 1);
    g_argc = argc;
    uint32_t pargv = guest_calloc(1, 4);
    WR32(pargv, g_argv);
    g_argv = pargv;
    g_envp = guest_calloc(2, 4);
    for (int i = 0; i < 3; ++i) {
        g_stdio[i] = guest_calloc(1, 32);
        g_files[g_stdio[i]] = vf_wrap(i == 0 ? stdin : i == 1 ? stdout : stderr);
    }
}

VFile* crt_host_file(uint32_t g) { return host_file(g); }

// the host stream behind a guest FILE* (hle_vorbis.cpp: the game's decoder reads music through one)
VFile* shims_guest_file(uint32_t guestFile) { return host_file(guestFile); }

void shims_crt_register() { shim_register(kCrt, (int)(sizeof(kCrt) / sizeof(kCrt[0]))); }

void heap_profile_dump() {
    if (!g_heapProfile) return;
    std::map<std::string, std::pair<uint64_t, uint32_t> > sites;
    uint64_t total = 0;
    {
        std::lock_guard<std::mutex> lock(g_liveLock);
        for (std::map<uint32_t, std::pair<std::string, uint32_t> >::iterator it = g_live.begin(); it != g_live.end(); ++it) {
            sites[it->second.first].first += it->second.second;
            ++sites[it->second.first].second;
            total += it->second.second;
        }
    }
    std::vector<std::pair<uint64_t, std::string> > rows;
    for (std::map<std::string, std::pair<uint64_t, uint32_t> >::iterator it = sites.begin(); it != sites.end(); ++it)
        rows.push_back(std::make_pair(it->second.first, it->first + " x" + std::to_string(it->second.second)));
    std::sort(rows.rbegin(), rows.rend());
    FILE* f = fopen("build/recomp/heap_profile.txt", "w");
    if (!f) return;
    fprintf(f, "live %llu KB in %u blocks, heap %u MB\n", (unsigned long long)(total >> 10), (unsigned)g_live.size(),
            guest_heap_used() >> 20);
    for (size_t i = 0; i < rows.size() && i < 80; ++i)
        fprintf(f, "%9llu KB  %s\n", (unsigned long long)(rows[i].first >> 10), rows[i].second.c_str());
    fclose(f);
    recomp_log("heap profile written");
}

// "start-up files": the main thread's freads and fopens so far with the host time in them, then counting stops
void crt_start_files(char* out, size_t size) {
    g_startFiles = false;
    snprintf(out, size, "%llu freads (%.0f ms in them), %llu fopens (%.0f ms)", (unsigned long long)g_startFreads,
             g_startFreadMs, (unsigned long long)g_startFopens, g_startFopenMs);
}

// ---- the game's allocator and uniform lookup on the host (translate.py HOST; the helpers above)
// F_a8c750: mode cl, the alignment edx, the size as two words on the stack, then the block (plain ret)
extern "C" int hle_game_alloc(X86* c) {
    if (!game_alloc_host()) return 0;
    main_chores(c);
    const uint32_t esp = c->r[4];
    switch (c->r[1] & 0xff) {
    case 0: {
        if (RD32(esp + 8)) return 0;                // a size past 32 bits: the game's code refuses it
        uint32_t p = game_alloc(c, RD32(esp + 4), c->r[2]);
        if (!p) return 0;
        c->r[0] = p;
        break;
    }
    case 1:
        game_free(RD32(esp + 12));
        c->r[0] = 0;
        break;
    default:
        return 0;
    }
    c->r[4] = esp + 4;
    return 1;
}
// operator new (F_a30a30: the size on the stack, plain ret)
extern "C" int hle_game_new(X86* c) {
    if (!game_alloc_host()) return 0;
    main_chores(c);
    const uint32_t esp = c->r[4];
    uint32_t p = game_alloc(c, RD32(esp + 4), 8);
    if (!p) return 0;
    c->r[0] = p;
    c->r[4] = esp + 4;
    return 1;
}
// operator delete (F_a30a70: the block on the stack; F_b18109: the block and its size; plain ret)
extern "C" int hle_game_delete(X86* c) {
    if (!game_alloc_host()) return 0;
    main_chores(c);
    const uint32_t esp = c->r[4];
    game_free(RD32(esp + 4));
    c->r[0] = 0;
    c->r[4] = esp + 4;
    return 1;
}

// A shader's uniform found by name (F_a36980, this ecx, the name on the stack and a word unused, ret 8): its entries
// are 24 bytes from this+0x38 to this+0x3C, a name pointer first and a word that must be 1; the entry, or 0. The game
// sets each draw's uniforms by name (Colorize, ColorOffset, TextureSize...): ~2,300 lookups a busy room's frame,
// each comparing names a byte at a time in translated code.
namespace {
uint32_t uniform_find(uint32_t self, uint32_t name) {
    const uint32_t begin = RD32(self + 0x38), end = RD32(self + 0x3c);
    const int32_t n = (int32_t)(end - begin) / 24;
    if (name >= g_mem_size) return 0;
    for (int32_t i = 0; i < n; ++i) {
        const uint32_t e = begin + 24u * (uint32_t)i, key = RD32(e);
        if (key < g_mem_size && !strcmp((const char*)g_mem + key, (const char*)g_mem + name) && RD32(e + 4) == 1)
            return e;
    }
    return 0;
}

// a uniform value's bytes by its type (F_a36460's table at 0xA36750; 0: a type it reports as unknown)
uint32_t uniform_value_size(uint32_t type) {
    switch (type) {
    case 8: case 12: case 16: return 4;
    case 9: case 13: case 17: return 8;
    case 10: case 14: case 18: return 12;
    case 11: case 15: case 19: case 20: return 16;
    case 21: case 23: return 24;
    case 22: case 26: return 32;
    case 24: return 36;
    case 25: case 27: return 48;
    case 28: return 64;
    default: return 0;
    }
}
}  // namespace

extern "C" int hle_uniform_find(X86* c) {
    const uint32_t self = c->r[1], esp = c->r[4], name = RD32(esp + 4);
    c->r[0] = uniform_find(self, name);
    c->r[4] = esp + 12;
    return 1;
}

// A shader's uniform set (F_a36460, this ecx, the name, the value's type, a pointer to the value, a word; ret 0x10):
// ~550 calls a frame in a plain room, ~1,800 in Dross's largest and ~3,500 in Hush's fight (PC counts, console boot
// 46's slow rooms), each a translated function with an exception frame around the lookup. Each uniform keeps the
// values set since the last draw (a vector of copies at the entry's +0xC); a value equal to the last one is dropped,
// a new one is copied (F_a30a50, the game's allocator) and pushed, and the program's index vector (this+0x44) is
// rebuilt with each uniform's last index. Done here when the uniform exists, its type is known and both vectors have
// room; otherwise the game's code (it creates the uniform, grows the vectors, logs an unknown type).
namespace {
// ISAAC360_SPRITE_HOOK_CHECK=1 (as the quad transforms, shims_rplus.cpp): the game's code runs, then its uniform's value
// count, last value and the index vector are compared with what the host would have left
const bool g_uniformCheck = getenv("ISAAC360_SPRITE_HOOK_CHECK") && atoi(getenv("ISAAC360_SPRITE_HOOK_CHECK")) != 0;
bool g_uniformInCheck = false;
uint64_t g_uniformChecked = 0, g_uniformDiffer = 0;

void uniform_check(X86* c, uint32_t self, uint32_t esp, uint32_t entry, uint32_t value, uint32_t size, bool same) {
    const uint32_t countBefore = (RD32(entry + 0x10) - RD32(entry + 0xc)) / 4;
    const uint32_t args[4] = {RD32(esp + 4), RD32(esp + 8), RD32(esp + 12), RD32(esp + 16)};
    c->r[4] = esp - 64;
    c->r[1] = self;
    g_uniformInCheck = true;
    guest_call(c, 0xa36460, 4, args, true);
    g_uniformInCheck = false;
    ++g_uniformChecked;
    const uint32_t vb = RD32(entry + 0xc), ve = RD32(entry + 0x10), count = (ve - vb) / 4;
    const char* wrong = 0;
    if (count != countBefore + (same ? 0 : 1)) wrong = "the value count";
    else if (!same && memcmp(g_mem + RD32(ve - 4), g_mem + value, size)) wrong = "the new value";
    else if (!same) {
        const uint32_t eb = RD32(self + 0x38), ib = RD32(self + 0x44);
        const int32_t n = (int32_t)(RD32(self + 0x3c) - eb) / 24;
        if ((int32_t)((RD32(self + 0x48) - ib) / 4) != n) wrong = "the index vector's size";
        for (int32_t i = 0; i < n && !wrong; ++i) {
            const uint32_t e = eb + 24u * (uint32_t)i;
            if (RD32(ib + 4u * (uint32_t)i) != (uint32_t)(((int32_t)(RD32(e + 0x10) - RD32(e + 0xc)) >> 2) - 1))
                wrong = "an index";
        }
    }
    if (wrong && ++g_uniformDiffer <= 20)
        recomp_log("sprite hook check: SetUniform %s (%s value): %s differs", (const char*)g_mem + RD32(entry),
                   same ? "an equal" : "a new", wrong);
    if ((g_uniformChecked & (g_uniformChecked - 1)) == 0 && g_uniformChecked >= 1024)
        recomp_log("sprite hook check: %llu uniform sets compared, %llu differ", (unsigned long long)g_uniformChecked,
                   (unsigned long long)g_uniformDiffer);
}
}  // namespace

extern "C" int hle_uniform_set(X86* c) {
    if (!game_alloc_host() || g_uniformInCheck) return 0;
    const uint32_t self = c->r[1], esp = c->r[4], name = RD32(esp + 4), type = RD32(esp + 8), value = RD32(esp + 12);
    const uint32_t entry = uniform_find(self, name), size = uniform_value_size(type);
    if (!entry || !size || value >= g_mem_size || size > g_mem_size - value) return 0;
    const uint32_t vb = RD32(entry + 0xc), ve = RD32(entry + 0x10);
    bool same = false;
    if (vb != ve) {
        const uint32_t last = RD32(ve - 4);
        same = last < g_mem_size && size <= g_mem_size - last && !memcmp(g_mem + last, g_mem + value, size);
    }
    if (g_uniformCheck) {
        uniform_check(c, self, esp, entry, value, size, same);
        c->r[4] = esp + 20;
        return 1;
    }
    if (!same) {
        const uint32_t eb = RD32(self + 0x38), ib = RD32(self + 0x44);
        const int32_t n = (int32_t)(RD32(self + 0x3c) - eb) / 24;
        if (ve == RD32(entry + 0x14) || n < 0 || (RD32(self + 0x4c) - ib) / 4 < (uint32_t)n) return 0;
        main_chores(c);
        const uint32_t copy = game_alloc(c, size, 8);
        if (!copy) return 0;
        memcpy(g_mem + copy, g_mem + value, size);
        WR32(ve, copy);
        WR32(entry + 0x10, ve + 4);
        for (int32_t i = 0; i < n; ++i) {
            const uint32_t e = eb + 24u * (uint32_t)i;
            WR32(ib + 4u * (uint32_t)i, (uint32_t)(((int32_t)(RD32(e + 0x10) - RD32(e + 0xc)) >> 2) - 1));
        }
        WR32(self + 0x48, ib + 4u * (uint32_t)n);
    }
    c->r[4] = esp + 20;                             // the return address and four words
    return 1;
}
