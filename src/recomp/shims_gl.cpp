// OpenGL for the recompiled game (docs/RECOMP_PLAN.md, phase 3). The game loads every entry point by name
// (glad-style: GL 1.1 through GetProcAddress on opengl32.dll, the rest through wglGetProcAddress). Each name gets
// a thunk: implemented ones run the GL state machine here (drawn through the shared Vulkan renderer), the rest
// stop with their name the first time the game calls them, so the set grows with what the game really uses.
#include "runtime.h"
void crt_start_files(char* out, size_t size);  // shims_crt.cpp
#include "game_addrs.h"
#include "gl_vk.h"
#include "guest_lock.h"
#include "vfile.h"
#include <atomic>
#include <chrono>
#include <ctype.h>
#include <map>
#include <mutex>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <thread>
#include <vector>

bool gl_create_context();

namespace {
std::map<std::string, ShimFn> g_gl;
std::map<std::string, uint32_t> g_glThunks;
uint32_t g_frames = 0;

void gl_trap(X86* c) { recomp_fatal(c, "GL function %s is not implemented", current_thunk_name()); }

// strings handed to the game live in guest memory
uint32_t guest_const_str(const char* s) {
    static std::map<std::string, uint32_t> cache;
    std::map<std::string, uint32_t>::iterator it = cache.find(s);
    if (it != cache.end()) return it->second;
    uint32_t p = guest_malloc((uint32_t)strlen(s) + 1);
    memcpy(G(p), s, strlen(s) + 1);
    cache[s] = p;
    return p;
}

enum { GL_VENDOR = 0x1F00, GL_RENDERER = 0x1F01, GL_VERSION = 0x1F02, GL_EXTENSIONS = 0x1F03, GL_SHADING_LANGUAGE_VERSION = 0x8B8C };

void glGetString_(X86* c) {
    uint32_t name = ARG(c, 0);
    const char* s = name == GL_VENDOR ? "isaac360" : name == GL_RENDERER ? "vulkan4xenon" : name == GL_VERSION ? "2.1"
                  : name == GL_SHADING_LANGUAGE_VERSION ? "1.20" : name == GL_EXTENSIONS ? "GL_ARB_framebuffer_object GL_EXT_framebuffer_object" : "";
    RET_STD(c, 1, guest_const_str(s));
}
void glGetError_(X86* c) { RET_STD(c, 0, 0); }

// WGL extensions the game looks up through wglGetProcAddress
void wglCreateContextAttribsARB_(X86* c) { RET_STD(c, 3, gl_create_context() ? 0x00030030 : 0); }
void wglSwapIntervalEXT_(X86* c) { RET_STD(c, 1, 1); }
void wglGetSwapIntervalEXT_(X86* c) { RET_STD(c, 0, 1); }
void wglGetExtensionsString_(X86* c) {
    RET_STD(c, 0, guest_const_str("WGL_ARB_create_context WGL_ARB_pixel_format WGL_EXT_swap_control"));
}
void wglGetExtensionsStringARB_(X86* c) {
    RET_STD(c, 1, guest_const_str("WGL_ARB_create_context WGL_ARB_pixel_format WGL_EXT_swap_control"));
}
// wglGetPixelFormatAttribivARB(hdc, format, layer, n, attributes*, values*): one RGBA8/D24S8 double-buffered format
uint32_t pixel_attribute(uint32_t a) {
    switch (a) {
    case 0x2000: return 1;                 // WGL_NUMBER_PIXEL_FORMATS_ARB
    case 0x2001: case 0x2010: case 0x2011: return 1;   // DRAW_TO_WINDOW, SUPPORT_OPENGL, DOUBLE_BUFFER
    case 0x2003: return 0x2027;            // WGL_ACCELERATION_ARB = WGL_FULL_ACCELERATION_ARB
    case 0x2013: return 0x202B;            // WGL_PIXEL_TYPE_ARB = WGL_TYPE_RGBA_ARB
    case 0x2014: return 32;                // WGL_COLOR_BITS_ARB
    case 0x2015: case 0x2017: case 0x2019: case 0x201B: return 8;   // RED/GREEN/BLUE/ALPHA_BITS
    case 0x2016: return 16;                // RED_SHIFT
    case 0x2018: return 8;                 // GREEN_SHIFT
    case 0x201C: return 24;                // ALPHA_SHIFT
    case 0x2022: return 24;                // WGL_DEPTH_BITS_ARB
    case 0x2023: return 8;                 // WGL_STENCIL_BITS_ARB
    default: return 0;                     // stereo, accum, aux, samples, sRGB...
    }
}
void wglGetPixelFormatAttribivARB_(X86* c) {
    uint32_t n = ARG(c, 3), attrs = ARG(c, 4), out = ARG(c, 5);
    for (uint32_t i = 0; i < n; ++i) WR32(out + 4 * i, pixel_attribute(RD32(attrs + 4 * i)));
    RET_STD(c, 6, 1);
}
void wglGetPixelFormatAttribfvARB_(X86* c) {
    uint32_t n = ARG(c, 3), attrs = ARG(c, 4), out = ARG(c, 5);
    for (uint32_t i = 0; i < n; ++i) WRF(out + 4 * i, (float)pixel_attribute(RD32(attrs + 4 * i)));
    RET_STD(c, 6, 1);
}
// wglChoosePixelFormatARB(hdc, iattribs, fattribs, max, formats*, count*)
void wglChoosePixelFormatARB_(X86* c) {
    if (ARG(c, 3) && ARG(c, 4)) WR32(ARG(c, 4), 1);
    if (ARG(c, 5)) WR32(ARG(c, 5), 1);
    RET_STD(c, 6, 1);
}
}


#if defined(_WIN32)
ShimFn gl_pt_shim(const std::string& name);
bool gl_pt_create_context();
void gl_pt_make_current();
void gl_pt_present();
#endif

// ISAAC360_TRACE_GL=1: count the GL calls the game makes (written to build/recomp/gl_calls.txt at each 600th frame)
// and the distinct values of the arguments that are not pointers (build/recomp/gl_args.txt), "-" skipping one
std::map<std::string, ShimFn> g_glReal;
std::map<std::string, uint64_t> g_glCounts;
std::map<std::string, std::set<std::string> > g_glArgs;
const char* gl_arg_mask(const std::string& n) {
    static std::map<std::string, const char*> masks;
    if (masks.empty()) {
        masks["glEnable"] = "x"; masks["glDisable"] = "x"; masks["glGetIntegerv"] = "x"; masks["glGetFloatv"] = "x";
        masks["glTexImage2D"] = "xxxdddxx-"; masks["glTexSubImage2D"] = "xxddddxx-"; masks["glTexParameteri"] = "xxx";
        masks["glReadPixels"] = "ddddxx-"; masks["glDrawElements"] = "xdx-"; masks["glDrawArrays"] = "xdd";
        masks["glVertexAttribPointer"] = "ddxdd-"; masks["glBlendFuncSeparate"] = "xxxx"; masks["glBlendFunc"] = "xx";
        masks["glCullFace"] = "x"; masks["glClear"] = "x"; masks["glBindFramebuffer"] = "xd"; masks["glFrontFace"] = "x";
        masks["glFramebufferTexture2D"] = "xxxdd"; masks["glRenderbufferStorage"] = "xxdd"; masks["glViewport"] = "dddd";
        masks["glGetRenderbufferParameteriv"] = "xx-"; masks["glAlphaFunc"] = "xf"; masks["glClampColorARB"] = "xx";
        masks["glDepthFunc"] = "x"; masks["glGetStringi"] = "xd"; masks["glGetString"] = "x"; masks["glActiveTexture"] = "x";
        masks["glFramebufferRenderbuffer"] = "xxxd"; masks["glCheckFramebufferStatus"] = "x"; masks["glClearColor"] = "ffff";
        masks["glGetProgramiv"] = "-x-"; masks["glGetShaderiv"] = "-x-"; masks["glCreateShader"] = "x"; masks["glClearDepth"] = "-";
        masks["glUniformMatrix4fv"] = "ddd-"; masks["glUniform1i"] = "dd"; masks["glBindRenderbuffer"] = "xd";
        masks["glBindTexture"] = "x-"; masks["glScissor"] = "dddd"; masks["glColorMask"] = "xxxx"; masks["glPixelStorei"] = "xd";
    }
    std::map<std::string, const char*>::iterator it = masks.find(n);
    return it == masks.end() ? "" : it->second;
}
void gl_counting(X86* c) {
    std::string n = current_thunk_name();
    ++g_glCounts[n];
    const char* m = gl_arg_mask(n);
    if (*m) {
        std::string s;
        char b[32];
        for (int i = 0; m[i]; ++i) {
            uint32_t v = ARG(c, i);
            float fv;
            memcpy(&fv, &v, 4);
            if (m[i] == 'x') sprintf(b, " 0x%x", v);
            else if (m[i] == 'd') sprintf(b, " %d", (int)v);
            else if (m[i] == 'f') sprintf(b, " %g", fv);
            else strcpy(b, " -");
            s += b;
        }
        std::set<std::string>& seen = g_glArgs[n];
        if (seen.size() < 64) seen.insert(s);
    }
    g_glReal[n](c);
}
void gl_write_counts() {
    FILE* f = fopen("build/recomp/gl_calls.txt", "w");
    if (!f) return;
    for (std::map<std::string, uint64_t>::iterator it = g_glCounts.begin(); it != g_glCounts.end(); ++it)
        fprintf(f, "%10llu %s\n", (unsigned long long)it->second, it->first.c_str());
    fclose(f);
    f = fopen("build/recomp/gl_args.txt", "w");
    if (!f) return;
    for (std::map<std::string, std::set<std::string> >::iterator it = g_glArgs.begin(); it != g_glArgs.end(); ++it)
        for (std::set<std::string>::iterator s = it->second.begin(); s != it->second.end(); ++s)
            fprintf(f, "%s%s\n", it->first.c_str(), s->c_str());
    fclose(f);
}

uint32_t gl_get_proc(const std::string& name) {
    std::map<std::string, uint32_t>::iterator t = g_glThunks.find(name);
    if (t != g_glThunks.end()) return t->second;
    std::map<std::string, ShimFn>::iterator it = g_gl.find(name);
    ShimFn fn = it != g_gl.end() ? it->second : gl_trap;
    if (gl_vk_enabled()) {
        if (ShimFn vk = gl_vk_shim(name)) fn = vk;      // the console's renderer (ISAAC360_GL=vk on the PC)
    }
#if defined(_WIN32)
    else if (ShimFn pt = gl_pt_shim(name)) fn = pt;     // the host driver (validation path)
#endif
    static bool count = getenv("ISAAC360_TRACE_GL") != 0;
    if (count && fn != gl_trap) {
        g_glReal[name] = fn;
        fn = gl_counting;
    }
    uint32_t a = thunk_for(fn, name.c_str());
    g_glThunks[name] = a;
    return a;
}

uint32_t gl_frame_count() { return g_frames; }
void hle_archive_streams(uint32_t* now, uint32_t* most);   // hle_archive.cpp
double hle_vorbis_main_wait_ms();                          // hle_vorbis.cpp
uint64_t shims_job_idle_waits();                            // shims_kernel32.cpp
uint64_t shims_main_clock_reads();                          // shims_kernel32.cpp
uint32_t (*g_hostFreeMemory)() = 0;                // the console's free memory in bytes (host_xsdk.cpp), for the log
void (*g_hostAllocSites)(void (*line)(const char*), const char* when, int last) = 0;  // the console's newlib sites (big_alloc.c)
uint32_t (*g_hostHeapBytes)() = 0;                 // the console's C heap and big blocks (host_xsdk.cpp)
// the host heap's parts (host_xsdk.cpp): newlib's arena, the bytes in use in it, the big blocks beside it
void (*g_hostHeapParts)(uint32_t* arena, uint32_t* inUse, uint32_t* big, uint32_t* fallbacks,
                        uint32_t* fallbackBytes) = 0;
uint64_t al_sfx_bytes();                           // shims_al.cpp
// the console's emergency reserve (host_xsdk.cpp): given to an allocation that finds no memory, taken again at the GL
// layer's safe points (gl_vk.cpp check_free_memory), the times it was given
bool (*g_hostReserveRelease)() = 0;
int (*g_hostReserveTake)() = 0;
uint32_t (*g_hostReserveUses)() = 0;
// the lowest free memory seen since the last frame line (the GL layer's checks, the console's watchdog every 100 ms)
static std::atomic<uint32_t> g_freeLowest(~0u);
void gl_note_free_memory(uint32_t bytes) {
    uint32_t low = g_freeLowest.load();
    while (bytes < low && !g_freeLowest.compare_exchange_weak(low, bytes)) {
    }
}
// A quit the platform asked for (the console's Back + Start) happens here, at a frame's end with the GPU idle: the
// game thread never presents into a display that is closing (host_xsdk.cpp)
std::atomic<bool> g_quitRequested(false);
void (*g_hostQuit)() = 0;
// Before every end of the title (the game's exit(), Back + Start, the watchdog's end, a fatal stop): what the platform
// hands back first (host_xsdk.cpp BeforeExit: the audio client, the GPU's work)
void (*g_hostBeforeExit)() = 0;
void host_before_exit() {
    static bool done = false;
    if (done || !g_hostBeforeExit) return;
    done = true;
    g_hostBeforeExit();
}
static void log_line(const char* s) { recomp_log("%s", s); }

bool gl_create_context() {
    if (gl_vk_enabled()) return gl_vk_create_context();
#if defined(_WIN32)
    return gl_pt_create_context();
#else
    return true;
#endif
}
void gl_make_current() {
#if defined(_WIN32)
    if (!gl_vk_enabled()) gl_pt_make_current();
#endif
}

static void write_bmp(const std::string& path, const std::vector<uint8_t>& px, int w, int h) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    // the drive's requests in 256 KB, not newlib's 1 KB: a 2 MB picture held the drive ~1 s on the console, and the game
    // thread's file opens behind it (console boot 61: the targeted test's boss-room pictures, a 2.5 s present and a
    // 0.5 s spawn after it, each Continue)
    setvbuf(f, 0, _IOFBF, 256 << 10);
    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    uint32_t size = 54 + (uint32_t)px.size();
    hdr[0] = 'B';
    hdr[1] = 'M';
    for (int i = 0; i < 4; ++i) {                    // little-endian fields on every host
        hdr[2 + i] = (uint8_t)(size >> (8 * i));
        hdr[18 + i] = (uint8_t)((uint32_t)w >> (8 * i));
        hdr[22 + i] = (uint8_t)((uint32_t)h >> (8 * i));   // bottom-up rows, as GL keeps them
    }
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[26] = 1;
    hdr[28] = 32;
    fwrite(hdr, 1, 54, f);
    fwrite(&px[0], 1, px.size(), f);
    fclose(f);
    recomp_log("screenshot %s", path.c_str());
}

// a test script's "shot: <name>" (Lua, shims_crt.cpp): the next frame shown to <out>/shot_<name>.bmp, so two runs of one
// script are compared at the same moment of the game whatever their frame numbers. The file is written on an "io"
// thread (a 2 MB BMP held the console's frame 0.5-2.9 s when written in place, boot 44's effect shots), one at a time:
// a shot asked for while one is still being written is skipped (logged)
static std::string g_namedShot;
// "shot: video" arms a shot for the next video, 3 s after the game logs that it creates it (a script's Lua does not run
// during a cutscene): gl_video_created (shims_crt.cpp) starts the count
static bool g_videoShotArmed = false;
static uint32_t g_videoShotFrames = 0;
void gl_video_created() {
    if (!g_videoShotArmed) return;
    g_videoShotArmed = false;
    g_videoShotFrames = 180;
}
struct ShotWrite {
    std::string path;
    std::vector<uint8_t> px;
    int w, h;
};
static std::atomic<bool> g_shotWriting(false);
static void shot_writer(void* arg) {
    ShotWrite* s = (ShotWrite*)arg;
    write_bmp(s->path, s->px, s->w, s->h);
    delete s;
    g_shotWriting.store(false);
}
static void write_bmp_later(const std::string& path, std::vector<uint8_t>& px, int w, int h) {
    if (g_shotWriting.exchange(true)) {
        recomp_log("screenshot %s skipped: the last one is still being written", path.c_str());
        return;
    }
    ShotWrite* s = new ShotWrite;
    s->path = path;
    s->px.swap(px);
    s->w = w;
    s->h = h;
    if (!host_thread_start(shot_writer, s, 64u << 10, "io")) {
        write_bmp(s->path, s->px, s->w, s->h);
        delete s;
        g_shotWriting.store(false);
    }
}
void gl_shot_named(const char* name) {
    g_namedShot.clear();
    for (const char* p = name; *p && *p != '\n' && *p != '\r' && g_namedShot.size() < 40; ++p)
        g_namedShot += isalnum((unsigned char)*p) ? *p : '_';
    if (g_namedShot == "video") {
        g_videoShotArmed = true;
        g_namedShot.clear();
    }
}

// ISAAC360_SHOTS="frame,frame,..." on the Vulkan path: the default framebuffer to <out>/shot_N.bmp, and with
// ISAAC360_SHOT_TARGETS each texture the game renders to as shot_N_tex<name>.bmp (recomp_out_dir)
void gl_vk_shot(uint32_t frame) {
    static std::set<uint32_t> shots;
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        for (const char* p = getenv("ISAAC360_SHOTS"); p && *p;) {
            shots.insert((uint32_t)atoi(p));
            while (*p && *p != ',') ++p;
            if (*p == ',') ++p;
        }
    }
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    char name[96];
    // ISAAC360_EFFECT_SHOTS (gl_vk.cpp effects_frame): an effect's picture a few frames into it
    if (const char* effect = gl_vk_take_effect_shot()) {
        if (gl_vk_read_frame(px, w, h)) {
            snprintf(name, sizeof(name), "/effect_%05u_%s.bmp", frame, effect);
            write_bmp(recomp_out_dir() + name, px, w, h);
        }
    }
    if (g_videoShotFrames && --g_videoShotFrames == 0) g_namedShot = "video";
    if (!g_namedShot.empty()) {
        if (gl_vk_read_frame(px, w, h)) write_bmp_later(recomp_out_dir() + "/shot_" + g_namedShot + ".bmp", px, w, h);
        // ISAAC360_SHOT_TARGETS=rooms: the room's 1024x512 targets too (its walls and floor, drawn once at its load:
        // console boots 47-55 lost a room's top wall after some Continues)
        static const bool rooms = getenv("ISAAC360_SHOT_TARGETS") && !strcmp(getenv("ISAAC360_SHOT_TARGETS"), "rooms");
        if (rooms) {
            std::vector<uint32_t> names = gl_vk_targets(1024, 512);
            for (size_t i = 0; i < names.size(); ++i) {
                std::vector<uint8_t> tp;
                int tw = 0, th = 0;
                if (gl_vk_read_texture(names[i], tp, tw, th) && tw == 1024 && th == 512) {
                    char suffix[32];
                    snprintf(suffix, sizeof(suffix), "_tex%u.bmp", names[i]);
                    write_bmp_later(recomp_out_dir() + "/shot_" + g_namedShot + suffix, tp, tw, th);
                }
            }
        }
        g_namedShot.clear();
    }
    if (!shots.count(frame)) return;
    if (gl_vk_read_frame(px, w, h)) {
        sprintf(name, "/shot_%05u.bmp", frame);
        write_bmp(recomp_out_dir() + name, px, w, h);
    }
    static bool targets = getenv("ISAAC360_SHOT_TARGETS") != 0;
    if (!targets) return;
    std::vector<uint32_t> names = gl_vk_targets();
    for (size_t i = 0; i < names.size(); ++i)
        if (gl_vk_read_texture(names[i], px, w, h)) {
            sprintf(name, "/shot_%05u_tex%u.bmp", frame, names[i]);
            write_bmp(recomp_out_dir() + name, px, w, h);
        }
}

void heap_profile_dump();                           // shims_crt.cpp

// Frame times for the log, each 600 frames: the game's part (from one present's end to the next one's start) and the
// present's (recording the frame's end, submitting, waiting for a free frame and the display), with what the GL layer
// waited for in them (the display, a frame's GPU work, read-backs)
struct FrameTimes {
    double game, present, frame, gameMax, presentMax, frameMax, slept;   // slept: the game's own Sleep calls
    uint32_t frames, over17, over34, slowLogged;
    GlVkWork work;                                  // at the block's start
};
static FrameTimes g_times;
typedef std::chrono::steady_clock Clock;

static void log_times() {
    FrameTimes& t = g_times;
    if (!t.frames) return;
    GlVkWork w;
    memset(&w, 0, sizeof(w));
    if (gl_vk_enabled()) gl_vk_work(&w);
    // the GPU's own work a frame (gl_vk.cpp's time stamps), the number to compare between builds whatever was played
    char gpu[96] = "";
    uint32_t timed = w.gpuFrames - t.work.gpuFrames;
    double gpuMax = gl_vk_enabled() ? gl_vk_gpu_max_reset() : 0;
    if (timed)
        snprintf(gpu, sizeof(gpu), "; the GPU's work %.1f ms a frame (max %.1f, %u frames timed)",
                 (w.gpuMs - t.work.gpuMs) / timed, gpuMax, timed);
    // the main thread's waits for the music decoder (core 1), and the job worker's idle waits (shims_kernel32.cpp)
    // and the main thread's clock reads a frame (the game's frame limiter spins on QueryPerformanceCounter)
    static double lastMusic = 0;
    static uint64_t lastIdle = 0, lastClock = 0;
    double music = hle_vorbis_main_wait_ms();
    uint64_t idle = shims_job_idle_waits(), clock = shims_main_clock_reads();
    recomp_log("time: frame %.1f ms (max %.1f), game %.1f (max %.1f; %.1f of it the game's sleeps, %.2f music waits, "
               "%.0f clock reads), present %.1f (max %.1f); %u of %u frames over "
               "17 ms, %u over 34; waited for the display %.1f, the GPU %.1f, read-backs %.1f ms a frame%s; job worker "
               "idle waits %llu",
               t.frame / t.frames, t.frameMax, t.game / t.frames, t.gameMax, t.slept / t.frames,
               (music - lastMusic) / t.frames, (double)(clock - lastClock) / t.frames, t.present / t.frames, t.presentMax,
               t.over17, t.frames, t.over34, (w.waitAcquire - t.work.waitAcquire) / t.frames,
               (w.waitFence - t.work.waitFence) / t.frames, (w.waitIdle - t.work.waitIdle) / t.frames, gpu,
               (unsigned long long)(idle - lastIdle));
    lastMusic = music;
    lastIdle = idle;
    lastClock = clock;
    static bool profiling = getenv("ISAAC360_PROFILE") != 0;
    if (profiling && gl_vk_enabled()) gl_vk_gpu_trace_next();
    memset(&t, 0, sizeof(t));
    t.work = w;
}

// the game's own load time totals (ms, by its timeGetTime), 0 where this build's are not known (game_addrs.h)
static uint32_t anm2_total() { return game::kAnm2Total ? RD32(game::kAnm2Total) : 0; }
static uint32_t spawn_total() { return game::kSpawnTotal ? RD32(game::kSpawnTotal) : 0; }

// Each room the game enters (its log line, shims_crt.cpp) gets a line when the game leaves it: its first 30 frames
// (the door's or load's cost) apart from the rest, whose times, slow frames and GPU work are a room's steady cost to
// compare between builds. With ISAAC360_PROFILE the room's 60th steady frame gets a gpu trace (its draws one by one);
// ISAAC360_PROFILE=room logs the samples of rooms held 240 frames or more there.
struct RoomTimes {
    std::string name, counts;                       // counts: its 60th frame after the first 30's
    uint32_t frames, entryFrames, over17, over34;
    double entry, entryMax, game, present, frameMax, slept;
    GlVkWork work;                                  // after the first 30 frames
    GuestHeapStats heap;
    uint64_t enters;                                // the main thread's critical sections, after the first 30 frames
    uint64_t imageHits, imageMisses;                // hle_image.cpp's counts as the room began
    uint32_t traced;                                // the frame given a gpu trace (0: none)
    uint32_t anm2, spawn;                           // the game's ANM2 loading and spawn totals (ms) as it began,
                                                    // then their growth over the first 30 frames
};
static RoomTimes g_room;
static std::mutex g_roomLock;
static std::string g_roomNext;
static std::atomic<bool> g_roomPending(false);
static const uint32_t kRoomEntryFrames = 30;

void gl_room_entered(const char* name) {
    std::string s = name;
    if (!s.compare(0, 5, "Room ")) s.erase(0, 5);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    std::lock_guard<std::mutex> lock(g_roomLock);
    g_roomNext = s;
    g_roomPending = true;
}

static void log_room() {
    RoomTimes& r = g_room;
    if (r.name.empty()) return;
    char steady[1024] = "";
    if (r.frames) {
        GlVkWork w;
        memset(&w, 0, sizeof(w));
        if (gl_vk_enabled()) gl_vk_work(&w);
        uint32_t timed = w.gpuFrames - r.work.gpuFrames;
        GuestHeapStats h;
        guest_heap_stats(&h);
        uint64_t big = h.big - r.heap.big;
        char trace[48] = "";
        if (r.traced) snprintf(trace, sizeof(trace), ", gpu trace of frame %u", r.traced);
        snprintf(steady, sizeof(steady), "; then %u frames: game %.1f ms (%.1f of it the game's sleeps), present %.1f "
                 "(frame max %.1f), %u over 17 ms, %u over 34; the GPU's work %.1f ms a frame (%u timed%s); %s; %.1f "
                 "read-backs (%.2f waited), %.1f ms waiting for the GPU mid-frame, %.0f critical sections, %.0f "
                 "allocations a frame (%.1f over 2 KB, %.0f free runs looked at each)", r.frames, r.game / r.frames, r.slept / r.frames, r.present / r.frames, r.frameMax,
                 r.over17, r.over34, timed ? (w.gpuMs - r.work.gpuMs) / timed : 0.0, timed, trace, r.counts.c_str(),
                 (double)(w.readPixels - r.work.readPixels) / r.frames,
                 (double)(w.readPixelsWaited - r.work.readPixelsWaited) / r.frames,
                 (w.waitIdle - r.work.waitIdle) / r.frames,
                 (double)(shims_main_lock_enters() - r.enters) / r.frames, (double)(h.allocs - r.heap.allocs) / r.frames,
                 (double)big / r.frames, big ? (double)(h.scanned - r.heap.scanned) / big : 0.0);
    }
    uint64_t hits, misses, hitBytes;
    size_t cached;
    hle_image_stats(&hits, &misses, &hitBytes, &cached);
    recomp_log("room %s: first %u frames %.0f ms (slowest %.1f; the game's ANM2 loading %u ms, entity spawns %u ms), "
               "%llu images decoded and %llu from the cache (%u MB held)%s", r.name.c_str(), r.entryFrames, r.entry,
               r.entryMax, r.entryFrames == kRoomEntryFrames ? r.anm2 : anm2_total() - r.anm2,
               r.entryFrames == kRoomEntryFrames ? r.spawn : spawn_total() - r.spawn,
               (unsigned long long)(misses - r.imageMisses), (unsigned long long)(hits - r.imageHits),
               (unsigned)(cached >> 20), steady);
    if (recomp_profile_by_room() && r.frames >= 240) recomp_profile_dump(log_line);
}

// Audit scripts (scratch Lua run through every card, pill and active item) log "audit: <what>" before each thing
// they do: the frames until the next mark get a line with the game's work (its sleeps left out) and the GPU's, the
// average and the worst frame, to find effects that cost far more than a room's usual frame.
// With ISAAC360_FILL_STATS the line also gives the pixels the frames' draws covered (gl_vk.cpp add_fill), in
// millions: sprites with their effects, sprites drawn plain, everything else; average and the worst frame's sprites.
struct AuditWindow {
    std::string what;
    uint32_t frames, gpuFrames;
    double work, workMax, gpu, gpuMax;
    uint32_t workMaxFrame, gpuMaxFrame;
    uint32_t over3, over6;                          // frames of game work over 2.8 and 5.6 ms
    double wall;                                    // the frames' own time (the game's part and the present), ms
    uint32_t over17, over34;                        // frames longer than a 60 Hz and a 30 Hz refresh
    double fillSprite, fillPlain, fillOther, fillMax;   // pixels; fillMax: the most sprite pixels in a frame
    uint32_t fillMaxFrame;
    uint32_t pipes;                                 // pipelines made, and their ms
    double pipeMs;
    uint32_t limit;                                 // "[N frames]": the window closes by itself after N (0: no limit)
    uint64_t allocs0;                               // the guest heap's allocations when it opened (GuestHeapStats)
    uint64_t luaCalls0;                             // native Lua's allocator calls then (shims_lua_alloc_calls)
    LuaGcStats gc0;                                 // and its collector steps (shims_lua_gc_stats)
    GlVkWork last;
};
static AuditWindow g_audit;
static bool g_auditOn = false;

static void log_audit() {
    if (!g_auditOn || !g_audit.frames) return;
    AuditWindow& a = g_audit;
    GuestHeapStats h;
    guest_heap_stats(&h);
    const double allocs = (double)(h.allocs - a.allocs0) / a.frames;
    LuaGcStats gc;
    shims_lua_gc_stats(&gc, false);
    recomp_log("audit %s: %u frames; game work %.2f ms a frame, worst %.2f (frame %u), %u over 2.8 ms, %u over 5.6; the "
               "GPU's %.2f, worst %.2f (frame %u); fill %.2f + %.2f plain + %.2f other Mpx a frame, sprites (both) at "
               "most %.2f (frame %u); %u pipelines made in %.1f ms; %.2f s shown at %.1f fps, %u frames over 17.5 ms, %u "
               "over 34; %.0f heap allocations a frame, Lua's allocator %.0f; Lua's collector %.2f ms a frame, step %u KB, %u cycles, heap %u KB (at most %u)", a.what.c_str(), a.frames, a.work / a.frames,
               a.workMax, a.workMaxFrame, a.over3, a.over6, a.gpuFrames ? a.gpu / a.gpuFrames : 0.0, a.gpuMax,
               a.gpuMaxFrame, a.fillSprite / a.frames / 1e6, a.fillPlain / a.frames / 1e6, a.fillOther / a.frames / 1e6,
               a.fillMax / 1e6, a.fillMaxFrame, a.pipes, a.pipeMs, a.wall / 1000.0,
               a.wall > 0 ? a.frames * 1000.0 / a.wall : 0.0, a.over17, a.over34, allocs,
               (double)(shims_lua_alloc_calls() - a.luaCalls0) / a.frames, (gc.ns - a.gc0.ns) / 1e6 / a.frames,
               gc.lastKB, gc.cycles - a.gc0.cycles, gc.heapKB, gc.heapMaxKB);
}

// A stress test (tools/stress_test.lua) closes each scenario's window with "audit: between". With ISAAC360_PROFILE=room
// the scenario then gets its own samples (cleared as it starts, logged as it ends) and a GPU trace of the next frame,
// outside every measured window. A mark ending in " [N frames]" closes by itself N frames later, as "between" would
// (and ends a "count: on" window): for what no script runs through, such as the ending's video and credits.
void gl_audit_mark(const char* what) {
    log_audit();
    const bool between = !strncmp(what, "between", 7);
    const bool closing = between && g_auditOn && g_audit.what != "between";
    if (recomp_profile_by_room()) {
        if (closing) {
            recomp_log("audit %s: its samples", g_audit.what.c_str());
            recomp_profile_dump(log_line);
        } else if (!between && (!g_auditOn || g_audit.what == "between")) {
            recomp_profile_clear();
        }
        if (closing && gl_vk_enabled()) {
            recomp_log("audit %s: the next GPU trace is its", g_audit.what.c_str());
            gl_vk_gpu_trace_next();
        }
    }
    g_audit = AuditWindow();
    g_audit.what = what;
    while (!g_audit.what.empty() && (g_audit.what.back() == '\n' || g_audit.what.back() == '\r')) g_audit.what.pop_back();
    const size_t cap = g_audit.what.rfind(" [");
    unsigned n = 0;
    char tail[16] = "";
    if (cap != std::string::npos && sscanf(g_audit.what.c_str() + cap, " [%u frame%15[^]]]", &n, tail) == 2 && n) {
        g_audit.limit = n;
        g_audit.what.erase(cap);
    }
    memset(&g_audit.last, 0, sizeof(g_audit.last));
    if (gl_vk_enabled()) gl_vk_work(&g_audit.last);
    GuestHeapStats h;
    guest_heap_stats(&h);
    g_audit.allocs0 = h.allocs;
    g_audit.luaCalls0 = shims_lua_alloc_calls();
    shims_lua_gc_stats(&g_audit.gc0, true);
    g_auditOn = true;
}

static void audit_frame_add(double work, double frameMs);

static void audit_frame(double work, double frameMs) {
    if (!g_auditOn) return;
    audit_frame_add(work, frameMs);
    if (g_audit.limit && g_audit.frames >= g_audit.limit) {
        gl_audit_mark("between");
        recomp_count_mark(false, log_line);
    }
}

static void audit_frame_add(double work, double frameMs) {
    AuditWindow& a = g_audit;
    ++a.frames;
    a.work += work;
    a.wall += frameMs;
    if (frameMs > 17.5) ++a.over17;
    if (frameMs > 34.0) ++a.over34;
    if (work > a.workMax) {
        a.workMax = work;
        a.workMaxFrame = g_frames;
    }
    if (work > 2.8) ++a.over3;
    if (work > 5.6) ++a.over6;
    if (!gl_vk_enabled()) return;
    GlVkWork w;
    gl_vk_work(&w);
    a.pipes += w.pipesMade - a.last.pipesMade;
    a.pipeMs += w.pipeMs - a.last.pipeMs;
    double sprite = w.fillSprite - a.last.fillSprite, plainFill = w.fillPlain - a.last.fillPlain;
    a.fillSprite += sprite;
    a.fillPlain += plainFill;
    a.fillOther += w.fillOther - a.last.fillOther;
    if (sprite + plainFill > a.fillMax) {
        a.fillMax = sprite + plainFill;
        a.fillMaxFrame = g_frames;
    }
    uint32_t n = w.gpuFrames - a.last.gpuFrames;
    if (n) {
        double ms = (w.gpuMs - a.last.gpuMs) / n;
        a.gpu += w.gpuMs - a.last.gpuMs;
        a.gpuFrames += n;
        if (ms > a.gpuMax) {
            a.gpuMax = ms;
            a.gpuMaxFrame = g_frames;
        }
    }
    a.last = w;
}

// the game is quitting (its exit()): the room it was in gets its line too
void gl_game_exiting() {
    log_room();
    g_room.name.clear();
    log_audit();
    g_auditOn = false;
}

static void room_frame(double ms, double game, double present, double slept) {
    RoomTimes& r = g_room;
    if (g_roomPending.load()) {
        log_room();
        std::string next;
        {
            std::lock_guard<std::mutex> lock(g_roomLock);
            next = g_roomNext;
            g_roomPending = false;
        }
        r = RoomTimes();
        r.name = next;
        r.anm2 = anm2_total();
        r.spawn = spawn_total();
        uint64_t hitBytes;
        size_t cached;
        hle_image_stats(&r.imageHits, &r.imageMisses, &hitBytes, &cached);
    }
    if (r.name.empty()) return;
    if (r.entryFrames < kRoomEntryFrames) {
        ++r.entryFrames;
        r.entry += ms;
        if (ms > r.entryMax) r.entryMax = ms;
        if (r.entryFrames == kRoomEntryFrames) {
            r.anm2 = anm2_total() - r.anm2;
            r.spawn = spawn_total() - r.spawn;
            if (gl_vk_enabled()) gl_vk_work(&r.work);
            guest_heap_stats(&r.heap);
            r.enters = shims_main_lock_enters();
            if (recomp_profile_by_room()) recomp_profile_clear();
        }
        return;
    }
    if (++r.frames == 60 && gl_vk_enabled()) {
        char counts[160];
        gl_vk_frame_counts(counts, sizeof(counts));
        r.counts = counts;
        static bool profiling = getenv("ISAAC360_PROFILE") != 0;
        if (profiling) {
            gl_vk_gpu_trace_next();
            r.traced = g_frames + 1;
        }
    }
    r.game += game;
    r.slept += slept;
    r.present += present;
    if (ms > r.frameMax) r.frameMax = ms;
    if (ms > 17.5) ++r.over17;
    if (ms > 34.0) ++r.over34;
}

// a frame over 50 ms (ISAAC360_SLOW_MS; up to 12 each 600 frames): what it did, to tell loading from waiting
static void log_slow_frame(double game, double present) {
    static uint64_t lastBytes = 0, lastDiskBytes = 0;
    static GlVkWork last;
    static double lastLocks = 0, lastDisk = 0, lastMusic = 0;
    static bool profiling = getenv("ISAAC360_PROFILE") != 0;
    double diskMs = vf_disk_ms(), musicMs = hle_vorbis_main_wait_ms();
    uint64_t opens, bytes, disk;
    vf_stats(&opens, &bytes, &disk);
    GlVkWork w;
    memset(&w, 0, sizeof(w));
    if (gl_vk_enabled()) gl_vk_work(&w);
    double locks = profiling ? shims_lock_wait_ms() : 0;
    // the game's own totals (ms, by its timeGetTime): ANM2 loading (added at 0x408b9a) and entity spawns (0x6bb683),
    // printed at its shutdown as "Total ANM2 loading time" and "Total entity spawn time"
    static uint32_t lastAnm2 = 0, lastSpawn = 0;
    uint32_t anm2 = anm2_total(), spawn = spawn_total();
    static double slowMs = getenv("ISAAC360_SLOW_MS") ? atof(getenv("ISAAC360_SLOW_MS")) : 50.0;
    // ISAAC360_PROFILE_START=1: the samples of the first frames too (the start-up's loads), dumped at frame 3
    static const bool profileStart = getenv("ISAAC360_PROFILE_START") != 0;
    if (profiling) recomp_profile_frame((game + present > slowMs && g_frames > 3) || (profileStart && g_frames < 3));
    // the first 12 of each 600 frames, and every hitch of 200 ms or more past them (a heavy room's 50 ms frames used
    // the 12 up before the stress test's 502 ms bomb-tears frame, which went unexplained)
    if (game + present > slowMs && g_frames > 3 && (g_times.slowLogged < 12 || game + present >= 200.0)) {
        ++g_times.slowLogged;
        recomp_log("slow frame %u: game %.1f ms, present %.1f; read %llu KB (%llu KB from the drive in %.1f ms), %u images "
                   "made (%llu as an earlier load left them), %llu KB uploaded; textures %.1f ms for %llu KB, packed images "
                   "%.1f; waited for the GPU %.1f, read-backs %.1f, locks %.1f ms; the game's ANM2 loading %u ms, entity "
                   "spawns %u ms; %u pipelines made in %.1f ms; music waits %.1f ms", g_frames, game, present,
                   (unsigned long long)((bytes - lastBytes) >> 10),
                   (unsigned long long)((disk - lastDiskBytes) >> 10), diskMs - lastDisk, w.imagesMade - last.imagesMade,
                   (unsigned long long)(w.reused - last.reused), (unsigned long long)((w.uploaded - last.uploaded) >> 10),
                   w.texMs - last.texMs, (unsigned long long)((w.texBytes - last.texBytes) >> 10),
                   w.materializeMs - last.materializeMs, w.waitFence - last.waitFence, w.waitIdle - last.waitIdle,
                   locks - lastLocks, anm2 - lastAnm2, spawn - lastSpawn, w.pipesMade - last.pipesMade,
                   w.pipeMs - last.pipeMs, musicMs - lastMusic);
    }
    lastMusic = musicMs;
    lastAnm2 = anm2;
    lastSpawn = spawn;
    lastBytes = bytes;
    lastDiskBytes = disk;
    lastDisk = diskMs;
    last = w;
    lastLocks = locks;
}

// ---- the run's loading screen kept moving
// From Continue or a new run the game shows a drawing (F_96ebb0 loads its two pictures, gfx/ui/loadimages/
// loadimages-NNN.png and its _2, into the manager at +0x4B0E4 and +0x4B0EC: texture objects that hold their GL names
// at +0x60) and alternates them every 8 frames by the manager's frame counter (+0x4AE94, which a frame draws with as
// the present finds it; F_96ef00: the second picture while the count mod 16 is 8 or more), for at least 3 s (v1.7.5 F_6b81f0:
// 0xBB8 ms by timeGetTime from +0x4B0F8) and until the run is loaded. The load runs in one frame inside it: 0.15-0.4 s
// on the PC, 2.3 s on the console (boot 21), the drawing still all that time. While the pictures are loaded the GL
// layer keeps each frame's draws (gl_vk_record_frames); once a frame has run 50 ms, the main thread's chores (between
// its lock operations and in its clock reads: guest_lock.h) draw the last frame again with the picture the counter
// would have reached by then, each time it changes, and present it (gl_vk_replay). The game's memory is left alone:
// after the load its counter goes on from where it was. ISAAC360_LOAD_FRAMES=0 leaves the drawing still;
// ISAAC360_LOAD_STALL_MS=N draws a frame of the screen that runs over 100 ms out by N ms, waits of N/20 ms in
// 20 of those chores (the console's load on the PC); ISAAC360_LOAD_SHOTS=1 writes each frame drawn again as load_F_N.bmp.
namespace {
// game_addrs.h: the manager's pointer, the pictures, the counter and a texture object's GL name (Repentance+'s; this
// read v1.7.5's manager address until console boot 31, so the drawing stood still through the load)
const uint32_t kManager = game::kManagerPtr;
enum { kLoadPictures = game::kLoadPictures, kFrameCounter = game::kLoadCounter, kTextureName = game::kTextureName };
struct LoadScreen {
    bool armed, failed;
    uint32_t picture[2];                            // GL names (0: none)
    uint32_t counter;                               // the manager's frame counter the last frame drew with
    int shown;                                      // the picture on the screen
    Clock::time_point presented, lastChance;        // the last present's end, the last chore's clock read
    uint32_t calls, chances, injected, stalls, depthWaits;
    double longestGap;
};
LoadScreen g_load;

uint32_t load_picture(uint32_t manager, int i) {
    uint32_t obj = RD32(manager + kLoadPictures + 8 * i);
    uint32_t name = obj ? RD32(obj + kTextureName) : 0;
    return gl_vk_texture_exists(name) ? name : 0;
}

void load_frames_chore() {
    LoadScreen& s = g_load;
    if (++s.calls & 31) return;                     // the clock at every 32nd chance
    Clock::time_point now = Clock::now();
    double gap = std::chrono::duration<double, std::milli>(now - s.lastChance).count();
    if (gap > s.longestGap) s.longestGap = gap;
    s.lastChance = now;
    ++s.chances;
    double ran = std::chrono::duration<double, std::milli>(now - s.presented).count();
    static const int stallMs = getenv("ISAAC360_LOAD_STALL_MS") ? atoi(getenv("ISAAC360_LOAD_STALL_MS")) : 0;
    // ISAAC360_LOAD_STALL_AFTER_MS=N: the stalls from N ms into the frame (default 100; 0: a PC Continue's short load
    // stretched like the console's, so the drawing is presented in the middle of it)
    static const double stallAfter = getenv("ISAAC360_LOAD_STALL_AFTER_MS") ? atof(getenv("ISAAC360_LOAD_STALL_AFTER_MS")) : 100.0;
    if (stallMs > 0 && ran > stallAfter && s.stalls < 20) {
        ++s.stalls;
        std::this_thread::sleep_for(std::chrono::milliseconds(stallMs / 20));
    }
    if (ran < 50.0 || s.failed) return;
    uint32_t k = (uint32_t)(ran * 0.06);            // display frames since the last present
    int want = s.picture[1] && ((s.counter + k) & 15) >= 8 ? 1 : 0;
    if (want == s.shown) return;
    // not while a target's depth is in use: eDRAM would lose it (gl_vk.cpp g_depthLive); a later chance draws it
    if (gl_vk_replay_waits()) {
        ++s.depthWaits;
        return;
    }
    uint32_t to[2] = {s.picture[want], s.picture[want]};
    guest_lock_main_park();                         // a present may wait for the display: others may take locks
    bool ok = gl_vk_replay(s.picture, to, 2);
    guest_lock_main_unpark();
    if (!ok) {
        s.failed = true;                            // not again in this frame (gl_vk logs why)
        return;
    }
    s.shown = want;
    ++s.injected;
    static const bool shots = getenv("ISAAC360_LOAD_SHOTS") != 0;
    if (shots) {
        std::vector<uint8_t> px;
        int w = 0, h = 0;
        char name[64];
        snprintf(name, sizeof(name), "/load_%05u_%02u.bmp", g_frames, s.injected);
        if (gl_vk_read_frame(px, w, h)) write_bmp(recomp_out_dir() + name, px, w, h);
    }
}

// after each present: the screen up (its pictures loaded) arms the chore for the next frame
void load_frames_present() {
    static const bool replay = !(getenv("ISAAC360_LOAD_FRAMES") && !atoi(getenv("ISAAC360_LOAD_FRAMES")));
    static const bool stall = getenv("ISAAC360_LOAD_STALL_MS") != 0;
    LoadScreen& s = g_load;
    Clock::time_point now = Clock::now();
    double ran = std::chrono::duration<double, std::milli>(now - s.presented).count();
    if (s.armed && (s.injected || ran > 100.0)) {
        // the loading picture's number (F_96ebb0: loadimages-%03u.png, the game's field +0x17C of [0xCA49E8] mod 56
        // plus 1)
        const uint32_t owner = RD32(0xca49e8u);
        const uint32_t pick = owner && guest_span(owner, 0x180) ? RD32(owner + 0x17c) : 0;
        recomp_log("load frames: frame %u ran %.0f ms, the loading screen presented %u times in it (the main thread's "
                   "chores read the clock %u times, at most %.1f ms apart; %u held while a target's depth was in use); "
                   "loading picture %u (field %u)", g_frames, ran, s.injected, s.chances, s.longestGap, s.depthWaits,
                   pick % 56 + 1, pick);
    }
    uint32_t m = replay || stall ? RD32(kManager) : 0;
    uint32_t a = m ? load_picture(m, 0) : 0;
    gl_vk_record_frames(a != 0 && replay);
    if (!a) {
        if (s.armed) guest_main_frames_chore(0);
        s.armed = false;
        return;
    }
    s.picture[0] = a;
    s.picture[1] = load_picture(m, 1);
    s.counter = RD32(m + kFrameCounter);
    s.shown = gl_vk_last_frame_samples(s.picture[1]) ? 1 : gl_vk_last_frame_samples(a) ? 0 : -1;
    s.failed = !replay || s.shown < 0;              // a frame without the drawing (or not recorded yet) stays as it is
    s.presented = s.lastChance = now;
    s.calls = s.chances = s.injected = s.stalls = s.depthWaits = 0;
    s.longestGap = 0;
    if (!s.armed) guest_main_frames_chore(load_frames_chore);
    s.armed = true;
}
}  // namespace

// ---- the Guide kept alive
// XAM draws the Guide through the title's presents, and leaving for Xbox Home waits for one (forever360 found a title
// that stops presenting freezes the console there). While the Guide is open and no frame has ended for 300 ms (a long
// load, the start-up's image reading), the watchdog asks the main thread's chores (guest_lock.h kChorePresent: between
// its lock operations, clock reads, allocations, reads and images) to show the last picture again, every 100 ms at
// most, not while a target's depth is in eDRAM (gl_vk_replay_waits). ISAAC360_KEEPALIVE_TEST=1 on the PC: as if the
// Guide were always open.
namespace {
std::atomic<bool> g_keepAliveOn(false);
Clock::time_point g_keepAliveLast;
uint32_t g_keepAliveShown = 0, g_keepAliveHeld = 0, g_keepAliveChances = 0, g_keepAliveDeclined = 0;
}

void gl_keep_alive_ask(bool on) {
    if (on == g_keepAliveOn.load(std::memory_order_relaxed)) return;
    g_keepAliveOn.store(on, std::memory_order_relaxed);
    if (on) {
        g_mainChores.fetch_or(kChorePresent, std::memory_order_relaxed);
    } else {
        g_mainChores.fetch_and(~(uint32_t)kChorePresent, std::memory_order_relaxed);
        // the counts are the main thread's: read here only for the line, after its chores stopped asking
        recomp_log("keep-alive: the last picture shown again %u times while frames stopped with the Guide open (%u "
                   "chances, %u held while a target's depth was in use, %u declined by gl_vk), frame %u",
                   g_keepAliveShown, g_keepAliveChances, g_keepAliveHeld, g_keepAliveDeclined, g_frames);
        g_keepAliveShown = g_keepAliveHeld = g_keepAliveChances = g_keepAliveDeclined = 0;
    }
}

void gl_keep_alive_chore() {
    if (!g_keepAliveOn.load(std::memory_order_relaxed) || !gl_vk_enabled()) return;
    ++g_keepAliveChances;
    const Clock::time_point now = Clock::now();
    if (now - g_keepAliveLast < std::chrono::milliseconds(100)) return;
    if (gl_vk_replay_waits()) {
        ++g_keepAliveHeld;
        return;
    }
    g_keepAliveLast = now;
    guest_lock_main_park();                         // a present may wait for the display: others may take locks
    const bool ok = gl_vk_present_again();
    guest_lock_main_unpark();
    if (ok) ++g_keepAliveShown;
    else ++g_keepAliveDeclined;
}

// A video's decoded frames: theoraplayer's video manager has each new clip keep 16 frames ahead (game_addrs.h
// kVideoPrecacheOff, set at start-up), each a 1024-wide RGBA frame in the game's heap: 34 MB for a 960x540 video.
// Console boot 46 had ~20 MB free at the ending after a run through every floor: the ending video's two 4 MB render
// target allocations failed (a white video) and the menu after it ran out of memory. The decoding is the host's
// (hle_theora.cpp) and keeps far ahead of 30 frames a second, so ISAAC360_VIDEO_FRAMES (default 4, ~9 MB a clip;
// 0 leaves the game's 16) frames are kept. Each present, before any clip (the intro's is made after frame 2).
static void video_precache_clamp() {
    static const int frames = getenv("ISAAC360_VIDEO_FRAMES") ? atoi(getenv("ISAAC360_VIDEO_FRAMES")) : 4;
    if (frames <= 0) return;
    const uint32_t manager = RD32(game::kVideoManagerPtr);
    if (!manager || !guest_span(manager, game::kVideoPrecacheOff + 4)) return;
    const uint32_t had = RD32(manager + game::kVideoPrecacheOff);
    if (had <= (uint32_t)frames) return;
    WR32(manager + game::kVideoPrecacheOff, (uint32_t)frames);
    recomp_log("video: clips keep %d decoded frames ahead instead of %u (ISAAC360_VIDEO_FRAMES)", frames, had);
}

static void present_and_log() {
    static Clock::time_point lastEnd = Clock::now();
    Clock::time_point start = Clock::now();
    static uint32_t profileFrame = getenv("ISAAC360_HEAP_PROFILE") ? (uint32_t)atoi(getenv("ISAAC360_HEAP_PROFILE")) : 0;
    if (profileFrame && g_frames == profileFrame) heap_profile_dump();
    // ISAAC360_TEX_LIST="frame,frame,...": the live textures at those frames (build/recomp/textures_N.txt)
    static std::set<uint32_t> texFrames;
    static bool texParsed = false;
    if (!texParsed) {
        texParsed = true;
        for (const char* p = getenv("ISAAC360_TEX_LIST"); p && *p;) {
            texFrames.insert((uint32_t)atoi(p));
            while (*p && *p != ',') ++p;
            if (*p == ',') ++p;
        }
    }
    if (texFrames.count(g_frames) && gl_vk_enabled()) gl_vk_write_texture_list();
    if (gl_vk_enabled()) {
        gl_vk_shot(g_frames);
        gl_vk_present();
        load_frames_present();
    }
#if defined(_WIN32)
    else gl_pt_present();
#endif
    Clock::time_point end = Clock::now();
    {
        double game = std::chrono::duration<double, std::milli>(start - lastEnd).count();
        double present = std::chrono::duration<double, std::milli>(end - start).count();
        static double sleptBefore = 0;
        double sleptNow = shims_main_sleep_ms(), slept = sleptNow - sleptBefore;
        sleptBefore = sleptNow;
        FrameTimes& t = g_times;
        t.game += game;
        t.slept += slept;
        t.present += present;
        t.frame += game + present;
        if (game > t.gameMax) t.gameMax = game;
        if (present > t.presentMax) t.presentMax = present;
        if (game + present > t.frameMax) t.frameMax = game + present;
        if (game + present > 17.5) ++t.over17;
        if (game + present > 34.0) ++t.over34;
        ++t.frames;
        // ISAAC360_STALL_MS=N: a frame the PC finds slow (a load, a death, 25 ms of the game's part) waits N ms more,
        // so the console's long load frames and what they do to streams and timers show on the PC; with
        // ISAAC360_STALL_EVERY=K every Kth frame waits instead (the console's hitches in play)
        static const int stallMs = getenv("ISAAC360_STALL_MS") ? atoi(getenv("ISAAC360_STALL_MS")) : 0;
        static const int stallEvery = getenv("ISAAC360_STALL_EVERY") ? atoi(getenv("ISAAC360_STALL_EVERY")) : 0;
        if (stallMs > 0 && g_frames > 3 && (stallEvery > 0 ? g_frames % stallEvery == 0 : game - slept > 25.0)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(stallMs));
            end = Clock::now();
        }
        lastEnd = end;
        recomp_count_frame(game - slept);
        log_slow_frame(game, present);
        room_frame(game + present, game, present, slept);
        audit_frame(game - slept, game + present);
    }
    ++g_frames;
    video_precache_clamp();
    if (g_quitRequested.load()) {
        if (gl_vk_enabled()) gl_vk_wait_idle();
        log_room();
        recomp_log("quitting at the end of frame %u", g_frames);
        if (g_hostQuit) g_hostQuit();
    }
    // archive blocks past the budget or unread for a minute go; all but this second's when the console runs short
    if (g_frames % 60 == 0) {
        uint32_t free = g_hostFreeMemory ? g_hostFreeMemory() : ~0u;
        gl_note_free_memory(free);
        vf_trim(free < (48u << 20) ? 1 : 60);
        if (free < (32u << 20)) hle_image_trim_low();     // as gl_vk gives idle images back
    }
    if (g_frames <= 3 || g_frames % 600 == 0) {
        // seconds since the first frame: loading shows as the gap between frames 1 and 2
        static std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        char free[128] = "";
        if (g_hostFreeMemory) {
            uint32_t now = g_hostFreeMemory(), low = g_freeLowest.exchange(~0u);
            if (low > now) low = now;
            uint32_t uses = g_hostReserveUses ? g_hostReserveUses() : 0;
            if (uses)
                sprintf(free, ", free %u MB (lowest %u since the last line; the emergency reserve used %u times)", now >> 20,
                        low >> 20, uses);
            else
                sprintf(free, ", free %u MB (lowest %u since the last line)", now >> 20, low >> 20);
        }
        // where memory goes: the guest heap's high mark (committed on the console), the host's C heap, the archive
        // readers' cached blocks, the GL layer's buffers
        char mem[192];
        uint32_t streams = 0, streamsMost = 0;
        hle_archive_streams(&streams, &streamsMost);
        snprintf(mem, sizeof(mem), "; heap top %u MB, host heap %u MB, read cache %u MB, GL buffers %u MB, archive "
                 "states %u (at most %u)", (guest_heap_top() - kGuestHeapLow) >> 20,
                 g_hostHeapBytes ? g_hostHeapBytes() >> 20 : 0, vf_cached_bytes() >> 20,
                 (unsigned)(gl_vk_buffer_bytes() >> 20), streams, streamsMost);
        char counts[160] = "";
        if (gl_vk_enabled()) {
            counts[0] = ';';
            counts[1] = ' ';
            gl_vk_frame_counts(counts + 2, sizeof(counts) - 2);
        }
        recomp_log("frame %u at %.1f s, heap %u MB, images %u MB (+%u MB packed)%s%s%s", g_frames, t,
                   guest_heap_used() >> 20, (unsigned)(gl_vk_image_bytes() >> 20), (unsigned)(gl_vk_packed_bytes() >> 20),
                   free, counts, mem);
        // the time before the first frame: the runtime's start-up and the game's, after the XEX was loaded
        if (g_frames == 1) recomp_log("start-up: the first frame %.1f s after the program started", recomp_seconds_running());
        // the start-up's file work on the main thread (shims_crt.cpp) and the game data's drive reads (all threads)
        if (g_frames == 3) {
            char files[160];
            crt_start_files(files, sizeof(files));
            uint64_t opens = 0, bytes = 0, disk = 0;
            vf_stats(&opens, &bytes, &disk);
            recomp_log("start-up files: %s; the game data's drive reads %llu requests, %llu KB, %.0f ms", files,
                       (unsigned long long)vf_disk_reads(), (unsigned long long)(disk >> 10), vf_disk_ms());
        }
        // ISAAC360_PROFILE_START=1: the start-up's samples (frames 1-3: the game's first loads) on their own
        static const bool profileStart = getenv("ISAAC360_PROFILE") && getenv("ISAAC360_PROFILE_START");
        if (profileStart && g_frames == 3) {
            recomp_log("profile: the start-up's frames 1-3 (%.1f s after the program started) follow",
                       recomp_seconds_running());
            recomp_profile_dump(log_line);
        }
        // where the host heap goes: newlib's arena (it never shrinks) against what is in use in it, the big blocks;
        // the GL layer's compressed and raw pixels, the reload pool's images, the sound effects' samples
        if (g_hostHeapParts && (g_frames == 3 || g_frames % 600 == 0)) {
            uint32_t arena = 0, inUse = 0, big = 0, fallbacks = 0, fallbackBytes = 0;
            g_hostHeapParts(&arena, &inUse, &big, &fallbacks, &fallbackBytes);
            uint64_t lz = 0, raw = 0, queue = 0, pool = 0;
            gl_vk_memory_parts(&lz, &raw, &queue, &pool);
            recomp_log("memory parts: host heap = newlib's %u MB (%u in use) + big blocks %u MB (%u big requests, %u MB, "
                       "went to newlib so far); textures' compressed pixels %u MB, raw kept %u, packer queue %u; reload "
                       "pool images %u MB; sound effects %u MB", arena >> 20, inUse >> 20, big >> 20, fallbacks,
                       fallbackBytes >> 20, (unsigned)(lz >> 20), (unsigned)(raw >> 20), (unsigned)(queue >> 20),
                       (unsigned)(pool >> 20), (unsigned)(al_sfx_bytes() >> 20));
        }
        // ISAAC360_ALLOC_SITES=1 (the console): newlib's blocks by call site, live at frame 3, then given back since
        if (g_hostAllocSites && (g_frames == 3 || g_frames == 600 || g_frames == 1800 || g_frames == 3600 ||
                                 g_frames == 7200)) {
            char when[32];
            snprintf(when, sizeof(when), "frame %u", (unsigned)g_frames);
            g_hostAllocSites(log_line, when, g_frames == 7200);
        }
        // where the guest heap goes (the PC too): its small-block slabs, free blocks and runs, pages given back
        if (g_frames == 3 || g_frames % 600 == 0) {
            GuestHeapParts gp;
            guest_heap_parts(&gp);
            recomp_log("memory parts: guest heap %u MB in use (%u MB of it small blocks in %u MB of slabs), small "
                       "blocks free %u MB, free runs %u MB (%u MB of their pages given back), top %u MB; the game's "
                       "VirtualAlloc %u MB", guest_heap_used() >> 20, (unsigned)(gp.slabUsed >> 20),
                       (unsigned)(gp.slabs >> 20), (unsigned)(gp.smallFree >> 20), (unsigned)(gp.runsFree >> 20),
                       (unsigned)(gp.given >> 20), (unsigned)(gp.top >> 20), guest_vm_committed_bytes() >> 20);
        }
        static bool traceReads = getenv("ISAAC360_TRACE_READS") != 0;
        if (traceReads) vf_dump_readers(log_line);
        if (!g_glCounts.empty()) gl_write_counts();
        if (gl_vk_enabled()) gl_vk_write_stats();
        if (g_frames % 600 == 0) {
            recomp_count_dump(600, log_line);
            log_times();
            if (!recomp_profile_by_room()) recomp_profile_dump(log_line);
            static bool profiling = getenv("ISAAC360_PROFILE") != 0;
            if (profiling) shims_lock_stats_dump(log_line);
        }
    }
}

// the frame's picture shown, then the warm loads (shims_warm.cpp): game code, whose clock reads let the loading
// screen's chore present again (load_frames_chore), so it runs after the present, at the next frame's start, as the
// game's own loading does; run inside the present, an injected present there hung the next frame (PC, 2 runs of 6)
void gl_present() {
    present_and_log();
    if (g_frames % 30 == 0) guest_heap_frame();     // free runs back to the console while it is short of memory
    warm_frame_end();
}

void shims_gl_register() {
    g_gl["wglCreateContextAttribsARB"] = wglCreateContextAttribsARB_;
    g_gl["wglSwapIntervalEXT"] = wglSwapIntervalEXT_;
    g_gl["wglGetSwapIntervalEXT"] = wglGetSwapIntervalEXT_;
    g_gl["wglGetExtensionsStringEXT"] = wglGetExtensionsString_;
    g_gl["wglGetExtensionsStringARB"] = wglGetExtensionsStringARB_;
    g_gl["wglChoosePixelFormatARB"] = wglChoosePixelFormatARB_;
    g_gl["wglGetPixelFormatAttribivARB"] = wglGetPixelFormatAttribivARB_;
    g_gl["wglGetPixelFormatAttribfvARB"] = wglGetPixelFormatAttribfvARB_;
    g_gl["glGetString"] = glGetString_;
    g_gl["glGetError"] = glGetError_;
}
