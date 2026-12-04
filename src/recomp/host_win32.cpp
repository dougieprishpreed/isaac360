// Windows host of the recompiled game (docs/RECOMP_PLAN.md): runs the translated isaac-ng.exe from the user's
// game folder. Test runs stay hidden and muted (the platform shims honour ISAAC360_HIDDEN / ISAAC360_MUTE).
//   isaac360_recomp.exe [--game game] [--mem 512] [--log build/recomp/run.log] [--hidden] [--vk]
// --vk (or ISAAC360_GL=vk) draws through the console's GL-on-Vulkan layer (gl_vk.cpp, headless) instead of
// passing GL to the host driver.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "runtime.h"
#include "gl_vk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <string>

void shims_register_all();

// audio output: test runs are muted (the mixer still runs in real time); TODO waveOut for interactive runs.
// ISAAC360_AUDIO_DUMP=path.wav keeps what the mixer puts out (16-bit stereo) for checks.
static FILE* g_audioDump = 0;
static uint32_t g_audioFrames = 0;
static int g_audioRate = 44100;
static void audio_dump_header() {
    uint32_t bytes = g_audioFrames * 4;
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    uint32_t v = 36 + bytes;
    memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v = 16;
    memcpy(h + 16, &v, 4);
    uint16_t s = 1;
    memcpy(h + 20, &s, 2);
    s = 2;
    memcpy(h + 22, &s, 2);
    v = (uint32_t)g_audioRate;
    memcpy(h + 24, &v, 4);
    v = (uint32_t)g_audioRate * 4;
    memcpy(h + 28, &v, 4);
    s = 4;
    memcpy(h + 32, &s, 2);
    s = 16;
    memcpy(h + 34, &s, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &bytes, 4);
    fseek(g_audioDump, 0, SEEK_SET);
    fwrite(h, 1, 44, g_audioDump);
    fseek(g_audioDump, 0, SEEK_END);
}
void audio_out_open(int rate) {
    g_audioRate = rate;
    const char* dump = getenv("ISAAC360_AUDIO_DUMP");
    if (dump && !g_audioDump && (g_audioDump = fopen(dump, "wb+")) != 0) audio_dump_header();
}
// the PC's mixer paces itself (shims_al.cpp mixer_thread), so its dumps follow the game's timeline
bool audio_out_pull(void (*)(int16_t*, int)) { return false; }
void audio_out_submit(const int16_t* stereo, int frames) {
    if (!g_audioDump || frames <= 0) return;
    fwrite(stereo, 4, (size_t)frames, g_audioDump);
    g_audioFrames += (uint32_t)frames;
    if (g_audioFrames % (g_audioRate / 2) < (uint32_t)frames) audio_dump_header();   // twice a second
}

static void log_line(const char* line) { recomp_log("%s", line); }

uint32_t gl_frame_count();                          // shims_gl.cpp

// ISAAC360_GIVE_BACK=1: guest memory reserved and committed as on the console, and the free memory reported short,
// so the guest heap gives its free runs back at every big allocation (runtime.cpp's give_back_runs): a read of a
// page given back faults here (host_fault) where the console would freeze
static uint8_t* reserve_memory(uint32_t size) { return (uint8_t*)VirtualAlloc(0, size, MEM_RESERVE, PAGE_READWRITE); }
// ISAAC360_MEMORY_LIMIT_MB=N (with ISAAC360_GIVE_BACK=1, a test of the console's limits): a guest commit is refused
// while the guest memory committed and the GL layer's images would pass N MB together, as the console's physical
// memory, which both draw on, runs out (console boot 35: the menu's load after a run)
uint64_t gl_vk_image_bytes();                       // gl_vk.cpp
static uint64_t g_committedGuest = 0;
static bool commit_memory(uint8_t* base, uint32_t offset, uint32_t size) {
    static const uint64_t limit = (uint64_t)(getenv("ISAAC360_MEMORY_LIMIT_MB") ? atoi(getenv("ISAAC360_MEMORY_LIMIT_MB")) : 0) << 20;
    if (limit && g_committedGuest + gl_vk_image_bytes() + size > limit) {
        static int logged = 0;
        if (logged++ < 20)
            recomp_log("pc memory limit: a commit of %u KB refused (guest %u MB, images %u MB)", size >> 10,
                       (unsigned)(g_committedGuest >> 20), (unsigned)(gl_vk_image_bytes() >> 20));
        return false;
    }
    if (!VirtualAlloc(base + offset, size, MEM_COMMIT, PAGE_READWRITE)) return false;
    memset(base + offset, 0, size);
    g_committedGuest += size;
    return true;
}
static bool decommit_memory(uint8_t* base, uint32_t offset, uint32_t size) {
    if (!VirtualFree(base + offset, size, MEM_DECOMMIT)) return false;
    g_committedGuest -= size < g_committedGuest ? size : g_committedGuest;
    return true;
}
static uint32_t short_of_memory() { return 16u << 20; }
// ISAAC360_FREE_LIMIT_MB=N: the console's free memory as the GL layer and the frame lines see it (g_hostFreeMemory):
// N MB less the guest memory committed (with ISAAC360_GIVE_BACK=1, else the heap in use), the images and the packed
// and raw pixels the GL layer holds on the host, the parts that a load moves (console boot 38: the menu's load after
// a run took the console's free memory to none in the host heap)
extern uint32_t (*g_hostFreeMemory)();               // shims_gl.cpp
uint64_t gl_vk_packed_bytes();                       // gl_vk.cpp
// The console's emergency reserve (host_xsdk.cpp) as a count against that free memory, and ISAAC360_RESERVE_TEST=F:
// the watchdog's thread gives it away once frame F is reached, as an allocation on another thread that found no
// memory would (the GL layer's safe points then make room and take it back)
static std::atomic<bool> g_pcReserveHeld(true);
static std::atomic<uint32_t> g_pcReserveUses(0);
static uint32_t pc_free_memory() {
    static const uint64_t limit = (uint64_t)atoi(getenv("ISAAC360_FREE_LIMIT_MB")) << 20;
    uint64_t used = (g_committedGuest ? g_committedGuest : guest_heap_used()) + gl_vk_image_bytes() + gl_vk_packed_bytes() +
                    (g_pcReserveHeld.load() ? 8u << 20 : 0);
    return used < limit ? (uint32_t)(limit - used) : 0;
}
static bool pc_reserve_release() {
    if (!g_pcReserveHeld.exchange(false)) return false;
    g_pcReserveUses.fetch_add(1);
    return true;
}
static int pc_reserve_take() {
    if (g_pcReserveHeld.load()) return 0;
    g_pcReserveHeld.store(true);
    return 1;
}
static uint32_t pc_reserve_uses() { return g_pcReserveUses.load(); }
extern bool (*g_hostReserveRelease)();               // shims_gl.cpp
extern int (*g_hostReserveTake)();
extern uint32_t (*g_hostReserveUses)();

// ISAAC360_WATCH=OFFSET (hex): a hardware write watch on the player's object at that offset (the player as the looks
// trace last saw it, shims_looks.cpp), on the game's main thread: each write logged with the translated function that
// made it (dbghelp, the PDB) and the value written. A test tool for a field something writes that nothing traces.
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
uint32_t looks_player();                            // shims_looks.cpp
static HANDLE g_mainThread = 0;
static volatile uint32_t* g_watched = 0;
static LONG WINAPI watch_hit(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(e->ContextRecord->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    e->ContextRecord->Dr6 = 0;
    static int hits = 0;
    if (hits++ < 400) {
        char buf[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO* sym = (SYMBOL_INFO*)buf;
        memset(buf, 0, sizeof(buf));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        const char* name = SymFromAddr(GetCurrentProcess(), (DWORD64)e->ExceptionRecord->ExceptionAddress, &disp, sym)
                               ? sym->Name : "?";
        uint32_t v = *g_watched;
        float f;
        memcpy(&f, &v, 4);
        recomp_log("watch: frame %u, exe+%llx (%s+%llx) wrote %08x (%.3f)", gl_frame_count(),
                   (unsigned long long)((char*)e->ExceptionRecord->ExceptionAddress - (char*)GetModuleHandleA(0)), name,
                   (unsigned long long)disp, v, f);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static DWORD WINAPI watch_arm(void* arg) {
    uint32_t offset = (uint32_t)(uintptr_t)arg;
    uint32_t p = 0;
    while (!(p = looks_player())) Sleep(100);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), 0, TRUE);
    g_watched = (volatile uint32_t*)(g_mem + p + offset);
    AddVectoredExceptionHandler(1, watch_hit);
    SuspendThread(g_mainThread);
    CONTEXT ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    GetThreadContext(g_mainThread, &ctx);
    ctx.Dr0 = (DWORD64)(uintptr_t)g_watched;
    ctx.Dr7 = 1ull | (1ull << 16) | (3ull << 18);  // local 0, on writes, 4 bytes
    SetThreadContext(g_mainThread, &ctx);
    ResumeThread(g_mainThread);
    recomp_log("watch: the player %08x + %x (host %p) watched for writes", p, offset, (void*)g_watched);
    return 0;
}

// as on the console (host_xsdk.cpp): when no frame ends for 5 s, each guest thread's shim and stack, every 5 s
static DWORD WINAPI watchdog(void*) {
    uint32_t last = gl_frame_count();
    int still = 0;
    static const uint32_t reserveTest = getenv("ISAAC360_RESERVE_TEST") ? (uint32_t)atoi(getenv("ISAAC360_RESERVE_TEST")) : 0;
    bool reserveTested = false;
    // ISAAC360_KEEPALIVE_TEST=1: the console's Guide keep-alive (host_xsdk.cpp) as if the Guide were always open
    static const bool keepAliveTest = getenv("ISAAC360_KEEPALIVE_TEST") && atoi(getenv("ISAAC360_KEEPALIVE_TEST"));
    uint32_t keepLast = last;
    int keepStill = 0;
    for (;;) {
        Sleep(100);
        uint32_t f = gl_frame_count();
        if (keepAliveTest) {
            keepStill = f != keepLast ? 0 : keepStill + 100;
            keepLast = f;
            gl_keep_alive_ask(keepStill >= 300);
        }
        if (reserveTest && !reserveTested && f >= reserveTest && g_hostReserveRelease) {
            reserveTested = true;
            recomp_log("test: the emergency reserve given away at frame %u (%s)", f,
                       g_hostReserveRelease() ? "it was held" : "it wasn't held");
        }
        if (f != last) {
            last = f;
            still = 0;
            continue;
        }
        still += 100;
        if (still % 5000 == 0) {
            recomp_log("watchdog: no frame for %d ms at frame %u", still, f);
            recomp_sample_threads(log_line);
        }
    }
    return 0;
}

// a host fault nothing handled (a guest pointer gone wrong in translated code): where each guest thread was
static LONG WINAPI host_fault(EXCEPTION_POINTERS* e) {
    recomp_log("host fault %08lx at %p (exe +%llx; address %p)", e->ExceptionRecord->ExceptionCode,
               e->ExceptionRecord->ExceptionAddress,
               (unsigned long long)((char*)e->ExceptionRecord->ExceptionAddress - (char*)GetModuleHandleA(0)),
               e->ExceptionRecord->NumberParameters > 1 ? (void*)e->ExceptionRecord->ExceptionInformation[1] : 0);
    recomp_sample_threads(log_line);
    recomp_log_drain();
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char** argv) {
    SetUnhandledExceptionFilter(host_fault);
    RecompConfig cfg;
    cfg.gameDir = "game";
    cfg.saveDir = "build/recomp/save";
    cfg.dllDir = "build/recomp/dlls";
    cfg.memSize = 512u << 20;
    cfg.logPath = "build/recomp/run.log";
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--game") && i + 1 < argc) cfg.gameDir = argv[++i];
        else if (!strcmp(argv[i], "--mem") && i + 1 < argc) cfg.memSize = (uint32_t)atoi(argv[++i]) << 20;
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) cfg.logPath = argv[++i];
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) cfg.saveDir = argv[++i];
        else if (!strcmp(argv[i], "--hidden")) _putenv("ISAAC360_HIDDEN=1");
        else if (!strcmp(argv[i], "--vk")) _putenv("ISAAC360_GL=vk");
        else if (!strcmp(argv[i], "--data-overlay") && i + 1 < argc) cfg.dataOverlay = argv[++i];
    }
    const char* gl = getenv("ISAAC360_GL");
    if (gl && !strcmp(gl, "vk")) {
        HMODULE vulkan = LoadLibraryA("vulkan-1.dll");
        GlVkHooks hooks;
        memset(&hooks, 0, sizeof(hooks));
        hooks.getInstanceProcAddr = vulkan ? (PFN_vkGetInstanceProcAddr)GetProcAddress(vulkan, "vkGetInstanceProcAddr") : 0;
        hooks.validation = getenv("ISAAC360_VK_VALIDATION") != 0;
        gl_vk_configure(hooks);
    }
    if (getenv("ISAAC360_GIVE_BACK") && atoi(getenv("ISAAC360_GIVE_BACK"))) {
        cfg.reserveMemory = reserve_memory;
        cfg.commitMemory = commit_memory;
        cfg.decommitMemory = decommit_memory;
        cfg.freeMemory = short_of_memory;
    }
    if (getenv("ISAAC360_FREE_LIMIT_MB") && atoi(getenv("ISAAC360_FREE_LIMIT_MB")) > 0) {
        g_hostFreeMemory = pc_free_memory;
        g_hostReserveRelease = pc_reserve_release;
        g_hostReserveTake = pc_reserve_take;
        g_hostReserveUses = pc_reserve_uses;
    }
    shims_register_all();
    CreateThread(0, 0, watchdog, 0, 0, 0);
    if (const char* w = getenv("ISAAC360_WATCH")) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_mainThread, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        CreateThread(0, 0, watch_arm, (void*)(uintptr_t)strtoul(w, 0, 16), 0, 0);
    }
    int code = recomp_run(cfg);
    recomp_log_drain();
    return code;
}
