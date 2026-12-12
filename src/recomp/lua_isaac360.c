/*
** isaac360: the part of the native Lua bridge that needs Lua's internals (lua_isaac360.h, shims_lua.cpp).
**
** lua_pushfstring and luaL_error with the game's arguments: lobject.c's luaO_pushvfstring, reading each argument
** from the guest stack (little-endian 32-bit words, as MSVC's x86 code pushed them) instead of a va_list.
*/
#define lua_isaac360_c
#define LUA_CORE

#include "lprefix.h"

#include <stdio.h>
#include <string.h>

#include "lua.h"

#include "lctype.h"
#include "ldebug.h"
#include "ldo.h"
#include "lobject.h"
#include "lstate.h"
#include "lstring.h"
#include "lvm.h"

extern unsigned char *g_mem;   /* guest memory (src/recomp/x86.h) */

static unsigned int rd32 (const unsigned char *p) {
  return (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) |
         ((unsigned int)p[3] << 24);
}

static unsigned long long rd64 (const unsigned char *p) {
  return (unsigned long long)rd32(p) | ((unsigned long long)rd32(p + 4) << 32);
}

static void pushstr (lua_State *L, const char *str, size_t l) {
  setsvalue2s(L, L->top, luaS_newlstr(L, str, l));
  luaD_inctop(L);
}

const char *lua_isaac360_pushgfstring (lua_State *L, const char *fmt, const unsigned char *argp) {
  int n = 0;
  for (;;) {
    const char *e = strchr(fmt, '%');
    if (e == NULL) break;
    pushstr(L, fmt, e - fmt);
    switch (*(e+1)) {
      case 's': {  /* zero-terminated string */
        unsigned int a = rd32(argp);
        const char *s = a ? (const char *)(g_mem + a) : "(null)";
        argp += 4;
        pushstr(L, s, strlen(s));
        break;
      }
      case 'c': {  /* an 'int' as a character */
        char buff = cast(char, rd32(argp));
        argp += 4;
        if (lisprint(cast_uchar(buff)))
          pushstr(L, &buff, 1);
        else  /* non-printable character; print its code */
          luaO_pushfstring(L, "<\\%d>", cast_uchar(buff));
        break;
      }
      case 'd': {  /* an 'int' */
        setivalue(L->top, (int)rd32(argp));
        argp += 4;
        goto top2str;
      }
      case 'I': {  /* a 'lua_Integer' (8 bytes on the guest's stack) */
        setivalue(L->top, cast(lua_Integer, (long long)rd64(argp)));
        argp += 8;
        goto top2str;
      }
      case 'f': {  /* a 'lua_Number' (a double) */
        unsigned long long u = rd64(argp);
        double d;
        memcpy(&d, &u, sizeof(d));
        argp += 8;
        setfltvalue(L->top, cast_num(d));
      top2str:  /* convert the top element to a string */
        luaD_inctop(L);
        luaO_tostring(L, L->top - 1);
        break;
      }
      case 'p': {  /* a pointer: the guest's, as MSVC's x86 '%p' writes it */
        char buff[16];
        int l = snprintf(buff, sizeof(buff), "%08X", rd32(argp));
        argp += 4;
        pushstr(L, buff, l);
        break;
      }
      case 'U': {  /* an 'int' as a UTF-8 sequence ('long' is 4 bytes on the guest) */
        char buff[UTF8BUFFSZ];
        int l = luaO_utf8esc(buff, cast(long, (int)rd32(argp)));
        argp += 4;
        pushstr(L, buff + UTF8BUFFSZ - l, l);
        break;
      }
      case '%': {
        pushstr(L, "%", 1);
        break;
      }
      default: {
        luaG_runerror(L, "invalid option '%%%c' to 'lua_pushfstring'",
                         *(e + 1));
      }
    }
    n += 2;
    fmt = e+2;
  }
  luaD_checkstack(L, 1);
  pushstr(L, fmt, strlen(fmt));
  if (n > 0) luaV_concat(L, n + 1);
  return svalue(L->top - 1);
}
