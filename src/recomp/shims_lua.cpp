// The game's Lua: isaac-ng.exe's 67 Lua5.3.3r.dll imports served by a native Lua 5.3.3 (src/third_party/lua-5.3.3,
// with lua_isaac360.h) instead of the DLL's translation. The game's own scripts and any mod's then run as host code:
// the translation spent most of a mod's frame (External Item Descriptions: 149K translated calls a frame with its
// start warning against 73.5K without the mod, nearly all of the difference in the Lua DLL; 42.6 ms frames on the
// console against 11-12). ISAAC360_NATIVE_LUA=0 keeps the translated DLL (runtime.cpp's map_imports).
//
// The game's side is unchanged: it calls the same functions with the same arguments and gets guest addresses back.
// Lua's memory is the game's heap (lua_isaac360_alloc), so a lua_State, a string, a userdata block or a CallInfo is
// g_mem + a guest address; static strings (type names, lua_Debug's "Lua", "C", "main") get one guest copy each. The
// game's C functions (lua_pushcclosure, lua_atpanic, luaL_requiref) are kept as their guest addresses, which are
// never host code addresses (below g_mem_size or thunks), and Lua calls them with guest_call (lua_isaac360_callc).
//
// Errors: Lua's longjmp may leave guest code (a game function that called luaL_error) and the shims and guest_call
// frames under it. The protected call's LUAI_TRY saved the guest registers, the x87 top, the SEH head and the
// thread's runtime bookkeeping (guest_call depth, setjmp records, the import it is in), and they are put back
// (lua_isaac360_restore). As with the DLL's translation, guest C++ destructors of the frames it leaves don't run.
// None of this file's shims hold host objects with destructors across a Lua call that may raise an error.
#include "runtime.h"
#include "guest_lock.h"
#include "vfile.h"
#include <errno.h>
#include <locale.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>

#include <limits.h>
#if !defined(LLONG_MAX) && defined(__LONG_LONG_MAX__)
// the console's C++ headers leave these out, and luaconf.h takes LLONG_MAX as the sign that long long exists
// (its C library, built as gnu99, has them: lua_Integer is long long in both)
#define LLONG_MAX __LONG_LONG_MAX__
#define LLONG_MIN (-LLONG_MAX - 1LL)
#endif
#define ISAAC360_LUA 1
extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

void guest_set_thunk_name(X86* c, const char* name);   // runtime.cpp
uint32_t crt_rand_next();                              // shims_crt2.cpp: the game's rand() generator
void crt_srand(uint32_t seed);

namespace {
// guest <-> host pointers (guest NULL is host NULL)
inline uint32_t H2G(const void* p) { return p ? (uint32_t)((const uint8_t*)p - g_mem) : 0; }
inline bool in_guest(const void* p) { return (const uint8_t*)p >= g_mem && (const uint8_t*)p < g_mem + g_mem_size; }
inline lua_State* LS(X86* c) { return (lua_State*)G(ARG(c, 0)); }
inline const char* GSTR(uint32_t a) { return a ? (const char*)G(a) : NULL; }
inline bool guest_fn(uintptr_t u) { return u < g_mem_size || (u >= kThunkBase && u < kThunkLimit); }
inline lua_CFunction CF(uint32_t a) { return (lua_CFunction)(uintptr_t)a; }
inline lua_Integer ARGI64(X86* c, int n) { return (lua_Integer)((uint64_t)ARG(c, n) | ((uint64_t)ARG(c, n + 1) << 32)); }

// a string the game is handed: Lua's own are in guest memory, a static one gets a guest copy (once per text)
uint32_t guest_cstr(const char* s) {
    if (!s) return 0;
    if (in_guest(s)) return H2G(s);
    static std::mutex m;
    static std::map<std::string, uint32_t> copies;
    std::lock_guard<std::mutex> g(m);
    uint32_t& a = copies[s];
    if (!a) {
        size_t n = strlen(s) + 1;
        a = guest_malloc((uint32_t)n);
        memcpy(G(a), s, n);
    }
    return a;
}

// a C function the game is handed (lua_atpanic's old one): the game's own as it was; luaL_newstate's panic function
// through a thunk
lua_CFunction g_hostPanic = 0;
void s_host_panic(X86* c) { RET_CDECL(c, (uint32_t)g_hostPanic(LS(c))); }
uint32_t guest_cfunction(X86* c, lua_CFunction f) {
    uintptr_t u = (uintptr_t)f;
    if (!f || guest_fn(u)) return (uint32_t)u;
    static uint32_t thunk = 0;
    if (g_hostPanic && g_hostPanic != f) recomp_fatal(c, "Lua: a second host C function handed to the game");
    g_hostPanic = f;
    if (!thunk) thunk = thunk_for(s_host_panic, "isaac360!lua panic");
    return thunk;
}

// the main thread's chores (guest_lock.h) at Lua's allocations and file reads, as the DLL's CRT imports served them
inline void lua_chores() {
    if (g_mainChores.load(std::memory_order_relaxed)) {
        X86* c = current_cpu();
        if (c && guest_thread(c)->id == g_lockMainId) guest_lock_serve();
    }
}

// lua_newstate with the game's allocator: each of Lua's allocations a guest call
struct GuestAllocator {
    uint32_t f, ud;
};
void* guest_allocator(void* ud, void* ptr, size_t osize, size_t nsize) {
    GuestAllocator* a = (GuestAllocator*)ud;
    uint32_t args[4] = {a->ud, H2G(ptr), (uint32_t)osize, (uint32_t)nsize};
    uint32_t r = guest_call(current_cpu(), a->f, 4, args, false);
    return r ? G(r) : NULL;
}

// lua_Debug as the game's x86 build lays it out (100 bytes)
enum {
    kDbgName = 4, kDbgNamewhat = 8, kDbgWhat = 12, kDbgSource = 16, kDbgCurrentline = 20, kDbgLinedefined = 24,
    kDbgLastlinedefined = 28, kDbgNups = 32, kDbgNparams = 33, kDbgIsvararg = 34, kDbgIstailcall = 35,
    kDbgShortSrc = 36, kDbgCi = 96
};
static_assert(LUA_IDSIZE == 60, "lua_Debug's short_src is 60 bytes in the game's build");

// ------------------------------------------------------------------------------------------------ the imports
void l_absindex(X86* c) { RET_CDECL(c, (uint32_t)lua_absindex(LS(c), (int)ARG(c, 1))); }
void l_atpanic(X86* c) {
    lua_CFunction old = lua_atpanic(LS(c), CF(ARG(c, 1)));
    RET_CDECL(c, guest_cfunction(c, old));
}
void l_callk(X86* c) {
    if (ARG(c, 4)) recomp_fatal(c, "lua_callk with a continuation (%08x)", ARG(c, 4));
    lua_callk(LS(c), (int)ARG(c, 1), (int)ARG(c, 2), 0, NULL);
    RET_CDECL(c, 0);
}
void l_close(X86* c) { lua_close(LS(c)); RET_CDECL(c, 0); }
void l_compare(X86* c) { RET_CDECL(c, (uint32_t)lua_compare(LS(c), (int)ARG(c, 1), (int)ARG(c, 2), (int)ARG(c, 3))); }
void l_copy(X86* c) { lua_copy(LS(c), (int)ARG(c, 1), (int)ARG(c, 2)); RET_CDECL(c, 0); }
void l_createtable(X86* c) { lua_createtable(LS(c), (int)ARG(c, 1), (int)ARG(c, 2)); RET_CDECL(c, 0); }
// The game steps the collector once a frame (LUA_GCSTEP, F_8657c0): at least 50 KB, raised by the heap's average
// growth whenever it grew ten frames running, held 600 frames, then down 1% a frame. The audit line gives its cost.
// A mod that makes garbage every frame (EID: ~120 KB) keeps the heap growing between cycles, so the step climbs until
// a full cycle of its whole heap runs every ~10 frames (EID's 13 MB: a 2.9 MB step, 0.7 ms a frame on the PC, most
// of EID's cost). ISAAC360_LUA_GC_STEP_KB caps the step; Lua's own collector, paced by allocation as the game
// leaves it running, still keeps the heap within its pause (twice the live size). 0: the game's step as asked.
static const int kGcStepCapKB = 256;
static LuaGcStats s_gc;
static int gc_step_cap() {
    static int cap = -1;
    if (cap < 0) {
        const char* e = getenv("ISAAC360_LUA_GC_STEP_KB");
        cap = e && *e ? atoi(e) : kGcStepCapKB;
        if (cap < 0) cap = 0;
        recomp_log("Lua: the game's collector steps %s%d KB a frame (ISAAC360_LUA_GC_STEP_KB)",
                   cap ? "at most " : "as asked, no cap ", cap);
    }
    return cap;
}
void l_gc(X86* c) {
    const int what = (int)ARG(c, 1), data = (int)ARG(c, 2);
    if (what != LUA_GCSTEP) {
        const int r = lua_gc(LS(c), what, data);
        if (what == LUA_GCCOUNT) {
            s_gc.heapKB = (uint32_t)r;
            if ((uint32_t)r > s_gc.heapMaxKB) s_gc.heapMaxKB = (uint32_t)r;
        }
        RET_CDECL(c, (uint32_t)r);
        return;
    }
    const int cap = gc_step_cap();
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    const int r = lua_gc(LS(c), what, cap && data > cap ? cap : data);
    s_gc.ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    ++s_gc.steps;
    s_gc.lastKB = (uint32_t)data;
    if (r) ++s_gc.cycles;
    RET_CDECL(c, (uint32_t)r);
}
void l_getfield(X86* c) { RET_CDECL(c, (uint32_t)lua_getfield(LS(c), (int)ARG(c, 1), GSTR(ARG(c, 2)))); }
void l_getglobal(X86* c) { RET_CDECL(c, (uint32_t)lua_getglobal(LS(c), GSTR(ARG(c, 1)))); }
void l_getinfo(X86* c) {
    const char* what = GSTR(ARG(c, 1));
    uint32_t a = ARG(c, 2);
    lua_Debug d;
    memset(&d, 0, sizeof(d));
    uint32_t ci = RD32(a + kDbgCi);
    d.i_ci = ci ? (struct CallInfo*)G(ci) : NULL;
    int r = lua_getinfo(LS(c), what, &d);
    for (const char* w = what; *w; ++w) switch (*w) {   // the fields 'what' asked for, as Lua fills them
        case 'S':
            WR32(a + kDbgSource, guest_cstr(d.source));
            memcpy(G(a + kDbgShortSrc), d.short_src, LUA_IDSIZE);
            WR32(a + kDbgLinedefined, (uint32_t)d.linedefined);
            WR32(a + kDbgLastlinedefined, (uint32_t)d.lastlinedefined);
            WR32(a + kDbgWhat, guest_cstr(d.what));
            break;
        case 'l': WR32(a + kDbgCurrentline, (uint32_t)d.currentline); break;
        case 'u':
            WR8(a + kDbgNups, d.nups);
            WR8(a + kDbgNparams, d.nparams);
            WR8(a + kDbgIsvararg, (uint8_t)d.isvararg);
            break;
        case 'n':
            WR32(a + kDbgName, guest_cstr(d.name));
            WR32(a + kDbgNamewhat, guest_cstr(d.namewhat));
            break;
        case 't': WR8(a + kDbgIstailcall, (uint8_t)d.istailcall); break;
    }
    RET_CDECL(c, (uint32_t)r);
}
void l_getmetatable(X86* c) { RET_CDECL(c, (uint32_t)lua_getmetatable(LS(c), (int)ARG(c, 1))); }
void l_getstack(X86* c) {
    lua_Debug d;
    memset(&d, 0, sizeof(d));
    int r = lua_getstack(LS(c), (int)ARG(c, 1), &d);
    if (r) WR32(ARG(c, 2) + kDbgCi, H2G(d.i_ci));
    RET_CDECL(c, (uint32_t)r);
}
void l_gettable(X86* c) { RET_CDECL(c, (uint32_t)lua_gettable(LS(c), (int)ARG(c, 1))); }
void l_gettop(X86* c) { RET_CDECL(c, (uint32_t)lua_gettop(LS(c))); }
void l_iscfunction(X86* c) { RET_CDECL(c, (uint32_t)lua_iscfunction(LS(c), (int)ARG(c, 1))); }
void l_isstring(X86* c) { RET_CDECL(c, (uint32_t)lua_isstring(LS(c), (int)ARG(c, 1))); }
void l_isuserdata(X86* c) { RET_CDECL(c, (uint32_t)lua_isuserdata(LS(c), (int)ARG(c, 1))); }
void l_len(X86* c) { lua_len(LS(c), (int)ARG(c, 1)); RET_CDECL(c, 0); }
void l_newstate(X86* c) {
    recomp_log("Lua: lua_newstate with the game's allocator %08x", ARG(c, 0));
    GuestAllocator* a = new GuestAllocator;
    a->f = ARG(c, 0);
    a->ud = ARG(c, 1);
    RET_CDECL(c, H2G(lua_newstate(guest_allocator, a)));
}
void l_newuserdata(X86* c) { RET_CDECL(c, H2G(lua_newuserdata(LS(c), (size_t)ARG(c, 1)))); }
void l_pcallk(X86* c) {
    if (ARG(c, 5)) recomp_fatal(c, "lua_pcallk with a continuation (%08x)", ARG(c, 5));
    RET_CDECL(c, (uint32_t)lua_pcallk(LS(c), (int)ARG(c, 1), (int)ARG(c, 2), (int)ARG(c, 3), 0, NULL));
}
void l_pushboolean(X86* c) { lua_pushboolean(LS(c), (int)ARG(c, 1)); RET_CDECL(c, 0); }
void l_pushcclosure(X86* c) { lua_pushcclosure(LS(c), CF(ARG(c, 1)), (int)ARG(c, 2)); RET_CDECL(c, 0); }
void l_pushfstring(X86* c) {
    const char* s = lua_isaac360_pushgfstring(LS(c), GSTR(ARG(c, 1)), (const unsigned char*)G(c->r[4] + 12));
    RET_CDECL(c, guest_cstr(s));
}
void l_pushinteger(X86* c) { lua_pushinteger(LS(c), ARGI64(c, 1)); RET_CDECL(c, 0); }
void l_pushlstring(X86* c) {
    RET_CDECL(c, guest_cstr(lua_pushlstring(LS(c), (const char*)G(ARG(c, 1)), (size_t)ARG(c, 2))));
}
void l_pushnil(X86* c) { lua_pushnil(LS(c)); RET_CDECL(c, 0); }
void l_pushnumber(X86* c) { lua_pushnumber(LS(c), ARGD(c, 1)); RET_CDECL(c, 0); }
void l_pushstring(X86* c) { RET_CDECL(c, guest_cstr(lua_pushstring(LS(c), GSTR(ARG(c, 1))))); }
void l_pushvalue(X86* c) { lua_pushvalue(LS(c), (int)ARG(c, 1)); RET_CDECL(c, 0); }
void l_rawequal(X86* c) { RET_CDECL(c, (uint32_t)lua_rawequal(LS(c), (int)ARG(c, 1), (int)ARG(c, 2))); }
void l_rawget(X86* c) { RET_CDECL(c, (uint32_t)lua_rawget(LS(c), (int)ARG(c, 1))); }
void l_rawgeti(X86* c) { RET_CDECL(c, (uint32_t)lua_rawgeti(LS(c), (int)ARG(c, 1), ARGI64(c, 2))); }
// light userdata keys are the game's own values, never host addresses
void l_rawgetp(X86* c) { RET_CDECL(c, (uint32_t)lua_rawgetp(LS(c), (int)ARG(c, 1), (const void*)(uintptr_t)ARG(c, 2))); }
void l_rawset(X86* c) { lua_rawset(LS(c), (int)ARG(c, 1)); RET_CDECL(c, 0); }
void l_rawsetp(X86* c) { lua_rawsetp(LS(c), (int)ARG(c, 1), (const void*)(uintptr_t)ARG(c, 2)); RET_CDECL(c, 0); }
void l_rotate(X86* c) { lua_rotate(LS(c), (int)ARG(c, 1), (int)ARG(c, 2)); RET_CDECL(c, 0); }
void l_setfield(X86* c) { lua_setfield(LS(c), (int)ARG(c, 1), GSTR(ARG(c, 2))); RET_CDECL(c, 0); }
void l_setglobal(X86* c) { lua_setglobal(LS(c), GSTR(ARG(c, 1))); RET_CDECL(c, 0); }
void l_setmetatable(X86* c) { RET_CDECL(c, (uint32_t)lua_setmetatable(LS(c), (int)ARG(c, 1))); }
void l_settop(X86* c) { lua_settop(LS(c), (int)ARG(c, 1)); RET_CDECL(c, 0); }
void l_toboolean(X86* c) { RET_CDECL(c, (uint32_t)lua_toboolean(LS(c), (int)ARG(c, 1))); }
void l_tolstring(X86* c) {
    size_t n = 0;
    const char* s = lua_tolstring(LS(c), (int)ARG(c, 1), &n);
    if (ARG(c, 2)) WR32(ARG(c, 2), (uint32_t)n);
    RET_CDECL(c, guest_cstr(s));
}
void l_touserdata(X86* c) {
    lua_State* L = LS(c);
    int idx = (int)ARG(c, 1);
    void* p = lua_touserdata(L, idx);
    uint32_t r = 0;
    if (p) r = lua_type(L, idx) == LUA_TLIGHTUSERDATA ? (uint32_t)(uintptr_t)p : H2G(p);
    RET_CDECL(c, r);
}
void l_type(X86* c) { RET_CDECL(c, (uint32_t)lua_type(LS(c), (int)ARG(c, 1))); }
void l_typename(X86* c) { RET_CDECL(c, guest_cstr(lua_typename(LS(c), (int)ARG(c, 1)))); }
void lL_argerror(X86* c) { RET_CDECL(c, (uint32_t)luaL_argerror(LS(c), (int)ARG(c, 1), GSTR(ARG(c, 2)))); }
void lL_checkinteger(X86* c) { RET_CDECL64(c, (uint64_t)luaL_checkinteger(LS(c), (int)ARG(c, 1))); }
void lL_checklstring(X86* c) {
    size_t n = 0;
    const char* s = luaL_checklstring(LS(c), (int)ARG(c, 1), &n);
    if (ARG(c, 2)) WR32(ARG(c, 2), (uint32_t)n);
    RET_CDECL(c, guest_cstr(s));
}
void lL_checknumber(X86* c) { RET_ST0(c, luaL_checknumber(LS(c), (int)ARG(c, 1))); }
void lL_error(X86* c) {
    lua_State* L = LS(c);
    luaL_where(L, 1);
    lua_isaac360_pushgfstring(L, GSTR(ARG(c, 1)), (const unsigned char*)G(c->r[4] + 12));
    lua_concat(L, 2);
    lua_error(L);
}
void lL_loadbufferx(X86* c) {
    RET_CDECL(c, (uint32_t)luaL_loadbufferx(LS(c), (const char*)G(ARG(c, 1)), (size_t)ARG(c, 2), GSTR(ARG(c, 3)),
                                            GSTR(ARG(c, 4))));
}
void lL_loadfilex(X86* c) { RET_CDECL(c, (uint32_t)luaL_loadfilex(LS(c), GSTR(ARG(c, 1)), GSTR(ARG(c, 2)))); }
void lL_newstate(X86* c) { RET_CDECL(c, H2G(luaL_newstate())); }
void lL_openlibs(X86* c) { luaL_openlibs(LS(c)); RET_CDECL(c, 0); }
void lL_ref(X86* c) { RET_CDECL(c, (uint32_t)luaL_ref(LS(c), (int)ARG(c, 1))); }
void lL_requiref(X86* c) {
    luaL_requiref(LS(c), GSTR(ARG(c, 1)), CF(ARG(c, 2)), (int)ARG(c, 3));
    RET_CDECL(c, 0);
}
void lL_tolstring(X86* c) {
    size_t n = 0;
    const char* s = luaL_tolstring(LS(c), (int)ARG(c, 1), &n);
    if (ARG(c, 2)) WR32(ARG(c, 2), (uint32_t)n);
    RET_CDECL(c, guest_cstr(s));
}
void lL_unref(X86* c) { luaL_unref(LS(c), (int)ARG(c, 1), (int)ARG(c, 2)); RET_CDECL(c, 0); }
#define OPEN(name) void l_##name(X86* c) { RET_CDECL(c, (uint32_t)name(LS(c))); }
OPEN(luaopen_base)
OPEN(luaopen_coroutine)
OPEN(luaopen_debug)
OPEN(luaopen_math)
OPEN(luaopen_string)
OPEN(luaopen_table)
OPEN(luaopen_utf8)
#undef OPEN

#define LUA_IMPORT(name, fn) {"lua5.3.3r.dll!" name, fn}
const ShimDef kLua[] = {
    LUA_IMPORT("luaL_argerror", lL_argerror), LUA_IMPORT("luaL_checkinteger", lL_checkinteger),
    LUA_IMPORT("luaL_checklstring", lL_checklstring), LUA_IMPORT("luaL_checknumber", lL_checknumber),
    LUA_IMPORT("luaL_error", lL_error), LUA_IMPORT("luaL_loadbufferx", lL_loadbufferx),
    LUA_IMPORT("luaL_loadfilex", lL_loadfilex), LUA_IMPORT("luaL_newstate", lL_newstate),
    LUA_IMPORT("luaL_openlibs", lL_openlibs), LUA_IMPORT("luaL_ref", lL_ref),
    LUA_IMPORT("luaL_requiref", lL_requiref), LUA_IMPORT("luaL_tolstring", lL_tolstring),
    LUA_IMPORT("luaL_unref", lL_unref), LUA_IMPORT("lua_absindex", l_absindex),
    LUA_IMPORT("lua_atpanic", l_atpanic), LUA_IMPORT("lua_callk", l_callk),
    LUA_IMPORT("lua_close", l_close), LUA_IMPORT("lua_compare", l_compare),
    LUA_IMPORT("lua_copy", l_copy), LUA_IMPORT("lua_createtable", l_createtable),
    LUA_IMPORT("lua_gc", l_gc), LUA_IMPORT("lua_getfield", l_getfield),
    LUA_IMPORT("lua_getglobal", l_getglobal), LUA_IMPORT("lua_getinfo", l_getinfo),
    LUA_IMPORT("lua_getmetatable", l_getmetatable), LUA_IMPORT("lua_getstack", l_getstack),
    LUA_IMPORT("lua_gettable", l_gettable), LUA_IMPORT("lua_gettop", l_gettop),
    LUA_IMPORT("lua_iscfunction", l_iscfunction), LUA_IMPORT("lua_isstring", l_isstring),
    LUA_IMPORT("lua_isuserdata", l_isuserdata), LUA_IMPORT("lua_len", l_len),
    LUA_IMPORT("lua_newstate", l_newstate), LUA_IMPORT("lua_newuserdata", l_newuserdata),
    LUA_IMPORT("lua_pcallk", l_pcallk), LUA_IMPORT("lua_pushboolean", l_pushboolean),
    LUA_IMPORT("lua_pushcclosure", l_pushcclosure), LUA_IMPORT("lua_pushfstring", l_pushfstring),
    LUA_IMPORT("lua_pushinteger", l_pushinteger), LUA_IMPORT("lua_pushlstring", l_pushlstring),
    LUA_IMPORT("lua_pushnil", l_pushnil), LUA_IMPORT("lua_pushnumber", l_pushnumber),
    LUA_IMPORT("lua_pushstring", l_pushstring), LUA_IMPORT("lua_pushvalue", l_pushvalue),
    LUA_IMPORT("lua_rawequal", l_rawequal), LUA_IMPORT("lua_rawget", l_rawget),
    LUA_IMPORT("lua_rawgeti", l_rawgeti), LUA_IMPORT("lua_rawgetp", l_rawgetp),
    LUA_IMPORT("lua_rawset", l_rawset), LUA_IMPORT("lua_rawsetp", l_rawsetp),
    LUA_IMPORT("lua_rotate", l_rotate), LUA_IMPORT("lua_setfield", l_setfield),
    LUA_IMPORT("lua_setglobal", l_setglobal), LUA_IMPORT("lua_setmetatable", l_setmetatable),
    LUA_IMPORT("lua_settop", l_settop), LUA_IMPORT("lua_toboolean", l_toboolean),
    LUA_IMPORT("lua_tolstring", l_tolstring), LUA_IMPORT("lua_touserdata", l_touserdata),
    LUA_IMPORT("lua_type", l_type), LUA_IMPORT("lua_typename", l_typename),
    LUA_IMPORT("luaopen_base", l_luaopen_base), LUA_IMPORT("luaopen_coroutine", l_luaopen_coroutine),
    LUA_IMPORT("luaopen_debug", l_luaopen_debug), LUA_IMPORT("luaopen_math", l_luaopen_math),
    LUA_IMPORT("luaopen_string", l_luaopen_string), LUA_IMPORT("luaopen_table", l_luaopen_table),
    LUA_IMPORT("luaopen_utf8", l_luaopen_utf8),
};
#undef LUA_IMPORT

// ------------------------------------------------------------------------------------------------ C library
// stdin reads nothing, as a Windows program without a console's does; stdout and stderr are the host's, as the
// guest CRT's are (shims_crt.cpp)
char g_stdinTag;
VFile* const kStdin = (VFile*)&g_stdinTag;
inline bool is_stdin(VFile* f) { return f == kStdin; }
}  // namespace

void shims_lua_gc_stats(LuaGcStats* out, bool restartMax) {
    *out = s_gc;
    if (restartMax) s_gc.heapMaxKB = s_gc.heapKB;
}

bool shims_lua_native() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("ISAAC360_NATIVE_LUA");
        on = !(e && e[0] == '0');
        recomp_log("Lua: %s", on ? "native Lua 5.3.3 serves the game's Lua imports"
                                 : "the translated Lua5.3.3r.dll (ISAAC360_NATIVE_LUA=0)");
    }
    return on != 0;
}

void shims_lua_register() { shim_register(kLua, (int)(sizeof(kLua) / sizeof(kLua[0]))); }

static uint64_t s_luaAllocCalls;   // the audit line's "Lua's allocator N" (main thread; a stray count is harmless)
uint64_t shims_lua_alloc_calls() { return s_luaAllocCalls; }

extern "C" {
void lua_isaac360_save(lua_isaac360_guest* g) {
    X86* c = current_cpu();
    g->cpu = c;
    if (!c) return;
    GuestThread* th = guest_thread(c);
    g->esp = c->r[4];
    g->ebx = c->r[3];
    g->ebp = c->r[5];
    g->esi = c->r[6];
    g->edi = c->r[7];
    g->top = c->top;
    g->seh = RD32(c->fs_base);
    g->hostCalls = th->hostCalls;
    g->jmpCount = th->jmpCount;
    g->thunk = th->thunkName;
}

void lua_isaac360_restore(const lua_isaac360_guest* g) {
    X86* c = (X86*)g->cpu;
    if (!c) return;
    GuestThread* th = guest_thread(c);
    if (th->hostCalls != g->hostCalls || RD32(c->fs_base) != g->seh) {
        static std::atomic<int> logged(0);
        if (logged < 32) {
            ++logged;
            recomp_log("Lua: an error left %u guest call(s) (%s)%s", th->hostCalls - g->hostCalls, th->thunkName,
                       RD32(c->fs_base) != g->seh ? "; past guest exception frames, whose unwinding does not run" : "");
        }
    }
    c->r[4] = g->esp;
    c->r[3] = g->ebx;
    c->r[5] = g->ebp;
    c->r[6] = g->esi;
    c->r[7] = g->edi;
    c->top = g->top;
    WR32(c->fs_base, g->seh);
    th->hostCalls = g->hostCalls;
    if (th->jmpCount > g->jmpCount) th->jmpCount = g->jmpCount;
    guest_set_thunk_name(c, g->thunk);
}

int lua_isaac360_callc(lua_State* L, lua_CFunction f) {
    uintptr_t u = (uintptr_t)f;
    if (!guest_fn(u)) return f(L);
    uint32_t a = H2G(L);
    X86* c = current_cpu();
    // the game's code runs: the profile's samples name its functions, not the import Lua was entered from
    const char* outer = current_thunk_name();
    guest_set_thunk_name(c, "");
    int r = (int)guest_call(c, (uint32_t)u, 1, &a, false);
    guest_set_thunk_name(c, outer);
    return r;
}

void* lua_isaac360_alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
    (void)ud;
    (void)osize;
    ++s_luaAllocCalls;
    lua_chores();
    if (nsize == 0) {
        if (ptr) guest_free(H2G(ptr));
        return NULL;
    }
    if (nsize > 0x7FFFFFFFu) return NULL;
    uint32_t r = guest_realloc(H2G(ptr), (uint32_t)nsize);
    return r ? G(r) : NULL;
}

void lua_isaac360_abort(void) { recomp_fatal(current_cpu(), "abort() (a Lua error outside any protected call)"); }

int lua_isaac360_ptr2str(char* buff, size_t sz, const void* p) {
    return snprintf(buff, sz, "%08X", in_guest(p) ? H2G(p) : (uint32_t)(uintptr_t)p);
}

VFile* l360_std(int i) {
    static VFile* out[2] = {0, 0};
    if (i == 0) return kStdin;
    VFile*& f = out[i == 1 ? 0 : 1];
    if (!f) f = vf_wrap(i == 1 ? stdout : stderr);
    return f;
}

VFile* l360_fopen(const char* path, const char* mode) {
    std::string p = path, m = mode;
    bool write = m.find_first_of("wa+") != std::string::npos;
    // as the guest's fopen (shims_crt.cpp): the game's data through shared readers
    std::string lower = p;
    for (size_t i = 0; i < lower.size(); ++i) lower[i] = lower[i] == '\\' ? '/' : (char)tolower((unsigned char)lower[i]);
    bool shared = !write && (lower.compare(0, 10, "resources/") == 0 || lower.compare(0, 12, "./resources/") == 0);
    VFile* f = vf_open(recomp_host_path(p, write), m, shared);
    if (!f) {
        recomp_log("fopen %s (%s): not found", path, mode);
        errno = ENOENT;
    }
    return f;
}
VFile* l360_freopen(const char* path, const char* mode, VFile* f) {
    l360_fclose(f);
    return l360_fopen(path, mode);
}
int l360_fclose(VFile* f) {
    if (!f || is_stdin(f) || f == l360_std(1) || f == l360_std(2)) return 0;
    vf_close(f);
    return 0;
}
size_t l360_fread(void* p, size_t size, size_t n, VFile* f) {
    lua_chores();
    return is_stdin(f) ? 0 : vf_read(f, p, size, n);
}
size_t l360_fwrite(const void* p, size_t size, size_t n, VFile* f) { return is_stdin(f) ? 0 : vf_write(f, p, size, n); }
int l360_getc(VFile* f) { return is_stdin(f) ? EOF : vf_getc(f); }
int l360_ungetc(int ch, VFile* f) { return is_stdin(f) ? EOF : vf_ungetc(ch, f); }
char* l360_fgets(char* s, int n, VFile* f) { return is_stdin(f) ? NULL : vf_gets(s, n, f); }
int l360_ferror(VFile* f) { return is_stdin(f) ? 0 : vf_error(f); }
int l360_feof(VFile* f) { return is_stdin(f) ? 1 : vf_eof(f); }
void l360_clearerr(VFile* f) {
    if (!is_stdin(f)) vf_clearerr(f);
}
int l360_fflush(VFile* f) {
    if (f && !is_stdin(f)) vf_flush(f);
    return 0;
}
int l360_fprintf(VFile* f, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return n;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;   // numbers only (liolib's g_write)
    return (int)l360_fwrite(buf, 1, (size_t)n, f);
}
int l360_setvbuf(VFile*, char*, int, size_t) { return 0; }
VFile* l360_tmpfile(void) {
    recomp_log("CRT tmpfile refused (Lua)");
    return NULL;
}
int l360_fseek(VFile* f, long long off, int whence) { return is_stdin(f) ? -1 : vf_seek(f, off, whence); }
long long l360_ftell(VFile* f) { return is_stdin(f) ? -1 : vf_tell(f); }
int l360_remove(const char* path) {
    std::string p = recomp_host_path(path, true);
    if (vf_writing(p)) vf_drain();
    return remove(p.c_str());
}
int l360_rename(const char* from, const char* to) {
    std::string a = recomp_host_path(from, true), b = recomp_host_path(to, true);
    if (vf_writing(a) || vf_writing(b)) vf_drain();
    return rename(a.c_str(), b.c_str());
}
char* l360_tmpnam(char*) {
    recomp_log("CRT tmpnam refused (Lua)");
    return NULL;
}
// as the guest's getenv (shims_crt.cpp): the profile folder is the save folder, nothing else is set
char* l360_getenv(const char* name) {
    if (strcmp(name, "USERPROFILE") == 0) {
        static std::string v = recomp_config().saveDir;
        return (char*)v.c_str();
    }
    recomp_log("getenv %s -> null", name);
    return NULL;
}
int l360_system(const char*) {
    recomp_log("CRT system refused (Lua)");
    return 0;
}
void l360_exit(int status) {   // as the guest's exit (shims_crt.cpp)
    gl_game_exiting();
    recomp_log("game exit(%d) (Lua)", status);
    vf_drain();
    recomp_log_drain();
    host_before_exit();
    _Exit(status);
}
clock_t l360_clock(void) {   // milliseconds (CLOCKS_PER_SEC 1000), as the guest's clock()
    static std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    return (clock_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}
char* l360_setlocale(int, const char*) {
    static char name[] = "C";
    return name;
}
int l360_rand(void) { return (int)crt_rand_next(); }
void l360_srand(unsigned int seed) { crt_srand(seed); }
void l360_writestring(const char* s, size_t l) { l360_fwrite(s, 1, l, l360_std(1)); }
void l360_writeline(void) {
    l360_fwrite("\n", 1, 1, l360_std(1));
    l360_fflush(l360_std(1));
}
void l360_writestringerror(const char* fmt, const char* p) {
    char buf[1024];
    snprintf(buf, sizeof(buf), fmt, p ? p : "(null)");
    l360_fwrite(buf, 1, strlen(buf), l360_std(2));
    recomp_log("Lua: %s", buf);
}
// GetModuleFileNameA as the guest's shim answers it (shims_crt2.cpp): the length, the text cut to the buffer
size_t l360_module_file_name(char* buff, size_t size) {
    std::string p = recomp_config().gameDir + "/isaac-ng.exe";
    size_t n = p.size() < size - 1 ? p.size() : size - 1;
    memcpy(buff, p.c_str(), n);
    buff[n] = 0;
    return p.size();
}
void l360_loadlib_refused(const char* path) { recomp_log("LoadLibraryExA %s refused (Lua)", path); }
}  // extern "C"
