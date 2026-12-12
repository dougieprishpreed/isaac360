/*
** isaac360: native Lua 5.3.3 (src/third_party/lua-5.3.3) inside the recompiled game's runtime. luaconf.h includes
** this when ISAAC360_LUA is defined: the Lua library's build in src/recomp/CMakeLists.txt and
** tools/xsdk/recomp/CMakeLists.txt, and shims_lua.cpp, which serves isaac-ng.exe's 67 Lua5.3.3r.dll imports from it.
**
** Lua's memory is the game's heap (guest memory), so what the game is handed back (a lua_State, strings, userdata, a
** lua_Debug's CallInfo) is a guest address. The game's C functions stay their guest addresses inside Lua and run as
** guest code when Lua calls them (luai_callcf). An error that longjmps out of guest code first puts back the guest
** registers and the runtime's per-thread bookkeeping as they were when the protected call began (LUAI_TRY). The C
** library's files, environment, clock and random numbers are the runtime's, as the DLL's CRT imports were (l360_*):
** its path mapping and VFile layer, the MSVC generator shared with the game's own rand().
*/
#ifndef lua_isaac360_h
#define lua_isaac360_h

/* the C library first: the names redefined below must not reach its headers */
#include <errno.h>
#include <locale.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct lua_State;
struct VFile;

/* the guest state a protected call began with: put back when an error longjmps past guest code */
typedef struct lua_isaac360_guest {
  unsigned int esp, ebx, ebp, esi, edi, top, seh, hostCalls;
  int jmpCount;
  const char *thunk;
  void *cpu;
} lua_isaac360_guest;

typedef struct lua_isaac360_jmpbuf {
  jmp_buf b;
  lua_isaac360_guest guest;
} lua_isaac360_jmpbuf;

#if defined(__GNUC__) || defined(__clang__)
#define L360_NORETURN	__attribute__((noreturn))
#elif defined(_MSC_VER)
#define L360_NORETURN	__declspec(noreturn)
#else
#define L360_NORETURN
#endif

void lua_isaac360_save (lua_isaac360_guest *g);
void lua_isaac360_restore (const lua_isaac360_guest *g);
int lua_isaac360_callc (struct lua_State *L, int (*f) (struct lua_State *L));
void *lua_isaac360_alloc (void *ud, void *ptr, size_t osize, size_t nsize);
L360_NORETURN void lua_isaac360_abort (void);
int lua_isaac360_ptr2str (char *buff, size_t sz, const void *p);
/* lua_pushfstring with the guest's arguments (args: the first one on the guest stack); lua_isaac360.c */
const char *lua_isaac360_pushgfstring (struct lua_State *L, const char *fmt, const unsigned char *args);

/* the C library's part (shims_lua.cpp) */
struct VFile *l360_std (int i);
struct VFile *l360_fopen (const char *path, const char *mode);
struct VFile *l360_freopen (const char *path, const char *mode, struct VFile *f);
int l360_fclose (struct VFile *f);
size_t l360_fread (void *p, size_t size, size_t n, struct VFile *f);
size_t l360_fwrite (const void *p, size_t size, size_t n, struct VFile *f);
int l360_getc (struct VFile *f);
int l360_ungetc (int ch, struct VFile *f);
char *l360_fgets (char *s, int n, struct VFile *f);
int l360_ferror (struct VFile *f);
int l360_feof (struct VFile *f);
void l360_clearerr (struct VFile *f);
int l360_fflush (struct VFile *f);
int l360_fprintf (struct VFile *f, const char *fmt, ...);
int l360_setvbuf (struct VFile *f, char *buf, int mode, size_t size);
struct VFile *l360_tmpfile (void);
int l360_fseek (struct VFile *f, long long off, int whence);
long long l360_ftell (struct VFile *f);
int l360_remove (const char *path);
int l360_rename (const char *from, const char *to);
char *l360_tmpnam (char *s);
char *l360_getenv (const char *name);
int l360_system (const char *cmd);
void l360_exit (int status);
clock_t l360_clock (void);
char *l360_setlocale (int category, const char *locale);
int l360_rand (void);
void l360_srand (unsigned int seed);
void l360_writestring (const char *s, size_t l);
void l360_writeline (void);
void l360_writestringerror (const char *fmt, const char *p);
size_t l360_module_file_name (char *buff, size_t size);
void l360_loadlib_refused (const char *path);

#define lua_writestring(s,l)		l360_writestring((s), (l))
#define lua_writeline()			l360_writeline()
#define lua_writestringerror(s,p)	l360_writestringerror((s), (p))

#if defined(LUA_CORE)
#define luai_jmpbuf		lua_isaac360_jmpbuf
#define LUAI_THROW(L,c)		longjmp((c)->b.b, 1)
#define LUAI_TRY(L,c,a) \
	{ lua_isaac360_save(&(c)->b.guest); \
	  if (setjmp((c)->b.b) == 0) { a } else lua_isaac360_restore(&(c)->b.guest); }
#define luai_callcf(L,f)	lua_isaac360_callc((L), (f))
#define lua_pointer2str(buff,sz,p)	lua_isaac360_ptr2str((buff), (sz), (p))
#undef abort
#define abort()			lua_isaac360_abort()
#endif

#if defined(LUA_LIB)
#undef FILE
#define FILE			struct VFile
#undef stdin
#undef stdout
#undef stderr
#define stdin			l360_std(0)
#define stdout			l360_std(1)
#define stderr			l360_std(2)
#undef fopen
#define fopen			l360_fopen
#undef freopen
#define freopen			l360_freopen
#undef fclose
#define fclose			l360_fclose
#undef fread
#define fread			l360_fread
#undef fwrite
#define fwrite			l360_fwrite
#undef getc
#define getc			l360_getc
#undef ungetc
#define ungetc			l360_ungetc
#undef fgets
#define fgets			l360_fgets
#undef ferror
#define ferror			l360_ferror
#undef feof
#define feof			l360_feof
#undef clearerr
#define clearerr		l360_clearerr
#undef fflush
#define fflush			l360_fflush
#undef fprintf
#define fprintf			l360_fprintf
#undef setvbuf
#define setvbuf			l360_setvbuf
#undef tmpfile
#define tmpfile			l360_tmpfile
#define l_fseek(f,o,w)		l360_fseek((f), (o), (w))
#define l_ftell(f)		l360_ftell(f)
#define l_seeknum		long long
#define l_getc(f)		l360_getc(f)
#define l_lockfile(f)		((void)0)
#define l_unlockfile(f)		((void)0)
#undef remove
#define remove			l360_remove
#undef rename
#define rename			l360_rename
#define LUA_TMPNAMBUFSIZE	32
#define lua_tmpnam(b,e)		{ e = (l360_tmpnam(b) == NULL); }
#undef getenv
#define getenv			l360_getenv
#undef system
#define system			l360_system
#undef exit
#define exit			l360_exit
#undef clock
#define clock			l360_clock
#undef CLOCKS_PER_SEC
#define CLOCKS_PER_SEC		1000
#undef setlocale
#define setlocale		l360_setlocale
#define l_rand()		l360_rand()
#define l_srand(x)		l360_srand(x)
#define L_RANDMAX		0x7fff
/* os.date's options as the Windows build checks them (loslib.c's L_STRFTIMEWIN) */
#define LUA_STRFTIMEOPTIONS	"aAbBcdHIjmMpSUwWxXyYzZ%" \
	"||" "#c#x#d#H#I#j#m#M#S#U#w#W#y#Y"
#endif

#endif
