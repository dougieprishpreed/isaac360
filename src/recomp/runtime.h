// Host side of the recompiled game (docs/RECOMP_PLAN.md): guest memory and images, heap, threads, dispatch,
// imports. Shims (src/recomp/shims_*.cpp) use these helpers to read their arguments from the guest stack.
#ifndef ISAAC360_RECOMP_RUNTIME_H
#define ISAAC360_RECOMP_RUNTIME_H
#include "x86.h"
#include <memory>
#include <string>
#include <vector>

// guest address space
enum : uint32_t {
    kGuestImageBase = 0x00400000,
    kGuestHeapLow = 0x01000000,        // after isaac-ng.exe's image
    kThunkBase = 0xF0000000,           // import and host-callback thunks; never memory
    kThunkLimit = 0xF0100000,
};

typedef void (*ShimFn)(X86* c);
struct ShimDef {
    const char* name;                  // "kernel32.dll!GetTickCount" (dll lower case)
    ShimFn fn;
};
void shim_register(const ShimDef* defs, int count);
ShimFn shim_lookup(const std::string& fullname);
bool shim_module_known(const std::string& module);   // any import shim for "dll" (lower case, with .dll)   // a registered import shim by "dll!name"

// guest stack arguments of a stdcall/cdecl shim (the return address is at esp)
static inline uint32_t ARG(X86* c, int n) { return RD32(c->r[4] + 4 + 4 * n); }
static inline float ARGF(X86* c, int n) { return U2F(ARG(c, n)); }
static inline double ARGD(X86* c, int n) { uint64_t lo = ARG(c, n), hi = ARG(c, n + 1); return Q2D(lo | (hi << 32)); }
static inline void RET_STD(X86* c, int nargs, uint32_t v) { c->r[0] = v; c->r[4] += 4 + 4 * nargs; }
static inline void RET_CDECL(X86* c, uint32_t v) { c->r[0] = v; c->r[4] += 4; }
static inline void RET_CDECL64(X86* c, uint64_t v) { c->r[0] = (uint32_t)v; c->r[2] = (uint32_t)(v >> 32); c->r[4] += 4; }
static inline void RET_ST0(X86* c, double v) { X87_PUSH(c, v); c->r[4] += 4; }   // cdecl float/double result

// guest strings and buffers
std::string guest_str(uint32_t a, size_t max = 1 << 20);
std::u16string guest_wstr(uint32_t a);
void guest_write_str(uint32_t a, const std::string& s, uint32_t cap);
static inline void* G(uint32_t a) { return g_mem + a; }

// guest heap (16-byte aligned blocks)
uint32_t guest_malloc(uint32_t size);
void guest_free(uint32_t p);
void guest_heap_frame();                 // every 30 frames: free runs back to the console when memory is short
void guest_heap_give_back();             // the same check now, the heap epoch left as it is (gl_vk's reclaim)
bool guest_page_given(uint32_t a);       // on a page the heap gave back (host reads of freed memory check)
uint32_t guest_given_bytes();
uint32_t guest_realloc(uint32_t p, uint32_t size);
uint32_t guest_calloc(uint32_t n, uint32_t size);
uint32_t guest_block_size(uint32_t p);
uint32_t guest_heap_used();
uint32_t guest_heap_top();                  // the heap's high mark: the console commits up to it
// VirtualAlloc's reservations (runtime.cpp, "virtual memory"): from the top of guest memory down, 64 KB granular
uint32_t guest_vm_reserve(uint32_t want, uint32_t size);   // want 0: anywhere; the base, or 0
bool guest_vm_commit(uint32_t a, uint32_t size);          // fresh pages zero
bool guest_vm_decommit(uint32_t a, uint32_t size);        // size 0: to the reservation's end
bool guest_vm_release(uint32_t a);                        // a: the reservation's base
int guest_vm_query(uint32_t a, uint32_t* allocBase, uint32_t* base, uint32_t* size);   // 0 free, 1 reserved, 2 committed
uint32_t guest_vm_committed_bytes();
struct GuestHeapStats {
    uint64_t allocs, big, scanned;            // all, over 2 KB (first fit), free runs looked at for those
    uint32_t freeRuns;                        // free runs over 2 KB now
};
void guest_heap_stats(GuestHeapStats* out);
// where the guest heap's memory is (the memory parts lines, shims_gl.cpp): bytes in its small-block slabs (blocks of
// 256 bytes and less, no header) and how much of them is in use, free blocks waiting in the small lists, free
// runs, and the runs' pages given back to the console
struct GuestHeapParts {
    uint64_t slabs, slabUsed, smallFree, runsFree, given, top;
};
void guest_heap_parts(GuestHeapParts* out);
// ISAAC360_HEAP_CHECK=1 (runtime.cpp): guard bytes, freed blocks filled and held back; the shims say where a block
// was made or freed ("made from", "freed from") for its reports
bool guest_heap_checking();
void guest_heap_note(uint32_t p, const char* what, const std::string& where);

// call a guest function from host code (window procedures, thread entries, callbacks): pushes the arguments
// right to left and a host return marker; stdcall callees pop their own arguments, cdecl ones are popped here.
uint32_t guest_call(X86* c, uint32_t fn, int nargs, const uint32_t* args, bool stdcall);

// a host function callable from guest code at a thunk address (callbacks the shims hand out)
uint32_t thunk_for(ShimFn fn, const char* name);
const char* current_thunk_name();       // the import or thunk being run (for shared trap shims)
void guest_set_thunk_name(X86* c, const char* name);   // as a return to that import would (native Lua's errors)
bool shims_lua_native();
uint64_t shims_lua_alloc_calls();
// the game's per-frame collector steps (lastKB: the step it asked for) and the heap its GCCOUNT calls saw
struct LuaGcStats { uint64_t ns; uint32_t steps, lastKB, cycles, heapKB, heapMaxKB; };
void shims_lua_gc_stats(LuaGcStats* out, bool restartMax);   // restartMax: heapMaxKB starts again from now   // native Lua's allocator calls so far (allocations, growths, frees)                 // shims_lua.cpp: native Lua serves the game's Lua imports (ISAAC360_NATIVE_LUA)
double recomp_seconds_running();          // seconds since the program started (its static initialisers)

// threads: the context of the calling host thread
X86* current_cpu();
// what a guest thread keeps beside its CPU state (no thread_local: on the console each access is a call)
struct GuestThread {
    const char* thunkName;                  // the import or thunk it is in
    int sampleSlot;                         // its slot in the profiler and watchdog samples, or -1
    uint32_t id;                            // from 1: the owner its critical sections record (guest_lock.h)
    uint32_t tls[128];                      // TlsGetValue / TlsSetValue slots (more go to a map)
    X86Jmp* jmps;                           // its live setjmp records, outermost first (x86_setjmp_at)
    int jmpCount;
    uint32_t hostCalls;                     // guest_call depth: a longjmp never skips a host function
};
[[noreturn]] void recomp_longjmp(X86* c, uint32_t buf, uint32_t value);
GuestThread* guest_thread(X86* c);
uint32_t thread_create(uint32_t entry, uint32_t arg, uint32_t* tid_out);   // returns a handle
X86* cpu_new_thread();

// [a, a + n) lies inside guest memory, without wrapping ("a + n > g_mem_size" passed a = 0xFFFFFFFF; console boot 48)
inline bool guest_span(uint32_t a, uint32_t n) { return a < g_mem_size && g_mem_size - a >= n; }
void recomp_log(const char* fmt, ...);
void recomp_log_drain();                    // waits until the log writer has written every line
// the console's watchdog: as recomp_log_drain, but it never waits more than ms for the log's lock either (false: the
// lock stayed taken, or lines are still unwritten)
bool recomp_log_try_drain(int ms);
// the locks a stalled game may be stuck behind, each "free" or "taken" (the watchdog's stall report)
void recomp_lock_states(char* out, size_t size);
// What the game's thread (the GL thread) is doing in host code that may wait: the GPU, the display, the texture
// packer, the loading screen's present. The watchdog's stall report names it; MainStep sets it for a scope.
extern const char* volatile g_mainStep;
struct MainStep {
    const char* prev;
    explicit MainStep(const char* step) : prev(g_mainStep) { g_mainStep = step; }
    ~MainStep() { g_mainStep = prev; }
};
[[noreturn]] void recomp_fatal(X86* c, const char* fmt, ...);
void guest_backtrace(X86* c);

// set by the platform before recomp_run
struct RecompConfig {
    std::string gameDir;               // folder holding isaac-ng.exe and resources/
    std::string saveDir;               // writable folder for the game's saves
    std::string dllDir;                // the rebased runtime DLLs the game needs (tools/recomp/rebase.py)
    std::string dataOverlay;           // converted game files read in place of the game folder's (may be empty)
    uint32_t memSize;                  // guest memory in bytes
    const char* logPath;
    // optional: guest memory reserved whole and committed as the heap grows (the console pays only for what the
    // game uses); without them it is allocated whole
    uint8_t* (*reserveMemory)(uint32_t size);
    bool (*commitMemory)(uint8_t* base, uint32_t offset, uint32_t size);
    // optional: guest pages the heap has free given back, and the console's free memory (runtime.cpp's
    // maybe_give_back)
    bool (*decommitMemory)(uint8_t* base, uint32_t offset, uint32_t size);
    uint32_t (*freeMemory)();
    // optional: told when a host thread starts running guest code ("main", "guest", "audio")
    void (*threadStarted)(const char* role);
    RecompConfig() : memSize(0), logPath(0), reserveMemory(0), commitMemory(0), decommitMemory(0), freeMemory(0),
                     threadStarted(0) {}
};
// A host thread with a stack of its own size (guest threads, the audio mixer); false if none was made. Given a role,
// the platform places it (RecompConfig::threadStarted) before fn runs: "io" for the threads that write files and the
// log; without one fn places itself or stays where the kernel put it. On the console that is its creator's hardware
// thread: the log's writer and the file writers shared the game's.
bool host_thread_start(void (*fn)(void*), void* arg, uint32_t stackBytes, const char* role = 0);
int recomp_run(const RecompConfig& cfg);
void shims_after_load();                 // shims_all.cpp: guest-side set-up once memory exists
const RecompConfig& recomp_config();
// A path the game uses -> the host path: relative paths and those below recomp_game_root() are the game folder's, the
// Windows profile's "documents/my games/..." folder is the save folder.
const char* recomp_game_root();            // the game's current folder (GetCurrentDirectoryA), absolute as on Windows
std::string recomp_host_path(const std::string& guestPath);
std::string recomp_host_path(const std::string& guestPath, bool write);   // write: in the overlay or save folder
bool recomp_host_exists(const std::string& hostPath, bool* isDir);
std::vector<std::string> recomp_host_dirs(const std::string& guestDir);   // host folders behind one guest folder
std::string recomp_guest_name(const std::string& hostName);   // a listed name as the game sees it ('^' is '+')
// asked when guest memory can't be committed, out of the heap lock: true if it freed memory (gl_vk.cpp sets it)
extern bool (*g_memoryPressureHook)();
void recomp_sample_threads(void (*line)(const char*));   // each guest thread's shim and stack (watchdog)
void recomp_profile_start();             // ISAAC360_PROFILE: sample the main guest thread (runtime.cpp)
void recomp_profile_dump(void (*line)(const char*));   // the samples since the last dump, most frequent first
void recomp_profile_frame(bool slow);    // ISAAC360_PROFILE=slow: a frame ended; its samples count if it was slow
bool recomp_profile_by_room();           // ISAAC360_PROFILE=room: samples logged per room (shims_gl.cpp)
void recomp_profile_clear();             // drops the samples since the last dump
void recomp_count_dump(uint32_t frames, void (*line)(const char*));   // ISAAC360_COUNT_CALLS (PC): calls a frame
void recomp_count_frame(double workMs);     // ISAAC360_COUNT_CALLS=slow: the frame ended with workMs of the game's work
void recomp_count_mark(bool on, void (*line)(const char*));   // ISAAC360_COUNT_CALLS=mark: a script's "count: on/off"
bool recomp_count_window();              // inside a marked window (ISAAC360_TRACE_ENTRIES)
void gl_room_entered(const char* name);  // the game logged "Room type.variant(name)" (shims_crt.cpp)
void looks_trace_init();                 // ISAAC360_TRACE_LOOKS (shims_looks.cpp): after the image loads
void hle_archive_install();               // hle_archive.cpp: the archive stream's seek, after the image loads
void looks_room_entered();               // and at each room the game enters
void looks_probe(const char* what);      // and at a test script's "looks: probe"
void warm_log_line(const char* s);       // shims_warm.cpp: each line the game formats
void warm_frame_end();                   // and after each frame's picture is shown
void gl_game_exiting();                  // the game's exit(): the last room's line (shims_crt.cpp)
void gl_audit_mark(const char* what);    // an audit script's mark: the frames since the last get a line (shims_gl.cpp)
void gl_keep_alive_ask(bool on);         // the watchdog: the Guide is open and frames have stopped (shims_gl.cpp)
void gl_keep_alive_chore();              // the main thread's chores: the last picture shown again
void gl_video_created();                 // the game logged a video's creation ("shot: video" armed: a shot 3 s in)
void gl_shot_named(const char* name);    // a test script's "shot: <name>": the next frame to shot_<name>.bmp (shims_gl.cpp)
void shims_pad_macro(const char* steps); // a test script's pad presses (Lua "isaac360 pad: ...", shims_input.cpp)
int recomp_guest_returns(X86* c, uint32_t* out, int n);    // the innermost guest return addresses on c's stack
void shims_lock_stats_dump(void (*line)(const char*));    // ISAAC360_PROFILE: contended critical sections (kernel32)
double shims_lock_wait_ms();               // ISAAC360_PROFILE: ms all threads waited for critical sections so far
void shims_thread_created(uint32_t handle);  // a guest thread's handle: a wait on it lasts until the thread returns
void shims_thread_exited(uint32_t handle, uint32_t code);
uint32_t shims_thread_exit_code(uint32_t handle);   // GetExitCodeThread: STILL_ACTIVE (259) until it returns
void hle_image_stats(uint64_t* hits, uint64_t* misses, uint64_t* hitBytes, size_t* bytes);   // hle_image.cpp
// the texture packer's copy of an image file's first load (gl_vk.cpp): into the image cache
void hle_image_store(const std::string& key, const std::shared_ptr<const std::vector<uint8_t> >& packed,
                     bool alpha);
void hle_image_trim_low();                 // the console short of memory: the image cache halves
// a file the prepared pack holds; its packed pixels read from the pack again (gl_vk.cpp gives copies up when short)
bool hle_image_in_pack(const std::string& key);
bool hle_image_pack_bytes(const std::string& key, std::vector<uint8_t>& out, bool* alpha);
uint64_t hle_image_pack_rereads();
void gl_vk_serial(bool on);                 // gl_vk.cpp: the serial mode (a test script's "isaac360 serial: on")
void gl_vk_serial_note(const char* line);
void gl_vk_flight(bool on);                 // gl_vk.cpp: the flight recorder (a test script's "isaac360 flight: on")
void host_before_exit();                    // shims_gl.cpp: the platform's last steps, before any _exit
void gl_vk_finish_if_gl_thread();           // gl_vk.cpp: on the GL thread, the GPU's submitted work waited for
bool hle_image_lock_free();                // the image cache's lock not taken (the stall report)
bool gl_vk_pack_lock_free();               // gl_vk.cpp: the texture packer's lock not taken (the stall report)
bool recomp_is_main_cpu(X86* c);           // the game's main thread (the first guest thread)
uint64_t shims_main_lock_enters();         // critical sections the main thread entered so far
double shims_main_sleep_ms();              // ms the main thread spent in Sleep so far (the game's own frame pacing)
// where diagnostics go (screenshots, texture lists): ISAAC360_OUT_DIR, the console sets it beside the XEX
std::string recomp_out_dir();

#endif
