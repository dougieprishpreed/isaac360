// Console host of the recompiled game on the open xsdk (docs/RECOMP_PLAN.md). The title's folder is the current
// directory, staged by tools/stage_console.py: game/ holds the user's game files (isaac-ng.exe, resources/ with the
// converted sound archives), dlls/ the rebased runtime DLLs, save/ the game's saves and anything it writes beside
// itself, isaac360.log the log. Options from isaac360_args.txt beside the XEX: --mem MB (guest address space), and
// NAME=value settings the PC takes from the environment (ISAAC360_SHOTS=600,1200 etc.; screenshots land beside it).
//
// * Guest memory is reserved whole and committed as the game's heap grows.
// * The game draws through the GL-on-Vulkan layer (gl_vk.cpp) on vulkan4xenon's display: the output's own size 1:1
//   (a 1080p output's 1920x1080; tools/xsdk/patches), else 1280x720 scaled to it.
// * XInput reads the console's pads (index 0..3); OpenAL's mixer feeds the kernel's audio frames through a ring.
// * Back + Start held for two seconds returns to the dashboard; a watchdog logs when frames stop (xsdk has no
//   fault handler).
#include "runtime.h"
#include "gl_vk.h"
#include "vfile.h"
#include <vulkan4xenon.h>
#include <xsdk/audio.h>
#include <xsdk/display.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include <xsdk/thread.h>
#include <xsdk/xam.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <string>
#include <vector>

extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName);
void shims_register_all();
uint32_t gl_frame_count();                           // shims_gl.cpp

struct HostPad {                                     // shims_input.cpp
    uint16_t buttons;
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
    bool connected;
};
extern bool (*g_hostPadSource)(int index, HostPad* out);
extern uint32_t (*g_hostFreeMemory)();             // shims_gl.cpp
extern uint32_t (*g_hostHeapBytes)();
extern void (*g_hostHeapParts)(uint32_t* arena, uint32_t* inUse, uint32_t* big, uint32_t* fallbacks,
                               uint32_t* fallbackBytes);   // shims_gl.cpp
extern bool (*g_hostReserveRelease)();               // shims_gl.cpp: the emergency reserve (below)
extern int (*g_hostReserveTake)();
extern uint32_t (*g_hostReserveUses)();
void gl_note_free_memory(uint32_t bytes);           // shims_gl.cpp
extern "C" size_t spire_big_bytes(void);            // src/recomp/big_alloc.c
extern "C" int spire_big_lock_holder(void);         // big_alloc.c: -2 free, else the holder's hardware thread
bool x86_lock_held(void);                            // runtime.cpp: the guest atomics' spin lock
extern "C" void spire_big_fallbacks(size_t* count, size_t* bytes);
extern "C" size_t spire_sbrk_reserved(void);         // big_alloc.c: newlib's heap's address space (its sbrk)
extern "C" void spire_alloc_sites_start(void);       // big_alloc.c: ISAAC360_ALLOC_SITES=1
extern "C" void spire_alloc_sites_dump(void (*line)(const char*), const char* when, int last);
extern void (*g_hostAllocSites)(void (*line)(const char*), const char* when, int last);
extern "C" int (*spire_alloc_failed)(void);         // big_alloc.c: a malloc that found no memory asks it, then tries again
extern std::atomic<bool> g_quitRequested;           // shims_gl.cpp: the game thread quits at its frame's end
extern void (*g_hostQuit)();
extern void (*g_hostBeforeExit)();              // shims_gl.cpp: host_before_exit's step (BeforeExit)

#ifndef ISAAC_GIT_COMMIT
#define ISAAC_GIT_COMMIT "unknown"
#endif

namespace {

// ------------------------------------------------------------------------------------------------ display
VkResult CreateSurface(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR* out) {
    PFN_vkEnumeratePhysicalDevices enumerate = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceDisplayPropertiesKHR displays =
        (PFN_vkGetPhysicalDeviceDisplayPropertiesKHR)gipa(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    PFN_vkGetDisplayModePropertiesKHR modes = (PFN_vkGetDisplayModePropertiesKHR)gipa(instance, "vkGetDisplayModePropertiesKHR");
    PFN_vkCreateDisplayPlaneSurfaceKHR create = (PFN_vkCreateDisplayPlaneSurfaceKHR)gipa(instance, "vkCreateDisplayPlaneSurfaceKHR");
    if (!enumerate || !displays || !modes || !create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    uint32_t n = 1;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    enumerate(instance, &n, &gpu);
    if (!gpu) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t dn = 1;
    VkDisplayPropertiesKHR display;
    memset(&display, 0, sizeof(display));
    if (displays(gpu, &dn, &display) < 0 || !dn) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t mn = 1;
    VkDisplayModePropertiesKHR mode;
    memset(&mode, 0, sizeof(mode));
    if (modes(gpu, display.display, &mn, &mode) < 0 || !mn) return VK_ERROR_INITIALIZATION_FAILED;
    VkDisplaySurfaceCreateInfoKHR ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    ci.displayMode = mode.displayMode;
    ci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.globalAlpha = 1.0f;
    ci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    ci.imageExtent = mode.parameters.visibleRegion;
    return create(instance, &ci, 0, out);
}

// ------------------------------------------------------------------------------------------------ memory
// Guest memory (the game's heap, its images' data, Lua's) in 64 KB pages: the kernel's default 4 KB pages give the
// TLB ~4 MB of reach, and the game's pointer chasing misses it constantly. Measured on the console (forever360's
// bench): a cache miss 316 ns in 4 KB pages, 200 in 64 KB; a missing store 133 against 29; dcbt is dropped on a TLB
// miss. The runtime commits and gives back in 64 KB units already (runtime.cpp kPage). ISAAC360_GUEST_PAGES=4 keeps
// 4 KB pages; a reservation the kernel refuses in 64 KB pages falls back to them too.
uint32_t gGuestPageFlags = 0;

bool LargePagesWanted() {
    const char* pages = getenv("ISAAC360_GUEST_PAGES");
    return !(pages && atoi(pages) == 4);
}

uint8_t* ReserveMemory(uint32_t size) {
    const bool large = LargePagesWanted();
    void* p = 0;
    uint32_t n = size;
    if (large && NT_SUCCESS(NtAllocateVirtualMemory(&p, &n, MEM_RESERVE | MEM_LARGE_PAGES, PAGE_READWRITE, 0))) {
        // a commit in its pages proved at once: a kernel that reserves them but won't commit them would otherwise
        // fail the game's first allocation
        void* q = p;
        uint32_t m = 64u << 10;
        if (NT_SUCCESS(NtAllocateVirtualMemory(&q, &m, MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE, 0))) {
            gGuestPageFlags = MEM_LARGE_PAGES;
            recomp_log("guest memory: %u MB reserved in 64 KB pages", size >> 20);
            return (uint8_t*)p;
        }
        uint32_t none = 0;
        NtFreeVirtualMemory(&p, &none, MEM_RELEASE, 0);
        recomp_log("guest memory: a commit in 64 KB pages failed");
    }
    p = 0;
    n = size;
    if (!NT_SUCCESS(NtAllocateVirtualMemory(&p, &n, MEM_RESERVE, PAGE_READWRITE, 0))) return 0;
    recomp_log(large ? "guest memory: %u MB reserved in 4 KB pages (the kernel refused 64 KB pages)"
                     : "guest memory: %u MB reserved in 4 KB pages (ISAAC360_GUEST_PAGES=4)", size >> 20);
    return (uint8_t*)p;
}

bool CommitMemory(uint8_t* base, uint32_t offset, uint32_t size) {
    void* p = base + offset;
    uint32_t n = size;
    if (!NT_SUCCESS(NtAllocateVirtualMemory(&p, &n, MEM_COMMIT | gGuestPageFlags, PAGE_READWRITE, 0))) return false;
    memset(base + offset, 0, size);                  // the guest heap expects zeroed fresh memory
    return true;
}

// pages the guest heap has free, back to the console (runtime.cpp's give_back_runs)
bool DecommitMemory(uint8_t* base, uint32_t offset, uint32_t size) {
    void* p = base + offset;
    uint32_t n = size;
    return NT_SUCCESS(NtFreeVirtualMemory(&p, &n, MEM_DECOMMIT, 0));
}

uint32_t FreeMemory();

// The emergency reserve: 8 MB committed (and touched) at start-up, released by whichever allocation finds no memory
// (newlib's malloc through big_alloc.c, so C++'s new too; the guest heap's commits after the GL layer's own pressure
// path; the GL layer's images), which then tries again. A moment of memory pressure where nothing can be freed (on
// another thread, inside a GL call) then costs a stutter rather than the game: the GL layer's next safe point makes
// room and takes the reserve back (gl_vk.cpp check_free_memory). Console boot 38 went back to the dashboard on one
// failed allocation in the menu's load after a run. Releasing allocates nothing (an allocation failed just before).
enum { kReserveBytes = 8 << 20 };
std::atomic<void*> g_reserve(nullptr);
std::atomic<uint32_t> g_reserveUses(0);

bool ReserveRelease() {
    void* p = g_reserve.exchange(nullptr);
    if (!p) return false;
    uint32_t none = 0;
    NtFreeVirtualMemory(&p, &none, MEM_RELEASE, 0);
    g_reserveUses.fetch_add(1);
    return true;
}

int ReserveReleaseC() { return ReserveRelease() ? 1 : 0; }

// 1: taken now, 0: held already, -1: no memory for it
int ReserveTake() {
    if (g_reserve.load()) return 0;
    void* p = 0;
    uint32_t n = kReserveBytes;
    // in the guest memory's pages, so what its release frees can hold a guest commit (64 KB pages need whole ones)
    const uint32_t large = LargePagesWanted() ? MEM_LARGE_PAGES : 0;
    if (!NT_SUCCESS(NtAllocateVirtualMemory(&p, &n, MEM_RESERVE | MEM_COMMIT | large, PAGE_READWRITE, 0))) {
        p = 0;
        n = kReserveBytes;
        if (!NT_SUCCESS(NtAllocateVirtualMemory(&p, &n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 0))) return -1;
    }
    memset(p, 0, kReserveBytes);                      // committed and touched: the pages are this title's
    void* none = nullptr;
    if (g_reserve.compare_exchange_strong(none, p)) return 1;
    n = 0;
    NtFreeVirtualMemory(&p, &n, MEM_RELEASE, 0);
    return 0;
}

uint32_t ReserveUses() { return g_reserveUses.load(); }

// ------------------------------------------------------------------------------------------------ pads
volatile uint16_t gHeld = 0;                         // every pad's buttons (the quit chord)

bool ReadPad(int index, HostPad* out) {
    INPUT_STATE st;
    memset(&st, 0, sizeof(st));
    if (XamInputGetState((uint32_t)index, 0, &st) != 0) return false;
    const INPUT_GAMEPAD& g = st.gamepad;
    out->connected = true;
    out->buttons = g.buttons;                        // INPUT_GAMEPAD_* are XInput's bits
    out->lx = g.thumb_lx;
    out->ly = g.thumb_ly;
    out->rx = g.thumb_rx;
    out->ry = g.thumb_ry;
    out->lt = g.left_trigger;
    out->rt = g.right_trigger;
    return true;
}

// ------------------------------------------------------------------------------------------------ threads
// hardware threads: the game alone on core 0 (thread 0; its twin, 1, holds nothing busy, as two threads on one core
// share its pipeline), the game's other threads and the sound effects loader on core 1 (2 and 3), the OpenAL mixer
// on 2, the audio feeder on 4 (where the kernel's audio callback runs), the watchdog, its reporter, the profiler and
// the threads that write files and the log ("io": they wait on the drive) on 5. A thread starts on its creator's
// hardware thread: the log's writer and the file writers ran on the game's (0) until boot 46.
void ThreadStarted(const char* role) {
    static volatile int next = 0;
    if (!strcmp(role, "main")) xsdk_thread_move(0);
    else if (!strcmp(role, "audio")) xsdk_thread_move(2);
    else if (!strcmp(role, "profiler") || !strcmp(role, "io")) xsdk_thread_move(5);
    else if (!strcmp(role, "flight")) xsdk_thread_move(1);     // the game's core's twin: idle, and apart from the watchdog
    else xsdk_thread_move(2 + (__sync_fetch_and_add(&next, 1) % 2));
}

// ------------------------------------------------------------------------------------------------ audio
// The mixer (shims_al.cpp) runs at 44.1 kHz stereo; a feeder thread fills the kernel's render frames (256 samples
// of 6 channels at 48 kHz, floats, a channel after another) from a ring, resampled, 12 frames (64 ms) ahead. The
// feeder mixes into the ring itself as it runs low (audio_out_pull), so a sound the game starts is heard 64-70 ms
// later. Boot 21: a mixer thread of its own, paced by a clock, filled the ring after every stall and kept it full,
// so every sound came ~430 ms after the game played it.
const int kRing = 16384;                             // stereo frames, ~370 ms at 44.1 kHz
const int kPullFrames = 256;                         // mixed at a time: a render frame's worth and a little more
short gRing[kRing * 2];
volatile unsigned int gWrite = 0, gRead = 0;
volatile bool gAudioRunning = false;
double gSourcePos = 0;
double gStep = 44100.0 / 48000.0;
void (*gMixPull)(int16_t* stereo, int frames) = 0;

unsigned int Filled() { return gWrite - gRead; }

void RingPut(const int16_t* stereo, int frames) {
    for (int i = 0; i < frames; ++i) {
        const unsigned int at = (gWrite + (unsigned int)i) % kRing;
        gRing[at * 2] = stereo[i * 2];
        gRing[at * 2 + 1] = stereo[i * 2 + 1];
    }
    __sync_synchronize();
    gWrite += (unsigned int)frames;
}

// heartbeats for the flight recorder's status lines and the stall report: the audio feeder's render frames, the
// watchdog's 100 ms ticks, the reporter's 50 ms ones
volatile uint32_t g_fedFrames = 0, g_watchdogTicks = 0, g_reporterTicks = 0;

void* Feed(void*) {
    xsdk_thread_move(4);
    unsigned int frames = 0, starved = 0;
    int16_t pulled[kPullFrames * 2];
    while (gAudioRunning) {
        float* out = 0;
        if (xsdk_audio_next_frame(100, &out) != 0 || !out) continue;
        ++g_fedFrames;
        // a render frame takes ~235 of the mixer's frames: mix more first while the ring holds less
        while (gMixPull && Filled() < (unsigned int)(XSDK_AUDIO_FRAME_SAMPLES * gStep) + 2) {
            gMixPull(pulled, kPullFrames);
            RingPut(pulled, kPullFrames);
        }
        memset(out, 0, XSDK_AUDIO_FRAME_FLOATS * sizeof(float));
        float* left = out + XSDK_AUDIO_FRONT_LEFT * XSDK_AUDIO_FRAME_SAMPLES;
        float* right = out + XSDK_AUDIO_FRONT_RIGHT * XSDK_AUDIO_FRAME_SAMPLES;
        const float scale = 1.0f / 32768.0f;
        __sync_synchronize();
        for (int i = 0; i < XSDK_AUDIO_FRAME_SAMPLES; ++i) {
            if (Filled() < 2) {
                ++starved;
                break;
            }
            const unsigned int a = gRead % kRing, b = (gRead + 1) % kRing;
            const float t = (float)gSourcePos;
            left[i] = (gRing[a * 2] + (gRing[b * 2] - gRing[a * 2]) * t) * scale;
            right[i] = (gRing[a * 2 + 1] + (gRing[b * 2 + 1] - gRing[a * 2 + 1]) * t) * scale;
            gSourcePos += gStep;
            while (gSourcePos >= 1.0) {
                gSourcePos -= 1.0;
                ++gRead;
            }
        }
        __sync_synchronize();
        xsdk_audio_queue_frame();
        if (++frames % (188 * 60) == 0) {
            XsdkAudioStats st;
            xsdk_audio_stats(&st);
            recomp_log("audio: %u frames played, %u silent, fewest queued %u, longest wait %u us, starved %u",
                       (unsigned)st.played, (unsigned)st.silent, (unsigned)st.fewest_queued, (unsigned)st.longest_wait_us, starved);
        }
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------ watchdog
// the title's free physical memory (the frame log lines): what the console has left after the XEX, the guest
// heap committed so far, the GPU's images and buffers
uint32_t FreeMemory() {
    MM_QUERY_STATISTICS_RESULT st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    return NT_SUCCESS(MmQueryStatistics(&st)) ? st.title.available_pages * 4096u : 0;
}

// the C heap newlib took from the kernel (it never gives back below its top) and the big blocks beside it
uint32_t HostHeapBytes() { return (uint32_t)mallinfo().arena + (uint32_t)spire_big_bytes(); }
void HostHeapParts(uint32_t* arena, uint32_t* inUse, uint32_t* big, uint32_t* fallbacks, uint32_t* fallbackBytes) {
    struct mallinfo m = mallinfo();
    *arena = (uint32_t)m.arena;
    *inUse = (uint32_t)m.uordblks;
    *big = (uint32_t)spire_big_bytes();
    size_t n = 0, bytes = 0;
    spire_big_fallbacks(&n, &bytes);
    *fallbacks = (uint32_t)n;
    *fallbackBytes = (uint32_t)bytes;
}

void Quit() {
    vf_drain();                         // the files the game wrote reach the drive
    recomp_log_drain();
    host_before_exit();
    _exit(0);
}

// Before the title ends (host_before_exit): the audio client goes back to XAudio and the GPU finishes what it was
// given. xsdk's _exit hands back the present, the display and the GPU, but the audio render client stayed registered,
// and the kernel's audio thread calls a title's client every 5.33 ms with frames in the title's memory. The user's
// converted copy (2026-12-01): exited to the dashboard, the next start froze at the file select with its text
// corrupted (the Guide dead too); a cold boot started cleanly.
void BeforeExit() {
    if (gAudioRunning) {
        gAudioRunning = false;
        (void)xsdk_audio_close();
    }
    gl_vk_finish_if_gl_thread();
}

// The GPU's command processor: its ring's read and write pointers (registers as xsdk's gpu_private.h maps them,
// R500's CP_RB_RPTR and CP_RB_WPTR). The read pointer standing still under a write pointer ahead of it: the GPU stopped.
enum { kCpRbRptr = 0x01C4, kCpRbWptr = 0x01C5 };
uint32_t GpuRegister(uint32_t index) { return ((volatile uint32_t*)0x7FC80000)[index]; }

// the flight recorder's status lines (gl_vk.cpp): the threads' heartbeats, then the GPU's ring
void FlightStatus(char* out, size_t size) {
    const uint32_t watchdog = g_watchdogTicks, reporter = g_reporterTicks, fed = g_fedFrames;
    const uint32_t read = GpuRegister(kCpRbRptr), write = GpuRegister(kCpRbWptr);
    snprintf(out, size, "heartbeats: the watchdog %u, the reporter %u, the audio feeder's frames %u; the GPU's ring read %u, "
             "write %u", watchdog, reporter, fed, read, write);
}

// ---- stalls: no frame for 5 s or more
// Console boot 45 froze at a Continue's load and left nothing: no watchdog line, though the watchdog logs one every
// 5 s without frames. Its lines went through recomp_log (the log's lock, the C heap, the writer thread) into the FAT
// driver's cache, and a console switched off loses what the cache held; a lock or the C heap held by a stuck thread
// would have stopped the watchdog too, and with it Back + Start. Now:
//   - the watchdog's own loop takes no lock and writes nothing: the pads, the frame count, and the title's end after
//     ISAAC360_STALL_QUIT_S (default 60, 0: never) seconds without a frame (the longest a console load has run without
//     one is ~20 s: the first frames at start-up), back to the dashboard instead of a frozen picture;
//   - the reporter, a thread beside it, writes each stall's report into isaac360_stall.log (a file of its own,
//     flushed to the drive after each part) and default.log: where the game's thread is in host code (g_mainStep), each
//     guest thread's shim and stack, which locks are taken, then whether the C heap answers (a malloc; if it never
//     does, the file ends at the question), and only then into isaac360.log as before.
enum { kStallReport = 5000, kStallLines = 10 };
std::atomic<uint32_t> g_reportAsk(0), g_reportDone(0);   // reports asked for and written
volatile int g_reportStill = 0;                          // the stall's ms, and its frame, for the asked report
volatile uint32_t g_reportFrame = 0;
volatile int g_reportQuit = 0;                           // the title ends: >0 a stall of that many s, -1 Back + Start
int g_stallFd = -1;
int g_stallReports = 0;
char g_stallLines[kStallLines][512];                     // a report's thread lines, for isaac360.log after
int g_stallLineCount = 0;

// the stall file first: xsdk's log takes its lock (a critical section held across the line's format and write), and
// a thread stuck holding it (console boot 57) kept every report, and the title's end, from the drive
void StallWrite(const char* line) {
    if (g_stallFd < 0) {
        g_stallFd = open("isaac360_stall.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (g_stallFd >= 0) {
            char head[160];
            int n = snprintf(head, sizeof(head), "isaac360 %s: stalls (no frame for %d ms or more)\n", ISAAC_GIT_COMMIT,
                             (int)kStallReport);
            (void)!write(g_stallFd, head, (size_t)n);
        }
    }
    if (g_stallFd >= 0) {
        (void)!write(g_stallFd, line, strlen(line));
        (void)!write(g_stallFd, "\n", 1);
    }
}

void StallLine(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void StallLine(const char* fmt, ...) {
    char buf[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    StallWrite(buf);
}

void StallSync() {
    if (g_stallFd >= 0) fsync(g_stallFd);
}

void StallThreadLine(const char* line) {
    StallWrite(line);
    if (g_stallLineCount < kStallLines) {
        strncpy(g_stallLines[g_stallLineCount], line, sizeof(g_stallLines[0]) - 1);
        g_stallLines[g_stallLineCount][sizeof(g_stallLines[0]) - 1] = 0;
        ++g_stallLineCount;
    }
}

// the title is ending: the last lines to the drive (here, not on the watchdog, which leaves after 3 s whatever the
// drive does)
void FinalFlush() {
    recomp_log_try_drain(1500);
    xsdk_log_close();
}

void StallReport(int still, uint32_t frame, int quit) {
    if (quit < 0) {
        xsdk_log_write("no frame ended within 3 s of the quit: quitting from the watchdog");
        FinalFlush();
        return;
    }
    if (quit > 0) {
        StallLine("stall: no frame for %d s at frame %u: the title ends, back to the dashboard (ISAAC360_STALL_QUIT_S=%d; "
                  "0 waits on)", still / 1000, frame, quit);
        StallSync();
        FinalFlush();
        return;
    }
    uint64_t opens, bytes, disk;
    vf_stats(&opens, &bytes, &disk);
    const char* step = g_mainStep;
    // first what needs nothing but memory, on the drive before anything that may wait (the kernel's memory
    // statistics, the GPU's registers): console boots 57 and 58 froze with no report at all
    StallLine("stall %d: no frame for %d ms at frame %u; heap %u MB, %llu opens, read %llu MB (%llu MB from the drive)",
              ++g_stallReports, still, frame, guest_heap_used() >> 20, (unsigned long long)opens,
              (unsigned long long)(bytes >> 20), (unsigned long long)(disk >> 20));
    StallLine("  the game's thread in host code: %s", step ? step : "nothing marked (game code, or a shim below)");
    StallLine("  heartbeats: the watchdog %u, the reporter %u, the audio feeder's frames %u", g_watchdogTicks,
              g_reporterTicks, g_fedFrames);
    StallSync();
    StallLine("  the GPU's ring: read %u, write %u", GpuRegister(kCpRbRptr), GpuRegister(kCpRbWptr));
    StallSync();
    StallLine("  free memory %u MB", FreeMemory() >> 20);
    StallSync();
    g_stallLineCount = 0;
    recomp_sample_threads(StallThreadLine);
    char locks[400];
    recomp_lock_states(locks, sizeof(locks));
    StallLine("  locks: %s", locks);
    const int bigHolder = spire_big_lock_holder();
    StallLine("  spin locks: the big blocks' %s (hardware thread %d), the guest atomics' %s", bigHolder == -2 ? "free" : "held",
              bigHolder, x86_lock_held() ? "held" : "free");
    StallSync();
    StallLine("  the C heap: asked for a block...");
    StallSync();
    void* volatile probe = malloc(64);               // volatile: GCC drops a malloc whose block nothing uses
    free(probe);
    StallLine("  the C heap: answered");
    StallSync();
    // the log as before, now that the C heap answers, if its lock is free (else it is the stuck one)
    char logLock[400];
    recomp_lock_states(logLock, sizeof(logLock));
    if (strncmp(logLock, "the log's free", 14) != 0) return;
    recomp_log("watchdog: no frame for %d ms at frame %u; heap %u MB, free %u MB, %llu opens, read %llu MB (%llu MB from "
               "the drive); the game's thread in host code: %s", still, frame, guest_heap_used() >> 20,
               FreeMemory() >> 20, (unsigned long long)opens, (unsigned long long)(bytes >> 20),
               (unsigned long long)(disk >> 20), step ? step : "nothing marked");
    for (int i = 0; i < g_stallLineCount; ++i) recomp_log("%s", g_stallLines[i]);
    recomp_log("  locks: %s", locks);
}

void* Reporter(void*) {
    xsdk_thread_move(5);
    uint32_t done = 0;
    for (;;) {
        timespec ts = {0, 50000000};
        nanosleep(&ts, 0);
        ++g_reporterTicks;
        const uint32_t ask = g_reportAsk.load();
        if (ask == done) continue;
        done = ask;
        StallReport(g_reportStill, g_reportFrame, g_reportQuit);
        g_reportDone.store(done);
    }
    return 0;
}

void AskReport(int still, uint32_t frame, int quit) {
    g_reportStill = still;
    g_reportFrame = frame;
    g_reportQuit = quit;
    g_reportAsk.fetch_add(1);
}

// the title ends once the reporter has flushed the logs, or after 3 s. A report that never reached the drive means the
// drive is stuck: xsdk's _exit writes its log line and closes the log before handing the title back, and blocked
// there (console boot 57 froze silently in a floor's load, no stall report written, the watchdog's end never came;
// boot 45 likewise). Then the title goes back to the dashboard as the fault handler does, with no drive write.
[[noreturn]] void EndTitle(int still, uint32_t frame, int quit, int code) {
    host_before_exit();                              // the audio client (not the GPU: this is the watchdog's thread)
    AskReport(still, frame, quit);
    const uint32_t asked = g_reportAsk.load();
    for (int i = 0; i < 60 && g_reportDone.load() != asked; ++i) {
        timespec wait = {0, 50000000};
        nanosleep(&wait, 0);
    }
    if (g_reportDone.load() != asked) {
        XamLoaderTerminateTitle();
        for (;;) {
            timespec wait = {1, 0};
            nanosleep(&wait, 0);
        }
    }
    _exit(code);
}

void* Watchdog(void*) {
    xsdk_thread_move(5);
    static const int quitAfterS = getenv("ISAAC360_STALL_QUIT_S") ? atoi(getenv("ISAAC360_STALL_QUIT_S")) : 60;
    uint32_t last = gl_frame_count(), guideLast = last;
    int still = 0, quitHeld = 0, quitWaited = 0, guideStill = 0;
    for (;;) {
        timespec ts = {0, 100000000};
        nanosleep(&ts, 0);
        // Back + Start on any pad for two seconds
        uint16_t held = 0;
        for (int i = 0; i < 4; ++i) {
            HostPad p;
            memset(&p, 0, sizeof(p));
            if (ReadPad(i, &p)) held |= p.buttons;
        }
        const bool guide = xsdk_system_ui_open();
        quitHeld = !guide && (held & 0x0020) && (held & 0x0010) ? quitHeld + 1 : 0;
        if (quitHeld >= 20 && !g_quitRequested.load()) {
            g_quitRequested.store(true);             // first: a log stuck behind a lock must not keep the game running
            xsdk_log_write("Back + Start held, quitting");
        }
        // a game that doesn't reach its frame's end (loading, stuck) goes anyway
        if (g_quitRequested.load() && ++quitWaited > 30) EndTitle(still, gl_frame_count(), -1, 0);
        ++g_watchdogTicks;
        uint32_t f = gl_frame_count();
        // the Guide open while frames have stopped: the last picture shown again (shims_gl.cpp keep-alive)
        guideStill = f != guideLast ? 0 : guideStill + 100;
        guideLast = f;
        gl_keep_alive_ask(guide && guideStill >= 300);
        if (f != last || guide) {                    // the Guide open: the game may wait for it
            // the frame lines' lowest free memory, loads included; not while frames stop, so a stall never waits here
            // on the kernel's memory statistics
            gl_note_free_memory(FreeMemory());
            last = f;
            still = 0;
            continue;
        }
        still += 100;
        if (quitAfterS > 0 && still >= quitAfterS * 1000) EndTitle(still, f, quitAfterS, 5);
        if (still % kStallReport == 0) AskReport(still, f, 0);   // loading slowly or stuck: where it is
    }
    return 0;
}

void ReadArgs(std::vector<std::string>& args) {
    FILE* f = fopen("isaac360_args.txt", "rb");
    if (!f) return;
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    for (char* t = strtok(buf, " \t\r\n"); t; t = strtok(0, " \t\r\n")) args.push_back(t);
}

int gExitCode = 0;

void* GameMain(void*) {
    ThreadStarted("main");
    RecompConfig cfg;
    cfg.gameDir = "game";
    cfg.saveDir = "save";
    cfg.dllDir = "dlls";
    cfg.memSize = 320u << 20;                        // address space; only the heap the game uses is committed
    cfg.logPath = "isaac360.log";
    cfg.reserveMemory = ReserveMemory;
    cfg.commitMemory = CommitMemory;
    cfg.decommitMemory = DecommitMemory;
    cfg.freeMemory = FreeMemory;
    cfg.threadStarted = ThreadStarted;
    std::vector<std::string> args;
    ReadArgs(args);
    setenv("ISAAC360_OUT_DIR", ".", 1);
    for (size_t i = 0; i < args.size(); ++i) {
        size_t eq = args[i].find('=');
        if (args[i] == "--mem" && i + 1 < args.size()) cfg.memSize = (uint32_t)atoi(args[++i].c_str()) << 20;
        // --save DIR: another save folder (the stress test's save_stress: a fresh save, the player's own untouched)
        else if (args[i] == "--save" && i + 1 < args.size()) cfg.saveDir = args[++i];
        else if (eq != std::string::npos && eq > 0) setenv(args[i].substr(0, eq).c_str(), args[i].c_str() + eq + 1, 1);
    }
    // newlib's heap by call site until frame 3 (big_alloc.c), logged at frame 3 and later (shims_gl.cpp)
    if (getenv("ISAAC360_ALLOC_SITES") && atoi(getenv("ISAAC360_ALLOC_SITES"))) {
        spire_alloc_sites_start();
        g_hostAllocSites = spire_alloc_sites_dump;
    }
    mkdir(cfg.saveDir.c_str(), 0777);
    // The game lays out for a 960x540 picture, as on a PC at 1920x1080, which it draws there with each pixel doubled:
    // at 1280x720 it takes its small-screen HUD (larger outlined icons) and scales an 852x480 picture by 1.5 into
    // uneven pixels. A 960x540 window gets the 1080p layout without the 1080p frame (8 MB, and targets past eDRAM
    // that vulkan4xenon draws in bands). On a 1080p output the display's front buffer is 1920x1080 shown 1:1 and
    // the present pass (shaders.py PRESENT_FS) gives each pixel an exact 2x2, the PC's 1080p picture; elsewhere it
    // grows the picture to 1280x720, each output pixel the area-weighted average of the pixels under it, which the
    // display scales to the output. Cutscenes draw at the window's size too. isaac360_args.txt can say
    // ISAAC360_WINDOW=1920x1080 or 1280x720, and ISAAC360_DISPLAY=720p for 1280x720 on every output (boot 14's picture).
    setenv("ISAAC360_WINDOW", "960x540", 0);
    const char* display = getenv("ISAAC360_DISPLAY");
    v4x_set_display_output(!(display && !strcmp(display, "720p")));
#ifdef XSDK_DISPLAY_HAS_INTERLACE_VARIANT
    // interlace.txt beside the XEX: how 1280x720 is scaled onto a 1080i or 480i output, for trying the alternatives
    // on a console (xsdk/display.h, xsdk_display_interlace_variant), one number such as 0x22. Without it the scaling
    // follows the kernel's own at 1080i, and the kernel sets it at 480i and 576i (0x100 there: the SDK's two taps
    // instead); progressive outputs never read it. Set before the GL layer opens the display.
    if (FILE* q = fopen("interlace.txt", "rb")) {
        char text[32] = {0};
        size_t n = fread(text, 1, sizeof(text) - 1, q);
        fclose(q);
        text[n] = 0;
        unsigned long variant = strtoul(text, 0, 0);
        xsdk_display_interlace_variant((uint32_t)variant);
        xsdk_log_write("interlace.txt: interlaced outputs scaled by variant 0x%lX", variant);
    }
#endif

    GlVkHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.getInstanceProcAddr = vkGetInstanceProcAddr;
    hooks.surfaceExtension = VK_KHR_DISPLAY_EXTENSION_NAME;
    hooks.createSurface = CreateSurface;
    gl_vk_configure(hooks);
    g_hostPadSource = ReadPad;
    g_hostFreeMemory = FreeMemory;
    g_hostHeapBytes = HostHeapBytes;
    g_hostHeapParts = HostHeapParts;
    g_hostQuit = Quit;
    g_hostBeforeExit = BeforeExit;
    gl_vk_flight_status(FlightStatus);
    if (ReserveTake() < 0) recomp_log("memory: no memory for the emergency reserve at start-up");
    {
        // the title's address space (767 MB): newlib's heap's share (big_alloc.c's sbrk), the guest's, the rest
        MM_QUERY_STATISTICS_RESULT st;
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        if (NT_SUCCESS(MmQueryStatistics(&st)))
            recomp_log("memory: address space %u MB reserved of %u (newlib's heap may grow to %u MB), %u MB free",
                       st.title.reserved_virtual_memory_bytes >> 20, st.title.total_virtual_memory_bytes >> 20,
                       (unsigned)(spire_sbrk_reserved() >> 20), st.title.available_pages >> 8);
    }
    g_hostReserveRelease = ReserveRelease;
    g_hostReserveTake = ReserveTake;
    g_hostReserveUses = ReserveUses;
    spire_alloc_failed = ReserveReleaseC;

    pthread_t watchdog, reporter;
    if (pthread_create(&reporter, 0, Reporter, 0) == 0) pthread_detach(reporter);
    if (pthread_create(&watchdog, 0, Watchdog, 0) == 0) pthread_detach(watchdog);
    xsdk_system_ui_open();                           // starts listening for the Guide

    shims_register_all();
    gExitCode = recomp_run(cfg);
    recomp_log("exit %d", gExitCode);
    recomp_log_drain();
    return 0;
}

}  // namespace

// OpenAL's mixer output (shims_al.cpp)
void audio_out_open(int rate) {
    if (gAudioRunning) return;
    gStep = (double)rate / 48000.0;
    if (xsdk_audio_open(12) != 0) {
        recomp_log("audio: no audio output");
        return;
    }
    gAudioRunning = true;
    pthread_t t;
    if (pthread_create(&t, 0, Feed, 0) != 0) {
        gAudioRunning = false;
        recomp_log("audio: no feeder thread");
        return;
    }
    pthread_detach(t);
    recomp_log("audio: xsdk feeder, %d Hz mix resampled to 48 kHz, 12 frames ahead", rate);
}

// blocks while the ring is full, so the mixer runs at the output's pace (unused while the feeder pulls)
void audio_out_submit(const int16_t* stereo, int frames) {
    if (!gAudioRunning || frames <= 0) return;
    while (gAudioRunning && Filled() + (unsigned int)frames > (unsigned int)kRing) {
        timespec ts = {0, 2000000};
        nanosleep(&ts, 0);
    }
    RingPut(stereo, frames);
}

// the feeder mixes on demand: the mixer thread hands it the mix and stops
bool audio_out_pull(void (*mix)(int16_t* stereo, int frames)) {
    if (!gAudioRunning) return false;
    __sync_synchronize();
    gMixPull = mix;
    return true;
}

// ------------------------------------------------------------------------------------------------ CPU faults
// xsdk catches no fault: a fault on the console either went back to the dashboard or froze it with the log cut short
// (console boot 37: a freeze at an exit to the menu, nothing logged). As forever360 did (its rehost_xsdk.c, hardware-
// verified): RtlSetVectoredExceptionHandler (xboxkrnl ordinal 0x36D), given the handler as both arguments, has the
// kernel call it on the faulting thread with its first argument pointing to { record, context }; the record is
// Windows' EXCEPTION_RECORD, the context holds IAR at 0x08, LR at 0x0C and r0-r31 as doublewords from 0x18. Only a
// fault of the title's own code is taken (the kernel and XAM raise exceptions of their own and take them, and ending
// the title inside a kernel call can stop the console): one report to the SDK's log (default.log), the log closed so
// it reaches the drive, and back to the dashboard. The addresses are the XEX's: the build's isaac360.map names them.
namespace {
volatile uint32_t g_inFault = 0;
uint32_t fault_rd32(uint32_t a) { return *(volatile const uint32_t*)(uintptr_t)a; }
uint32_t fault_gpr(uint32_t ctx, unsigned r) { return fault_rd32(ctx + 0x18 + 8 * r + 4); }
bool fault_code(uint32_t code) {
    switch (code) {
    case 0xC0000005u: case 0xC000001Du: case 0xC0000096u: case 0x80000002u: case 0x80000001u:
    case 0xC0000094u: case 0xC0000095u: case 0xC00000FDu: case 0xC0000025u: case 0xC0000026u:
        return true;
    default:
        return code >= 0xC000008Cu && code <= 0xC0000093u;   // floating point
    }
}
bool title_code(uint32_t iar) { return iar < 0x80000000u || iar >= 0x82000000u; }

int32_t FaultHandler(uint32_t first, uint32_t, uint32_t, uint32_t) {
    const uint32_t rec = fault_rd32(first), ctx = fault_rd32(first + 4);
    const uint32_t code = fault_rd32(rec), nparams = fault_rd32(rec + 16);
    const uint32_t p0 = nparams > 0 ? fault_rd32(rec + 20) : 0, p1 = nparams > 1 ? fault_rd32(rec + 24) : 0;
    const uint32_t iar = fault_rd32(ctx + 0x08), lr = fault_rd32(ctx + 0x0C);
    if (!fault_code(code) || !title_code(iar)) return 0;                       // theirs: searched on
    if (__atomic_exchange_n(&g_inFault, 1u, __ATOMIC_ACQUIRE)) return 0;       // one report
    xsdk_log_write("fault: code %08X at %08X, lr %08X; %s %08X; hardware thread %u, frame %u", (unsigned)code,
                   (unsigned)iar, (unsigned)lr, code == 0xC0000005u ? (p0 ? "a write to" : "a read of") : "parameter",
                   (unsigned)(nparams > 1 ? p1 : p0), (unsigned)xsdk_thread_hardware_thread(), gl_frame_count());
    xsdk_log_write("fault: r1 %08X r3 %08X r4 %08X r5 %08X r6 %08X r7 %08X r8 %08X r9 %08X r10 %08X r11 %08X",
                   (unsigned)fault_gpr(ctx, 1), (unsigned)fault_gpr(ctx, 3), (unsigned)fault_gpr(ctx, 4),
                   (unsigned)fault_gpr(ctx, 5), (unsigned)fault_gpr(ctx, 6), (unsigned)fault_gpr(ctx, 7),
                   (unsigned)fault_gpr(ctx, 8), (unsigned)fault_gpr(ctx, 9), (unsigned)fault_gpr(ctx, 10),
                   (unsigned)fault_gpr(ctx, 11));
    // the back chain of the host frames (each stwu keeps the caller's frame at 0, its LR at 4 of the caller's frame)
    uint32_t frame = fault_gpr(ctx, 1);
    for (int i = 0; i < 10 && frame >= 0x00070000u && frame < 0x7FFF0000u && !(frame & 3); ++i) {
        uint32_t next = fault_rd32(frame);
        if (next <= frame || next - frame > 0x40000u || next >= 0x7FFF0000u) break;
        xsdk_log_write("fault: frame %08X returns to %08X", (unsigned)next, (unsigned)fault_rd32(next + 4));
        frame = next;
    }
    xsdk_log_write("fault: ending the title");
    xsdk_log_close();                                    // the lines reach the drive before the title ends
    XamLoaderTerminateTitle();
    return 0;
}

void InstallFaultHandler() {
    HANDLE kernel = 0;
    void* set = 0;
    const uint32_t err = XexGetModuleHandle("xboxkrnl.exe", &kernel);
    if (err != 0 || XexGetProcedureAddress(kernel, 0x36D, &set) < 0 || !set) {
        xsdk_log_write("fault: no RtlSetVectoredExceptionHandler (0x%08X): faults stay silent", (unsigned)err);
        return;
    }
    typedef uint32_t (*SetHandler)(uint32_t first, uint32_t handler);
    const uint32_t h = (uint32_t)(uintptr_t)FaultHandler;
    ((SetHandler)set)(h, h);
}

// The kernel forgets a title's video mode when the title ends but leaves the output in it. A D3D title sets the output
// back to the kernel's mode as its device starts (XAM's VideoModeInitialize calls VdSetDisplayMode); xsdk at our pin
// doesn't, so after a title that left another mode the display would open for the mode the kernel reports and no
// vblank come: Balatro360 hung at its splash that way (its issues #5 and #7). The same call as its
// takeKernelVideoMode, from xenosworks/xsdk#22, made before anything opens the display. The 0x40000000 flag stays as
// the output has it (bit 0 of register 0x1E4E).
void TakeKernelVideoMode() {
    volatile uint32_t* const regs = (volatile uint32_t*)0x7FC80000;
    const uint32_t kViewportSize = 0x1961;               // AVIVO_D1MODE_VIEWPORT_SIZE
    const uint32_t kModeFlag = 0x1E4E;
    const uint32_t before = regs[kViewportSize];
    if (!before) return;                                 // no display controller
    const uint32_t flags = (regs[kModeFlag] & 1) ? 0x40000000u : 0u;
    const uint32_t result = VdSetDisplayMode(flags);
    const uint32_t after = regs[kViewportSize];
    xsdk_log_write("display: VdSetDisplayMode(0x%08X) = 0x%08X, viewport %ux%u%s%ux%u", (unsigned)flags,
                   (unsigned)result, (unsigned)(before >> 16), (unsigned)(before & 0xFFFF),
                   before == after ? ", unchanged at " : ", now ", (unsigned)(after >> 16), (unsigned)(after & 0xFFFF));
}
}  // namespace

int main() {
    InstallFaultHandler();
    TakeKernelVideoMode();
    // the game runs on a thread with a large stack: translated functions keep the guest's registers in locals
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
    pthread_t game;
    if (pthread_create(&game, &attr, GameMain, 0) != 0) GameMain(0);
    else pthread_join(game, 0);
    fflush(stdout);
    host_before_exit();
    _exit(gExitCode);
}
