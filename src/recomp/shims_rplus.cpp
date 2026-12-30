// The Windows imports Repentance+ (v1.9.7.22) added to the game's program:
// - kernel32's virtual memory, system and FLS calls for the mimalloc it links (VirtualAlloc over runtime.cpp's
//   reservations), and a few more file and process calls;
// - the wide (W) USER32 and GDI32 calls of the newer GLFW it builds on, as shims_user32.cpp answers the A ones: one
//   window, one monitor, no messages;
// - Epic Online Services and libcurl (online play, crash uploads): not on the console. EOS_Initialize fails, so the
//   game keeps to its offline path, as with Steam (shims_steam.cpp);
// - the new CRT, OpenAL, Steam, advapi32, bcrypt, dbghelp and shell32 calls.
#include "runtime.h"
#include "vfile.h"
#include <math.h>
#include <vector>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <random>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <wctype.h>

void shim_register_dynamic(const char* module, const char* name, ShimFn fn);
void gl_window_size(int& w, int& h);                 // shims_user32.cpp
void shims_user32_set_client(int w, int h, uint32_t wndProc);

namespace {
const uint32_t kHwnd = 0x00010010, kHdc = 0x00020020, kHglrc = 0x00030030, kHmonitor = 0x00070070;

#define STDRET(name, n, v) void name(X86* c) { RET_STD(c, n, v); }
#define CDECLRET(name, v) void name(X86* c) { RET_CDECL(c, v); }

// a string of ours in guest memory, made once
uint32_t guest_static_str(const char* s) {
    static std::mutex lock;
    static std::map<std::string, uint32_t> made;
    std::lock_guard<std::mutex> l(lock);
    uint32_t& a = made[s];
    if (!a) {
        size_t n = strlen(s) + 2;                        // two NULs: a list's end too
        a = guest_calloc(1, (uint32_t)n);
        if (a) memcpy(g_mem + a, s, n - 2);
    }
    return a;
}

void write_wstr(uint32_t a, const char* s, uint32_t cap) {
    uint32_t i = 0;
    for (; s[i] && i + 1 < cap; ++i) WR16(a + 2 * i, (uint8_t)s[i]);
    WR16(a + 2 * i, 0);
}

// ------------------------------------------------------------------------------------------------ virtual memory
const uint32_t MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000,
               MEM_RESET = 0x80000, MEM_RESET_UNDO = 0x1000000, MEM_FREE = 0x10000, MEM_PRIVATE = 0x20000;

// VirtualAlloc(address, size, type, protect)
void k_VirtualAlloc(X86* c) {
    uint32_t a = ARG(c, 0), size = ARG(c, 1), type = ARG(c, 2), r = 0;
    if (type & (MEM_RESET | MEM_RESET_UNDO)) {
        r = a;                                           // contents may go: they stay
    } else if (type & MEM_RESERVE) {
        r = guest_vm_reserve(a, size);
        if (r && (type & MEM_COMMIT) && !guest_vm_commit(r, size)) {
            guest_vm_release(r);
            r = 0;
        }
    } else if (type & MEM_COMMIT) {
        uint32_t start = a & ~0xfffu;
        r = guest_vm_commit(start, (a + size + 0xfff) / 0x1000 * 0x1000 - start) ? start : 0;
    }
    if (!r) {
        static int logged = 0;
        if (logged++ < 20)
            recomp_log("VirtualAlloc(%08x, %u KB, %x) failed (guest heap top %u MB, %u MB committed by VirtualAlloc)", a,
                       size >> 10, type, guest_heap_top() >> 20, guest_vm_committed_bytes() >> 20);
    }
    RET_STD(c, 4, r);
}
// VirtualFree(address, size, type)
void k_VirtualFree(X86* c) {
    uint32_t a = ARG(c, 0), size = ARG(c, 1), type = ARG(c, 2);
    bool ok = (type & MEM_RELEASE) ? guest_vm_release(a) : (type & MEM_DECOMMIT) ? guest_vm_decommit(a, size) : false;
    RET_STD(c, 3, ok ? 1 : 0);
}
// VirtualQuery(address, MEMORY_BASIC_INFORMATION*, length)
void k_VirtualQuery(X86* c) {
    uint32_t a = ARG(c, 0), mbi = ARG(c, 1);
    uint32_t allocBase, base, size;
    int state = guest_vm_query(a, &allocBase, &base, &size);
    memset(g_mem + mbi, 0, 28);
    WR32(mbi, base);
    WR32(mbi + 4, allocBase);
    WR32(mbi + 8, state ? 4 : 0);                        // PAGE_READWRITE
    WR32(mbi + 12, size);
    WR32(mbi + 16, state == 2 ? MEM_COMMIT : state == 1 ? MEM_RESERVE : MEM_FREE);
    WR32(mbi + 20, state == 2 ? 4 : 0);
    WR32(mbi + 24, state ? MEM_PRIVATE : 0);
    RET_STD(c, 3, 28);
}
STDRET(k_VirtualUnlock, 2, 1)
// GetSystemInfo(SYSTEM_INFO*): x86, 4 KB pages, 64 KB granularity, the guest's address range
void k_GetSystemInfo(X86* c) {
    uint32_t si = ARG(c, 0);
    memset(g_mem + si, 0, 36);
    WR32(si + 4, 4096);                                  // dwPageSize
    WR32(si + 8, 0x10000);                               // lpMinimumApplicationAddress
    WR32(si + 12, g_mem_size - 0x10001);                 // lpMaximumApplicationAddress
    WR32(si + 16, 0x3f);                                 // dwActiveProcessorMask
    WR32(si + 20, 6);                                    // dwNumberOfProcessors (the console's hardware threads)
    WR32(si + 24, 586);                                  // dwProcessorType
    WR32(si + 28, 0x10000);                              // dwAllocationGranularity
    WR16(si + 32, 6);                                    // wProcessorLevel
    RET_STD(c, 1, 0);
}
STDRET(k_GetLargePageMinimum, 0, 0)
// GetNumaHighestNodeNumber(ULONG*): one node
void k_GetNumaHighestNodeNumber(X86* c) { WR32(ARG(c, 0), 0); RET_STD(c, 1, 1); }
void k_GetNumaProcessorNode(X86* c) { WR8(ARG(c, 1), 0); RET_STD(c, 2, 1); }
void k_GetNumaNodeProcessorMask(X86* c) { WR32(ARG(c, 1), 0x3f); WR32(ARG(c, 1) + 4, 0); RET_STD(c, 2, 1); }
// FLS: mimalloc registers its thread-exit callback here; slots behave as TLS slots, the callbacks never run (the
// game's threads live as long as it does)
std::mutex g_flsLock;
uint32_t g_flsNext = 200;
void k_FlsAlloc(X86* c) {
    std::lock_guard<std::mutex> l(g_flsLock);
    RET_STD(c, 1, g_flsNext++);
}
STDRET(k_FlsFree, 1, 1)
STDRET(k_FlsSetValue, 2, 1)
// K32GetProcessMemoryInfo(process, PROCESS_MEMORY_COUNTERS*, cb): the guest heap and reservations as its use
void k_GetProcessMemoryInfo(X86* c) {
    uint32_t pmc = ARG(c, 1), cb = ARG(c, 2);
    memset(g_mem + pmc, 0, cb);
    WR32(pmc, cb);
    uint32_t used = guest_heap_used() + guest_vm_committed_bytes();
    if (cb >= 40) {
        WR32(pmc + 12, used);                            // WorkingSetSize
        WR32(pmc + 8, used);                             // PeakWorkingSetSize
        WR32(pmc + 32, used);                            // PagefileUsage
        WR32(pmc + 36, used);
    }
    RET_STD(c, 3, 1);
}
// GetProcessTimes(process, creation, exit, kernel, user): all zero
void k_GetProcessTimes(X86* c) {
    for (int i = 1; i <= 4; ++i) {
        WR32(ARG(c, i), 0);
        WR32(ARG(c, i) + 4, 0);
    }
    RET_STD(c, 5, 1);
}
// GetEnvironmentVariableA(name, buffer, size): none set (mimalloc's MIMALLOC_ options)
void k_GetEnvironmentVariableA(X86* c) { RET_STD(c, 3, 0); }
STDRET(k_GetStdHandle, 1, 0)
void k_WriteConsoleA(X86* c) {
    if (ARG(c, 3)) WR32(ARG(c, 3), ARG(c, 2));
    RET_STD(c, 5, 1);
}
void k_OutputDebugStringA(X86* c) {
    static int lines = 0;
    if (lines++ < 200) recomp_log("debug> %s", guest_str(ARG(c, 0), 400).c_str());
    RET_STD(c, 1, 0);
}
// VerSetConditionMask(mask(8), type, condition) -> ULONGLONG: the mask as given (no version checks pass or fail here)
void k_VerSetConditionMask(X86* c) {
    c->r[0] = ARG(c, 0);
    c->r[2] = ARG(c, 1);
    c->r[4] += 4 + 16;
}
void k_FormatMessageW(X86* c) { RET_STD(c, 7, 0); }
// GetModuleFileNameW(module, buffer, size)
void k_GetModuleFileNameW(X86* c) {
    const char* path = "game\\isaac-ng.exe";
    uint32_t cap = ARG(c, 2);
    if (cap) write_wstr(ARG(c, 1), path, cap);
    RET_STD(c, 3, (uint32_t)strlen(path));
}
void k_GetProcessImageFileNameA(X86* c) {
    guest_write_str(ARG(c, 1), "isaac-ng.exe", ARG(c, 2));
    RET_STD(c, 3, 12);
}
STDRET(k_OpenProcess, 3, 0)
void k_GetTempPathA(X86* c) {
    std::string d = recomp_config().saveDir + "\\";
    if (ARG(c, 0) > d.size()) guest_write_str(ARG(c, 1), d, ARG(c, 0));
    RET_STD(c, 2, (uint32_t)d.size());
}
void k_GetStartupInfoW(X86* c) {
    memset(g_mem + ARG(c, 0), 0, 68);
    WR32(ARG(c, 0), 68);
    RET_STD(c, 1, 0);
}
void k_DeleteFileA(X86* c) {
    std::string p = recomp_host_path(guest_str(ARG(c, 0)), true);
    if (vf_writing(p)) vf_drain();
    RET_STD(c, 1, remove(p.c_str()) == 0 ? 1 : 0);
}
STDRET(k_RemoveDirectoryA, 1, 0)
void k_MoveFileExA(X86* c) {
    std::string from = recomp_host_path(guest_str(ARG(c, 0)), true), to = recomp_host_path(guest_str(ARG(c, 1)), true);
    if (vf_writing(from) || vf_writing(to)) vf_drain();
    if (ARG(c, 2) & 1) remove(to.c_str());               // MOVEFILE_REPLACE_EXISTING
    RET_STD(c, 3, rename(from.c_str(), to.c_str()) == 0 ? 1 : 0);
}
STDRET(k_GetFileTime, 4, 0)
void k_GetModuleInformation(X86* c) {
    uint32_t mi = ARG(c, 2);
    WR32(mi, kGuestImageBase);
    WR32(mi + 4, 0x95e000);                            // the image's size
    WR32(mi + 8, 0);
    RET_STD(c, 4, 1);
}
STDRET(k_GlobalFree, 1, 0)

// ------------------------------------------------------------------------------------------------ USER32 (W)
std::map<std::string, uint32_t> g_props;
std::map<uint32_t, uint32_t> g_longs;
uint32_t g_wndProc = 0;

void u_RegisterClassExW(X86* c) { g_wndProc = RD32(ARG(c, 0) + 8); RET_STD(c, 1, 0xc001); }
void u_CreateWindowExW(X86* c) {
    std::u16string t = ARG(c, 2) ? guest_wstr(ARG(c, 2)) : std::u16string();
    recomp_log("CreateWindowExW '%s' %dx%d", std::string(t.begin(), t.end()).c_str(), (int)ARG(c, 6), (int)ARG(c, 7));
    shims_user32_set_client((int)ARG(c, 6), (int)ARG(c, 7), g_wndProc);
    RET_STD(c, 12, kHwnd);
}
STDRET(u_UnregisterClassW, 2, 1)
STDRET(u_DefWindowProcW, 4, 0)
STDRET(u_DispatchMessageW, 1, 0)
STDRET(u_PeekMessageW, 5, 0)
STDRET(u_WaitMessage, 0, 1)
STDRET(u_MsgWaitForMultipleObjects, 5, 0x102)        // WAIT_TIMEOUT
STDRET(u_PostMessageW, 4, 1)
STDRET(u_SendMessageW, 4, 0)
void u_SendMessageTimeoutA(X86* c) {
    if (ARG(c, 6)) WR32(ARG(c, 6), 0);
    RET_STD(c, 7, 1);
}
void u_GetWindowLongW(X86* c) { RET_STD(c, 2, g_longs[ARG(c, 1)]); }
void u_SetWindowLongW(X86* c) {
    uint32_t old = g_longs[ARG(c, 1)];
    g_longs[ARG(c, 1)] = ARG(c, 2);
    RET_STD(c, 3, old);
}
STDRET(u_GetClassLongW, 2, 0)
std::string prop_key(uint32_t a) {
    if (a < 0x10000) return "#" + std::to_string(a);     // an atom
    std::u16string w = guest_wstr(a);
    return std::string(w.begin(), w.end());
}
void u_SetPropW(X86* c) { g_props[prop_key(ARG(c, 1))] = ARG(c, 2); RET_STD(c, 3, 1); }
void u_GetPropW(X86* c) { RET_STD(c, 2, g_props[prop_key(ARG(c, 1))]); }
void u_RemovePropW(X86* c) {
    std::string k = prop_key(ARG(c, 1));
    uint32_t v = g_props[k];
    g_props.erase(k);
    RET_STD(c, 2, v);
}
STDRET(u_SetWindowTextW, 2, 1)
STDRET(u_LoadCursorW, 2, 0x5000)
STDRET(u_LoadImageW, 6, 0x5008)
STDRET(u_CreateIconIndirect, 1, 0x5010)
STDRET(u_DestroyIcon, 1, 1)
STDRET(u_IsWindow, 1, 1)
STDRET(u_IsWindowVisible, 1, 1)
STDRET(u_IsIconic, 1, 0)
STDRET(u_IsZoomed, 1, 0)
STDRET(u_FlashWindow, 2, 0)
STDRET(u_MoveWindow, 6, 1)
STDRET(u_ScreenToClient, 2, 1)
STDRET(u_ChangeWindowMessageFilterEx, 4, 1)
STDRET(u_RegisterRawInputDevices, 3, 1)
STDRET(u_GetRawInputData, 5, 0)
STDRET(u_RegisterDeviceNotificationW, 3, 0x6000)
STDRET(u_ToUnicode, 6, 0)
STDRET(u_MapVirtualKeyW, 2, 0)
STDRET(u_SetLayeredWindowAttributes, 4, 1)
STDRET(u_GetLayeredWindowAttributes, 4, 0)
STDRET(u_SetWindowPlacement, 2, 1)
STDRET(u_EnumWindows, 2, 1)
STDRET(u_MonitorFromWindow, 2, kHmonitor)
void u_GetAncestor(X86* c) { RET_STD(c, 2, ARG(c, 0)); }
void u_GetLastActivePopup(X86* c) { RET_STD(c, 1, ARG(c, 0)); }
void u_GetWindowThreadProcessId(X86* c) {
    if (ARG(c, 1)) WR32(ARG(c, 1), 1);
    RET_STD(c, 2, 1);
}
void u_GetTitleBarInfo(X86* c) { RET_STD(c, 2, 0); }
void u_ChangeDisplaySettingsExW(X86* c) { RET_STD(c, 5, 0); }   // DISP_CHANGE_SUCCESSFUL
void write_rect(uint32_t r, int l, int t, int rr, int b) {
    WR32(r, (uint32_t)l);
    WR32(r + 4, (uint32_t)t);
    WR32(r + 8, (uint32_t)rr);
    WR32(r + 12, (uint32_t)b);
}
void u_GetWindowRect(X86* c) {
    int w, h;
    gl_window_size(w, h);
    write_rect(ARG(c, 1), 0, 0, w, h);
    RET_STD(c, 2, 1);
}
void u_GetWindowPlacement(X86* c) {
    int w, h;
    gl_window_size(w, h);
    uint32_t p = ARG(c, 1);
    memset(g_mem + p, 0, 44);
    WR32(p, 44);
    WR32(p + 8, 1);                                      // SW_SHOWNORMAL
    write_rect(p + 28, 0, 0, w, h);
    RET_STD(c, 2, 1);
}
void u_SetRect(X86* c) { write_rect(ARG(c, 0), (int)ARG(c, 1), (int)ARG(c, 2), (int)ARG(c, 3), (int)ARG(c, 4)); RET_STD(c, 5, 1); }
void u_OffsetRect(X86* c) {
    uint32_t r = ARG(c, 0);
    int dx = (int)ARG(c, 1), dy = (int)ARG(c, 2);
    write_rect(r, (int)RD32(r) + dx, (int)RD32(r + 4) + dy, (int)RD32(r + 8) + dx, (int)RD32(r + 12) + dy);
    RET_STD(c, 3, 1);
}
void u_PtInRect(X86* c) {
    uint32_t r = ARG(c, 0);
    int x = (int)ARG(c, 1), y = (int)ARG(c, 2);
    RET_STD(c, 3, x >= (int)RD32(r) && x < (int)RD32(r + 8) && y >= (int)RD32(r + 4) && y < (int)RD32(r + 12));
}
// SystemParametersInfoW(action, param, pv, winini): nothing to report beyond zeroes the caller set
STDRET(u_SystemParametersInfoW, 4, 1)

// one display adapter with one monitor, 1280x720 at 60 Hz (as shims_user32.cpp's A calls)
const char* const kAdapter = "\\\\.\\DISPLAY1";
// EnumDisplayDevicesW(device, index, DISPLAY_DEVICEW*, flags)
void u_EnumDisplayDevicesW(X86* c) {
    uint32_t dd = ARG(c, 2);
    if (ARG(c, 1) != 0) {
        RET_STD(c, 4, 0);
        return;
    }
    bool monitor = ARG(c, 0) != 0;                       // a monitor of the adapter named
    write_wstr(dd + 4, monitor ? "\\\\.\\DISPLAY1\\Monitor0" : kAdapter, 32);
    write_wstr(dd + 68, monitor ? "Television" : "Xbox 360", 128);
    WR32(dd + 324, monitor ? 3 : 5);                     // ACTIVE|ATTACHED, or ATTACHED_TO_DESKTOP|PRIMARY_DEVICE
    write_wstr(dd + 328, "", 128);
    write_wstr(dd + 584, "", 128);
    RET_STD(c, 4, 1);
}
void fill_devmodew(uint32_t dm) {
    write_wstr(dm, kAdapter, 32);
    WR16(dm + 68, 220);                                  // dmSize
    WR32(dm + 72, 0x1c0000 | 0x400000 | 0x20);           // BITSPERPEL|PELSWIDTH|PELSHEIGHT|DISPLAYFREQUENCY|POSITION
    WR32(dm + 76, 0);                                    // dmPosition
    WR32(dm + 80, 0);
    WR32(dm + 168, 32);                                  // dmBitsPerPel
    WR32(dm + 172, 1280);                                // dmPelsWidth
    WR32(dm + 176, 720);                                 // dmPelsHeight
    WR32(dm + 184, 60);                                  // dmDisplayFrequency
}
// EnumDisplaySettings(Ex)W(device, mode, DEVMODEW*, ...): the current mode (ENUM_CURRENT/REGISTRY_SETTINGS or 0)
void u_EnumDisplaySettingsW(X86* c) {
    uint32_t mode = ARG(c, 1);
    if (mode != 0xffffffffu && mode != 0xfffffffeu && mode > 0) {
        RET_STD(c, 3, 0);
        return;
    }
    fill_devmodew(ARG(c, 2));
    RET_STD(c, 3, 1);
}
void u_EnumDisplaySettingsExW(X86* c) {
    uint32_t mode = ARG(c, 1);
    if (mode != 0xffffffffu && mode != 0xfffffffeu && mode > 0) {
        RET_STD(c, 4, 0);
        return;
    }
    fill_devmodew(ARG(c, 2));
    RET_STD(c, 4, 1);
}
// GetMonitorInfoW(monitor, MONITORINFOEXW*)
void u_GetMonitorInfoW(X86* c) {
    uint32_t mi = ARG(c, 1);
    write_rect(mi + 4, 0, 0, 1280, 720);
    write_rect(mi + 20, 0, 0, 1280, 720);
    WR32(mi + 36, 1);                                    // MONITORINFOF_PRIMARY
    if (RD32(mi) >= 104) write_wstr(mi + 40, kAdapter, 32);
    RET_STD(c, 2, 1);
}
// EnumDisplayMonitors(dc, clip, callback, data): the one monitor to the callback (stdcall: monitor, dc, rect, data)
void u_EnumDisplayMonitors(X86* c) {
    uint32_t cb = ARG(c, 2), data = ARG(c, 3);
    uint32_t rect = guest_malloc(16);
    write_rect(rect, 0, 0, 1280, 720);
    const uint32_t args[4] = {kHmonitor, 0, rect, data};
    guest_call(c, cb, 4, args, true);
    guest_free(rect);
    RET_STD(c, 4, 1);
}

// ------------------------------------------------------------------------------------------------ GDI32
STDRET(g_CreateDCW, 4, kHdc)
STDRET(g_ChoosePixelFormat, 2, 1)
STDRET(g_GetDeviceGammaRamp, 2, 0)
STDRET(g_SetDeviceGammaRamp, 2, 1)
STDRET(g_CreateBitmap, 5, 0x8000)
STDRET(g_DeleteObject, 1, 1)
STDRET(g_CreateRectRgn, 4, 0x8004)
// CreateDIBSection(dc, BITMAPINFO*, usage, void** bits, section, offset): pixels in guest memory (GLFW's icons and
// cursors write theirs there)
void g_CreateDIBSection(X86* c) {
    uint32_t bi = ARG(c, 1);
    int w = (int)RD32(bi + 4), h = (int)RD32(bi + 8);
    uint32_t bpp = RD16(bi + 14);
    if (h < 0) h = -h;
    uint32_t bytes = (uint32_t)(((w * (int)bpp + 31) / 32) * 4 * h);
    uint32_t bits = guest_calloc(1, bytes ? bytes : 4);
    if (ARG(c, 3)) WR32(ARG(c, 3), bits);
    RET_STD(c, 6, bits ? 0x8008 : 0);
}

// ntdll's RtlVerifyVersionInfo(OSVERSIONINFOEXW*, type mask, condition mask(8)): GLFW calls it (unchecked) for each
// Windows version test; STATUS_REVISION_MISMATCH says older, so it takes its plain paths (AdjustWindowRectEx, no
// per-monitor DPI calls), which the shims answer
void nt_RtlVerifyVersionInfo(X86* c) { RET_STD(c, 4, 0xC0000059u); }

// WGL (GLFW 3.3 looks these up in opengl32.dll): the one window's DC and the one context
STDRET(wgl_GetCurrentDC, 0, kHdc)
STDRET(wgl_GetCurrentContext, 0, kHglrc)

// ------------------------------------------------------------------------------------------------ others
STDRET(a_AdjustTokenPrivileges, 6, 0)
STDRET(a_LookupPrivilegeValueA, 3, 0)
// BCryptGenRandom(algorithm, buffer, size, flags) -> NTSTATUS
void b_GenRandom(X86* c) {
    static std::mt19937 rng((uint32_t)std::chrono::steady_clock::now().time_since_epoch().count());
    uint32_t p = ARG(c, 1), n = ARG(c, 2);
    for (uint32_t i = 0; i < n; ++i) WR8(p + i, (uint8_t)rng());
    RET_STD(c, 4, 0);
}
STDRET(d_SymGetLineFromAddr64, 5, 0)
STDRET(d_SymGetSymFromAddr64, 5, 0)
void d_UnDecorateSymbolName(X86* c) {
    if (ARG(c, 2)) WR8(ARG(c, 1), 0);
    RET_STD(c, 4, 0);
}
void sh_DragAcceptFiles(X86* c) { RET_STD(c, 2, 0); }
STDRET(sh_DragQueryFileW, 4, 0)
STDRET(sh_DragQueryPoint, 2, 0)
STDRET(sh_DragFinish, 1, 0)
void sh_ShellExecuteA(X86* c) {
    recomp_log("ShellExecuteA %s refused", guest_str(ARG(c, 2), 300).c_str());
    RET_STD(c, 6, 2);                                    // ERROR_FILE_NOT_FOUND (under 32: failed)
}

// OpenAL (cdecl): the strings a device and context report
void al_GetString(X86* c) {
    uint32_t p = ARG(c, 0);
    const char* s = p == 0xB001 ? "OpenAL Community" : p == 0xB002 ? "1.1 ALSOFT" : p == 0xB003 ? "OpenAL Soft" : "";
    RET_CDECL(c, guest_static_str(s));
}
void alc_GetString(X86* c) {
    uint32_t p = ARG(c, 1);
    const char* s = (p == 0x1004 || p == 0x1005 || p == 0x1012 || p == 0x1013) ? "OpenAL Soft" : "";
    RET_CDECL(c, guest_static_str(s));
}
CDECLRET(alc_GetProcAddress, 0)
CDECLRET(alc_IsExtensionPresent, 0)

// Steam's newer entry points: initialisation fails (offline), as SteamAPI_Init does in shims_steam.cpp
void st_InternalInit(X86* c) {
    recomp_log("SteamInternal_SteamAPI_Init -> failed (offline)");
    if (ARG(c, 1)) guest_write_str(ARG(c, 1), "Steam is not running", 1024);
    RET_CDECL(c, 1);                                     // k_ESteamAPIInitResult_FailedGeneric
}
CDECLRET(st_FindOrCreateUserInterface, 0)

// libcurl (cdecl): no network
CDECLRET(curl_easy_init, 0)
CDECLRET(curl_mime_init, 0)
CDECLRET(curl_mime_addpart, 0)
CDECLRET(curl_ret_error, 1)                              // CURLE_UNSUPPORTED_PROTOCOL
CDECLRET(curl_ret0, 0)
void curl_easy_strerror(X86* c) { RET_CDECL(c, guest_static_str("no network")); }

// Epic Online Services (stdcall): EOS_Initialize fails, every handle is null, every query empty
void eos_Initialize(X86* c) {
    recomp_log("EOS_Initialize -> failed (offline)");
    RET_STD(c, 1, 0x1A);                                 // EOS_UnexpectedError
}
void eos_ToString(X86* c) { RET_STD(c, 1, guest_static_str("EOS_UnexpectedError")); }
void eos_ByteArray_ToString(X86* c) {
    if (ARG(c, 3)) WR32(ARG(c, 3), 0);
    RET_STD(c, 4, 0x1A);
}
#define EOS0(n) void eos_ret0_##n(X86* c) { RET_STD(c, n, 0); }
EOS0(0) EOS0(1) EOS0(2) EOS0(3) EOS0(4) EOS0(7)
#define EOSERR(n) void eos_err_##n(X86* c) { RET_STD(c, n, 0x1A); }
EOSERR(2) EOSERR(3)

// the CRT additions (cdecl)
void s_strtol(X86* c) {
    char* end = 0;
    const char* s = (const char*)G(ARG(c, 0));
    long v = strtol(s, &end, (int)ARG(c, 2));
    if (ARG(c, 1)) WR32(ARG(c, 1), ARG(c, 0) + (uint32_t)(end - s));
    RET_CDECL(c, (uint32_t)(int32_t)v);
}
void s_strtoul(X86* c) {
    char* end = 0;
    const char* s = (const char*)G(ARG(c, 0));
    unsigned long v = strtoul(s, &end, (int)ARG(c, 2));
    if (ARG(c, 1)) WR32(ARG(c, 1), ARG(c, 0) + (uint32_t)(end - s));
    RET_CDECL(c, (uint32_t)v);
}
void s_fminf(X86* c) { RET_ST0(c, fminf(ARGF(c, 0), ARGF(c, 1))); }
void s_nextafterf(X86* c) { RET_ST0(c, nextafterf(ARGF(c, 0), ARGF(c, 1))); }
void s_stricmp(X86* c) {
    const char* a = (const char*)G(ARG(c, 0));
    const char* b = (const char*)G(ARG(c, 1));
    int r = 0;
    for (size_t i = 0;; ++i) {
        int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]);
        if (x != y || !x) {
            r = x - y;
            break;
        }
    }
    RET_CDECL(c, (uint32_t)r);
}
void s_towupper(X86* c) { RET_CDECL(c, (uint32_t)towupper((wint_t)(ARG(c, 0) & 0xffff)) & 0xffff); }
void s_iswspace(X86* c) { RET_CDECL(c, iswspace((wint_t)(ARG(c, 0) & 0xffff)) ? 1 : 0); }

const ShimDef kRplus[] = {
    {"kernel32.dll!VirtualAlloc", k_VirtualAlloc}, {"kernel32.dll!VirtualFree", k_VirtualFree},
    {"kernel32.dll!VirtualQuery", k_VirtualQuery}, {"kernel32.dll!VirtualUnlock", k_VirtualUnlock},
    {"kernel32.dll!GetSystemInfo", k_GetSystemInfo}, {"kernel32.dll!GetLargePageMinimum", k_GetLargePageMinimum},
    {"kernel32.dll!GetNumaHighestNodeNumber", k_GetNumaHighestNodeNumber},
    {"kernel32.dll!GetNumaProcessorNode", k_GetNumaProcessorNode},
    {"kernel32.dll!GetNumaNodeProcessorMask", k_GetNumaNodeProcessorMask},
    {"kernel32.dll!FlsAlloc", k_FlsAlloc}, {"kernel32.dll!FlsFree", k_FlsFree}, {"kernel32.dll!FlsSetValue", k_FlsSetValue},
    {"kernel32.dll!K32GetProcessMemoryInfo", k_GetProcessMemoryInfo}, {"kernel32.dll!GetProcessTimes", k_GetProcessTimes},
    {"kernel32.dll!GetEnvironmentVariableA", k_GetEnvironmentVariableA}, {"kernel32.dll!GetStdHandle", k_GetStdHandle},
    {"kernel32.dll!WriteConsoleA", k_WriteConsoleA}, {"kernel32.dll!OutputDebugStringA", k_OutputDebugStringA},
    {"kernel32.dll!VerSetConditionMask", k_VerSetConditionMask}, {"kernel32.dll!FormatMessageW", k_FormatMessageW},
    {"kernel32.dll!GetModuleFileNameW", k_GetModuleFileNameW},
    {"kernel32.dll!K32GetProcessImageFileNameA", k_GetProcessImageFileNameA}, {"kernel32.dll!OpenProcess", k_OpenProcess},
    {"kernel32.dll!GetTempPathA", k_GetTempPathA}, {"kernel32.dll!GetStartupInfoW", k_GetStartupInfoW},
    {"kernel32.dll!DeleteFileA", k_DeleteFileA}, {"kernel32.dll!RemoveDirectoryA", k_RemoveDirectoryA},
    {"kernel32.dll!MoveFileExA", k_MoveFileExA}, {"kernel32.dll!GetFileTime", k_GetFileTime},
    {"kernel32.dll!K32GetModuleInformation", k_GetModuleInformation}, {"kernel32.dll!GlobalFree", k_GlobalFree},
    {"user32.dll!RegisterClassExW", u_RegisterClassExW}, {"user32.dll!CreateWindowExW", u_CreateWindowExW},
    {"user32.dll!UnregisterClassW", u_UnregisterClassW}, {"user32.dll!DefWindowProcW", u_DefWindowProcW},
    {"user32.dll!DispatchMessageW", u_DispatchMessageW}, {"user32.dll!PeekMessageW", u_PeekMessageW},
    {"user32.dll!WaitMessage", u_WaitMessage}, {"user32.dll!MsgWaitForMultipleObjects", u_MsgWaitForMultipleObjects},
    {"user32.dll!PostMessageW", u_PostMessageW}, {"user32.dll!SendMessageW", u_SendMessageW},
    {"user32.dll!SendMessageTimeoutA", u_SendMessageTimeoutA}, {"user32.dll!GetWindowLongW", u_GetWindowLongW},
    {"user32.dll!SetWindowLongW", u_SetWindowLongW}, {"user32.dll!GetClassLongW", u_GetClassLongW},
    {"user32.dll!SetPropW", u_SetPropW}, {"user32.dll!GetPropW", u_GetPropW}, {"user32.dll!RemovePropW", u_RemovePropW},
    {"user32.dll!SetWindowTextW", u_SetWindowTextW}, {"user32.dll!LoadCursorW", u_LoadCursorW},
    {"user32.dll!LoadImageW", u_LoadImageW}, {"user32.dll!CreateIconIndirect", u_CreateIconIndirect},
    {"user32.dll!DestroyIcon", u_DestroyIcon}, {"user32.dll!IsWindow", u_IsWindow},
    {"user32.dll!IsWindowVisible", u_IsWindowVisible}, {"user32.dll!IsIconic", u_IsIconic}, {"user32.dll!IsZoomed", u_IsZoomed},
    {"user32.dll!FlashWindow", u_FlashWindow}, {"user32.dll!MoveWindow", u_MoveWindow},
    {"user32.dll!ScreenToClient", u_ScreenToClient}, {"user32.dll!ChangeWindowMessageFilterEx", u_ChangeWindowMessageFilterEx},
    {"user32.dll!RegisterRawInputDevices", u_RegisterRawInputDevices}, {"user32.dll!GetRawInputData", u_GetRawInputData},
    {"user32.dll!RegisterDeviceNotificationW", u_RegisterDeviceNotificationW}, {"user32.dll!ToUnicode", u_ToUnicode},
    {"user32.dll!MapVirtualKeyW", u_MapVirtualKeyW}, {"user32.dll!SetLayeredWindowAttributes", u_SetLayeredWindowAttributes},
    {"user32.dll!GetLayeredWindowAttributes", u_GetLayeredWindowAttributes},
    {"user32.dll!SetWindowPlacement", u_SetWindowPlacement}, {"user32.dll!GetWindowPlacement", u_GetWindowPlacement},
    {"user32.dll!EnumWindows", u_EnumWindows}, {"user32.dll!MonitorFromWindow", u_MonitorFromWindow},
    {"user32.dll!GetAncestor", u_GetAncestor}, {"user32.dll!GetLastActivePopup", u_GetLastActivePopup},
    {"user32.dll!GetWindowThreadProcessId", u_GetWindowThreadProcessId}, {"user32.dll!GetTitleBarInfo", u_GetTitleBarInfo},
    {"user32.dll!ChangeDisplaySettingsExW", u_ChangeDisplaySettingsExW}, {"user32.dll!GetWindowRect", u_GetWindowRect},
    {"user32.dll!SetRect", u_SetRect}, {"user32.dll!OffsetRect", u_OffsetRect}, {"user32.dll!PtInRect", u_PtInRect},
    {"user32.dll!SystemParametersInfoW", u_SystemParametersInfoW},
    {"user32.dll!EnumDisplayDevicesW", u_EnumDisplayDevicesW}, {"user32.dll!EnumDisplaySettingsW", u_EnumDisplaySettingsW},
    {"user32.dll!EnumDisplaySettingsExW", u_EnumDisplaySettingsExW}, {"user32.dll!GetMonitorInfoW", u_GetMonitorInfoW},
    {"user32.dll!EnumDisplayMonitors", u_EnumDisplayMonitors},
    {"gdi32.dll!CreateDCW", g_CreateDCW}, {"gdi32.dll!ChoosePixelFormat", g_ChoosePixelFormat},
    {"gdi32.dll!GetDeviceGammaRamp", g_GetDeviceGammaRamp}, {"gdi32.dll!SetDeviceGammaRamp", g_SetDeviceGammaRamp},
    {"gdi32.dll!CreateBitmap", g_CreateBitmap}, {"gdi32.dll!DeleteObject", g_DeleteObject},
    {"gdi32.dll!CreateRectRgn", g_CreateRectRgn}, {"gdi32.dll!CreateDIBSection", g_CreateDIBSection},
    {"opengl32.dll!wglGetCurrentDC", wgl_GetCurrentDC}, {"opengl32.dll!wglGetCurrentContext", wgl_GetCurrentContext},
    {"advapi32.dll!AdjustTokenPrivileges", a_AdjustTokenPrivileges},
    {"advapi32.dll!LookupPrivilegeValueA", a_LookupPrivilegeValueA},
    {"bcrypt.dll!BCryptGenRandom", b_GenRandom},
    {"dbghelp.dll!SymGetLineFromAddr64", d_SymGetLineFromAddr64}, {"dbghelp.dll!SymGetSymFromAddr64", d_SymGetSymFromAddr64},
    {"dbghelp.dll!UnDecorateSymbolName", d_UnDecorateSymbolName},
    {"shell32.dll!DragAcceptFiles", sh_DragAcceptFiles}, {"shell32.dll!DragQueryFileW", sh_DragQueryFileW},
    {"shell32.dll!DragQueryPoint", sh_DragQueryPoint}, {"shell32.dll!DragFinish", sh_DragFinish},
    {"shell32.dll!ShellExecuteA", sh_ShellExecuteA},
    {"openal32.dll!alGetString", al_GetString}, {"openal32.dll!alcGetString", alc_GetString},
    {"openal32.dll!alcGetProcAddress", alc_GetProcAddress}, {"openal32.dll!alcIsExtensionPresent", alc_IsExtensionPresent},
    {"steam_api.dll!SteamInternal_SteamAPI_Init", st_InternalInit},
    {"steam_api.dll!SteamInternal_FindOrCreateUserInterface", st_FindOrCreateUserInterface},
    {"libcurl.dll!curl_easy_init", curl_easy_init}, {"libcurl.dll!curl_mime_init", curl_mime_init},
    {"libcurl.dll!curl_mime_addpart", curl_mime_addpart}, {"libcurl.dll!curl_mime_name", curl_ret_error},
    {"libcurl.dll!curl_mime_data", curl_ret_error}, {"libcurl.dll!curl_mime_filedata", curl_ret_error},
    {"libcurl.dll!curl_easy_setopt", curl_ret_error}, {"libcurl.dll!curl_easy_perform", curl_ret_error},
    {"libcurl.dll!curl_easy_cleanup", curl_ret0}, {"libcurl.dll!curl_mime_free", curl_ret0},
    {"libcurl.dll!curl_easy_strerror", curl_easy_strerror},
    {"api-ms-win-crt-convert-l1-1-0.dll!strtol", s_strtol}, {"api-ms-win-crt-convert-l1-1-0.dll!strtoul", s_strtoul},
    {"api-ms-win-crt-math-l1-1-0.dll!fminf", s_fminf}, {"api-ms-win-crt-math-l1-1-0.dll!nextafterf", s_nextafterf},
    {"api-ms-win-crt-string-l1-1-0.dll!_stricmp", s_stricmp}, {"api-ms-win-crt-string-l1-1-0.dll!iswspace", s_iswspace},
    {"api-ms-win-crt-string-l1-1-0.dll!towupper", s_towupper},
};

// EOS by name and stdcall argument bytes (the import names carry them: _EOS_Platform_Tick@4)
struct EosDef {
    const char* name;
    ShimFn fn;
};
const EosDef kEos[] = {
    {"_EOS_Initialize@4", eos_Initialize}, {"_EOS_EResult_ToString@4", eos_ToString},
    {"_EOS_ByteArray_ToString@16", eos_ByteArray_ToString},
};
}  // namespace

void shims_rplus_register() {
    shim_register(kRplus, (int)(sizeof(kRplus) / sizeof(kRplus[0])));
    shim_register_dynamic("ntdll.dll", "RtlVerifyVersionInfo", nt_RtlVerifyVersionInfo);
    // every other EOS import: zero (a null handle, no result, a count of 0), its arguments popped
    static const char* const kEosNames[] = {
        // since v1.9.7.22
        "_EOS_Auth_DeletePersistentAuth@16", "_EOS_Auth_Logout@16", "_EOS_Connect_Logout@16",
        "_EOS_EpicAccountId_FromString@4", "_EOS_Friends_RemoveNotifyBlockedUsersUpdate@12",
        "_EOS_Friends_RemoveNotifyFriendsUpdate@12", "_EOS_Friends_SendInvite@16",
        "_EOS_IntegratedPlatformOptionsContainer_Add@8", "_EOS_IntegratedPlatformOptionsContainer_Release@4",
        "_EOS_IntegratedPlatform_AddNotifyUserLoginStatusChanged@16",
        "_EOS_IntegratedPlatform_CreateIntegratedPlatformOptionsContainer@8",
        "_EOS_IntegratedPlatform_RemoveNotifyUserLoginStatusChanged@12",
        "_EOS_Lobby_RemoveNotifyJoinLobbyAccepted@12", "_EOS_Lobby_RemoveNotifyLobbyInviteAccepted@12",
        "_EOS_Logging_SetCallback@4", "_EOS_Logging_SetLogLevel@8", "_EOS_P2P_AcceptConnection@8",
        "_EOS_P2P_AddNotifyPeerConnectionRequest@16", "_EOS_P2P_RemoveNotifyPeerConnectionRequest@12",
        "_EOS_Platform_GetIntegratedPlatformInterface@4", "_EOS_Platform_GetUIInterface@4",
        "_EOS_ProductUserId_ToString@12", "_EOS_UI_ShowBlockPlayer@16", "_EOS_UI_ShowFriends@16",
        "_EOS_UI_ShowNativeProfile@16",
        "_EOS_Auth_CopyUserAuthToken@16", "_EOS_Auth_LinkAccount@16", "_EOS_Auth_Login@16", "_EOS_Auth_Token_Release@4",
        "_EOS_Connect_AddNotifyAuthExpiration@16", "_EOS_Connect_CopyProductUserInfo@12", "_EOS_Connect_CreateUser@16",
        "_EOS_Connect_ExternalAccountInfo_Release@4", "_EOS_Connect_GetExternalAccountMapping@8", "_EOS_Connect_Login@16",
        "_EOS_Connect_QueryExternalAccountMappings@16", "_EOS_Connect_QueryProductUserIdMappings@16",
        "_EOS_EpicAccountId_IsValid@4", "_EOS_EpicAccountId_ToString@12", "_EOS_Friends_AddNotifyBlockedUsersUpdate@16",
        "_EOS_Friends_AddNotifyFriendsUpdate@16", "_EOS_Friends_GetBlockedUserAtIndex@8", "_EOS_Friends_GetBlockedUsersCount@8",
        "_EOS_Friends_GetFriendAtIndex@8", "_EOS_Friends_GetFriendsCount@8", "_EOS_Friends_QueryFriends@16",
        "_EOS_LobbyDetails_CopyAttributeByKey@12", "_EOS_LobbyDetails_CopyInfo@12",
        "_EOS_LobbyDetails_CopyMemberAttributeByKey@12", "_EOS_LobbyDetails_GetLobbyOwner@8",
        "_EOS_LobbyDetails_GetMemberByIndex@8", "_EOS_LobbyDetails_GetMemberCount@8", "_EOS_LobbyDetails_Info_Release@4",
        "_EOS_LobbyDetails_Release@4", "_EOS_LobbyModification_AddAttribute@8", "_EOS_LobbyModification_AddMemberAttribute@8",
        "_EOS_LobbyModification_Release@4", "_EOS_LobbyModification_RemoveAttribute@8",
        "_EOS_LobbyModification_RemoveMemberAttribute@8", "_EOS_LobbyModification_SetBucketId@8",
        "_EOS_LobbyModification_SetPermissionLevel@8", "_EOS_LobbySearch_CopySearchResultByIndex@12",
        "_EOS_LobbySearch_Find@16", "_EOS_LobbySearch_GetSearchResultCount@8", "_EOS_LobbySearch_Release@4",
        "_EOS_LobbySearch_SetLobbyId@8", "_EOS_LobbySearch_SetParameter@8", "_EOS_Lobby_AddNotifyJoinLobbyAccepted@16",
        "_EOS_Lobby_AddNotifyLobbyInviteAccepted@16", "_EOS_Lobby_AddNotifyLobbyMemberStatusReceived@16",
        "_EOS_Lobby_Attribute_Release@4", "_EOS_Lobby_CopyLobbyDetailsHandle@12",
        "_EOS_Lobby_CopyLobbyDetailsHandleByInviteId@12", "_EOS_Lobby_CopyLobbyDetailsHandleByUiEventId@12",
        "_EOS_Lobby_CreateLobby@16", "_EOS_Lobby_CreateLobbySearch@12", "_EOS_Lobby_JoinLobby@16", "_EOS_Lobby_LeaveLobby@16",
        "_EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived@12", "_EOS_Lobby_UpdateLobby@16",
        "_EOS_Lobby_UpdateLobbyModification@12", "_EOS_P2P_GetNextReceivedPacketSize@12", "_EOS_P2P_ReceivePacket@28",
        "_EOS_P2P_SendPacket@8", "_EOS_Platform_Create@4", "_EOS_Platform_GetAuthInterface@4",
        "_EOS_Platform_GetConnectInterface@4", "_EOS_Platform_GetFriendsInterface@4", "_EOS_Platform_GetLobbyInterface@4",
        "_EOS_Platform_GetP2PInterface@4", "_EOS_Platform_GetPresenceInterface@4", "_EOS_Platform_GetUserInfoInterface@4",
        "_EOS_Platform_Release@4", "_EOS_Platform_Tick@4", "_EOS_PresenceModification_Release@4",
        "_EOS_PresenceModification_SetData@8", "_EOS_Presence_CopyPresence@12", "_EOS_Presence_CreatePresenceModification@12",
        "_EOS_Presence_HasPresence@8", "_EOS_Presence_Info_Release@4", "_EOS_Presence_QueryPresence@16",
        "_EOS_Presence_SetPresence@16", "_EOS_Shutdown@0", "_EOS_UserInfo_QueryUserInfoByExternalAccount@16",
    };
    std::vector<ShimDef> defs;
    static std::vector<std::string> names;
    names.reserve(256);              // their c_str()s are kept
    for (size_t i = 0; i < sizeof(kEos) / sizeof(kEos[0]); ++i) {
        names.push_back(std::string("eossdk-win32-shipping.dll!") + kEos[i].name);
        defs.push_back(ShimDef{names.back().c_str(), kEos[i].fn});
    }
    for (size_t i = 0; i < sizeof(kEosNames) / sizeof(kEosNames[0]); ++i) {
        const char* at = strrchr(kEosNames[i], '@');
        int bytes = atoi(at + 1);
        // the Copy/Find/Query/Login/Create calls with an out parameter report an error; the rest return 0
        ShimFn fn = bytes == 0 ? eos_ret0_0 : bytes == 4 ? eos_ret0_1 : bytes == 8 ? eos_ret0_2 : bytes == 12 ? eos_ret0_3
                  : bytes == 16 ? eos_ret0_4 : eos_ret0_7;
        if (strstr(kEosNames[i], "_Copy") && bytes == 12) fn = eos_err_3;
        if (strstr(kEosNames[i], "_Copy") && bytes == 8) fn = eos_err_2;
        names.push_back(std::string("eossdk-win32-shipping.dll!") + kEosNames[i]);
        defs.push_back(ShimDef{names.back().c_str(), fn});
    }
    shim_register(defs.data(), (int)defs.size());
}

// The engine's sprite colours (translate.py HOST). KColor's constructor from a packed 0xAARRGGBB word (F_a30b10,
// this ecx, the word on the stack, ret 4) stores r, g, b and a as v / 255.0f and a zero word after them; translated
// it ran each byte through a 128-bit register and a double, ~700 ns a call on the console, and the menu makes 6,857 a
// frame (console boot 33: 15% of its frame). The table holds each byte's quotient as divss rounds it (v / 255 is a
// repeating 8-bit pattern in binary, so no rounding of it ties). The registers are left as the code leaves them: eax
// this, edx the alpha byte, xmm0 the alpha float in lane 0, xmm1 255.0f in lane 0, their other lanes zero.
namespace {
struct ByteFloats {
    uint32_t bits[256];
    ByteFloats() {
        for (int v = 0; v < 256; ++v) {
            volatile float q = (float)v / 255.0f;
            float f = q;
            memcpy(&bits[v], &f, 4);
        }
    }
};
const ByteFloats g_byteFloats;
// ISAAC360_SPRITE_HOOKS=0: the game's translated code runs instead (to compare the two)
const bool g_spriteHooks = !getenv("ISAAC360_SPRITE_HOOKS") || atoi(getenv("ISAAC360_SPRITE_HOOKS")) != 0;

void kcolor_registers(X86* c, uint32_t alpha) {
    X86Xmm x;
    memset(&x, 0, sizeof(x));
    x.u[X32(0)] = g_byteFloats.bits[alpha];
    c->x[0] = x;
    x.u[X32(0)] = 0x437f0000u;                           // 255.0f
    c->x[1] = x;
}
}  // namespace

extern "C" int hle_kcolor_argb(X86* c) {
    if (!g_spriteHooks) return 0;
    uint32_t self = c->r[1], esp = c->r[4], argb = RD32(esp + 4);
    WR32(self + 0x10, 0);
    WR32(self, g_byteFloats.bits[(argb >> 16) & 0xff]);
    WR32(self + 4, g_byteFloats.bits[(argb >> 8) & 0xff]);
    WR32(self + 8, g_byteFloats.bits[argb & 0xff]);
    WR32(self + 12, g_byteFloats.bits[argb >> 24]);
    kcolor_registers(c, argb >> 24);
    c->r[0] = self;
    c->r[2] = argb >> 24;
    c->r[4] = esp + 8;
    return 1;
}

// The sprite colour set's copy constructor (F_a32560, this ecx, the source on the stack, ret 4): it builds its four
// colours white (four F_a30b10 calls) and its other fields, then copies the source's 0x70 bytes over all of them
// (rep movsd), 1,557 a frame in the menu: the copy alone. An overlapping source (never seen) runs the game's code.
extern "C" int hle_sprite_colors_copy(X86* c) {
    if (!g_spriteHooks) return 0;
    uint32_t self = c->r[1], esp = c->r[4], src = RD32(esp + 4);
    if (src < self + 0x70 && self < src + 0x70) return 0;
    for (uint32_t i = 0; i < 0x70; i += 4) WR32(self + i, RD32(src + i));
    kcolor_registers(c, 0xff);
    c->r[0] = self;
    c->r[1] = 0;                                         // rep movsd's count
    c->r[2] = 0xff;
    c->r[4] = esp + 8;
    return 1;
}

// The menus' sprites that are nowhere near the screen (translate.py HOST). The menu manager's render (F_9a9490) draws
// its background and then every one of its ~24 menus each frame, each at the camera's offset plus the menu's place
// on the menu sheet, whether that page is on screen or pages away: ~230 sprite renders, ~1,800 layer renders and
// ~930 quads a frame, of which ~80 reach the screen (the batch drops the rest only after they are built). On the
// console that work was most of the menu's frame (~26-32 ms). While the menu manager renders, a sprite render
// (F_40b330: this ecx, then the position, two clamp vectors; ret 12) whose position lies more than a margin of
// screens outside the screen (its width and height: the game's floats at 0xCA7EBC and 0xCA8110) is skipped: none of
// its layers could reach the screen. ISAAC360_MENU_CULL=0 draws them all; ISAAC360_MENU_CULL_MARGIN (screens, 0.5)
// sets the margin; ISAAC360_MENU_CULL_LOG=1 logs each 600 frames' sprite renders and those beyond several margins.
extern "C" void F_9a9490(X86* c);
namespace {
std::atomic<X86*> g_menuRenderCpu(nullptr);     // the CPU inside the menu manager's render (the main thread)
int g_menuCull = -1;
float g_menuMargin = 0.5f;
bool g_menuCullLog = false;
uint64_t g_menuSprites = 0, g_menuBeyond[4] = {0, 0, 0, 0};
uint64_t g_menuTexts = 0, g_menuTextBeyond[4] = {0, 0, 0, 0};
float g_menuTextMargin = 1.0f;
const float kMenuMargins[4] = {0.25f, 0.5f, 1.0f, 2.0f};
uint32_t g_menuRenders = 0;

void menu_cull_init() {
    if (g_menuCull >= 0) return;
    const char* v = getenv("ISAAC360_MENU_CULL");
    g_menuCull = !v || atoi(v) != 0;
    if ((v = getenv("ISAAC360_MENU_CULL_MARGIN"))) g_menuMargin = (float)atof(v);
    if ((v = getenv("ISAAC360_MENU_CULL_TEXT_MARGIN"))) g_menuTextMargin = (float)atof(v);
    g_menuCullLog = getenv("ISAAC360_MENU_CULL_LOG") && atoi(getenv("ISAAC360_MENU_CULL_LOG"));
}
}  // namespace

extern "C" int hle_menu_render(X86* c) {
    menu_cull_init();
    if (!g_menuCull && !g_menuCullLog) return 0;
    if (g_menuRenderCpu.load(std::memory_order_relaxed) == c) return 0;      // the call below
    g_menuRenderCpu.store(c, std::memory_order_relaxed);
    F_9a9490(c);
    g_menuRenderCpu.store(nullptr, std::memory_order_relaxed);
    if (g_menuCullLog && ++g_menuRenders == 600) {
        recomp_log("menu cull: %.1f sprite renders a frame; beyond 0.25 screens %.1f, 0.5 %.1f, 1 %.1f, 2 %.1f (margin %.2f, %s)",
                   g_menuSprites / 600.0, g_menuBeyond[0] / 600.0, g_menuBeyond[1] / 600.0, g_menuBeyond[2] / 600.0,
                   g_menuBeyond[3] / 600.0, g_menuMargin, g_menuCull ? "culling" : "not culling");
        recomp_log("menu cull: %.1f text draws a frame; beyond 0.25 screens %.1f, 0.5 %.1f, 1 %.1f, 2 %.1f (margin %.2f)",
                   g_menuTexts / 600.0, g_menuTextBeyond[0] / 600.0, g_menuTextBeyond[1] / 600.0,
                   g_menuTextBeyond[2] / 600.0, g_menuTextBeyond[3] / 600.0, g_menuTextMargin);
        g_menuRenders = 0;
        g_menuSprites = g_menuBeyond[0] = g_menuBeyond[1] = g_menuBeyond[2] = g_menuBeyond[3] = 0;
        g_menuTexts = g_menuTextBeyond[0] = g_menuTextBeyond[1] = g_menuTextBeyond[2] = g_menuTextBeyond[3] = 0;
    }
    return 1;
}

extern "C" int hle_menu_sprite_render(X86* c) {
    if (g_menuRenderCpu.load(std::memory_order_relaxed) != c) return 0;
    uint32_t esp = c->r[4], pos = RD32(esp + 4);
    if (!pos) return 0;
    float x = RDF(pos), y = RDF(pos + 4), w = RDF(0xCA7EBC), h = RDF(0xCA8110);
    if (!(x == x && y == y && w > 0.0f && h > 0.0f)) return 0;
    // how far outside the screen, in screens (0 on it)
    float dx = x < 0.0f ? -x / w : x > w ? (x - w) / w : 0.0f;
    float dy = y < 0.0f ? -y / h : y > h ? (y - h) / h : 0.0f;
    float d = dx > dy ? dx : dy;
    if (g_menuCullLog) {
        ++g_menuSprites;
        for (int i = 0; i < 4; ++i) g_menuBeyond[i] += d > kMenuMargins[i];
    }
    if (!g_menuCull || d <= g_menuMargin) return 0;
    c->r[4] = esp + 16;                                  // its return address and three arguments
    return 1;
}

// The menus' text likewise: the font's string draw (F_a3d740: the font ecx, x and y in xmm2 and xmm3's first lanes,
// nine stack words; ret 0x24) while the menu manager renders, its position more than ISAAC360_MENU_CULL_TEXT_MARGIN
// screens (1: a string is drawn from its box, centred strings reach either side of it) outside the screen. ~1,350
// characters a frame were set (UTF-8 decode, glyph search, a quad each) for the ~80 quads that reach it.
extern "C" int hle_menu_text_draw(X86* c) {
    if (g_menuRenderCpu.load(std::memory_order_relaxed) != c) return 0;
    float x = c->x[2].f[X32(0)], y = c->x[3].f[X32(0)], w = RDF(0xCA7EBC), h = RDF(0xCA8110);
    if (!(x == x && y == y && w > 0.0f && h > 0.0f)) return 0;
    float dx = x < 0.0f ? -x / w : x > w ? (x - w) / w : 0.0f;
    float dy = y < 0.0f ? -y / h : y > h ? (y - h) / h : 0.0f;
    float d = dx > dy ? dx : dy;
    if (g_menuCullLog) {
        ++g_menuTexts;
        for (int i = 0; i < 4; ++i) g_menuTextBeyond[i] += d > kMenuMargins[i];
    }
    if (!g_menuCull || d <= g_menuTextMargin) return 0;
    c->r[4] += 40;                                       // its return address and nine arguments
    return 1;
}

// The quad transforms of every sprite layer's render (F_40afb0's calls; ~1,400 each a frame in console boot 46's Hush
// fight, ~700 in Dross's largest room): a quad's four corners (this ecx: x, y pairs) scaled (F_a31f10, the origin and
// the scale on the stack, ret 8; skipped at 1, 1) or rotated (F_a31d20, the origin on the stack and the angle in xmm2,
// ret 4; skipped at 0, by cos and sin as the game's float wrappers F_41ea80/F_41ea60 compute them: the double's cos,
// rounded) about the origin. The same float operations in the same order give the same bits (no contraction: the
// console builds with -ffp-contract=off). Both return the quad. ISAAC360_SPRITE_HOOKS=0 runs the game's code.
namespace {
// ISAAC360_SPRITE_HOOK_CHECK=1: each quad transform also runs the game's code (the hook stands aside for it) and the
// corners are compared bit for bit with the host's; the differences are logged (the first 20) and counted
const bool g_quadCheck = getenv("ISAAC360_SPRITE_HOOK_CHECK") && atoi(getenv("ISAAC360_SPRITE_HOOK_CHECK")) != 0;
bool g_quadInCheck = false;
uint64_t g_quadChecked = 0, g_quadDiffer = 0;
// a layer hook's check is running the game's F_40abb0/F_40afb0 (hle_layer_*): the quad hooks inside it compute as
// in play, without a check of their own (whose call of the game's code would change the registers compared)
bool g_layerInCheck = false;

// the game's own transform (args below the caller's stack), then its corners against the host's (out)
void quad_check(X86* c, const char* what, uint32_t fn, uint32_t q, uint32_t esp, const uint32_t* args, int nargs,
                const float* out) {
    c->r[4] = esp - 64;
    c->r[1] = q;
    g_quadInCheck = true;
    guest_call(c, fn, nargs, args, true);
    g_quadInCheck = false;
    ++g_quadChecked;
    for (int i = 0; i < 8; ++i) {
        uint32_t want;
        memcpy(&want, &out[i], 4);
        if (RD32(q + 4 * i) != want) {
            if (++g_quadDiffer <= 20)
                recomp_log("sprite hook check: %s corner value %d: the game's %08x, the host's %08x", what, i,
                           RD32(q + 4 * i), want);
            break;
        }
    }
    if ((g_quadChecked & (g_quadChecked - 1)) == 0 && g_quadChecked >= 1024)
        recomp_log("sprite hook check: %llu quad transforms compared, %llu differ", (unsigned long long)g_quadChecked,
                   (unsigned long long)g_quadDiffer);
}
}  // namespace

extern "C" int hle_quad_scale(X86* c) {
    if (!g_spriteHooks || g_quadInCheck) return 0;
    const uint32_t q = c->r[1], esp = c->r[4], origin = RD32(esp + 4), scale = RD32(esp + 8);
    if ((origin + 8 > q && origin < q + 32) || (scale + 8 > q && scale < q + 32)) return 0;   // read after the writes
    float out[8];
    for (int i = 0; i < 8; ++i) out[i] = RDF(q + 4 * i);
    const float sx = RDF(scale), sy = RDF(scale + 4);
    if (!(sx == 1.0f && sy == 1.0f)) {                   // NaN computes, as the game's ucomiss/jp
        const float ox = RDF(origin), oy = RDF(origin + 4), nx = -ox, ny = -oy;
        for (int i = 0; i < 8; i += 2) {
            float x = nx + out[i], y = ny + out[i + 1];
            x = x * sx;
            y = y * sy;
            out[i] = x + ox;
            out[i + 1] = y + oy;
        }
    }
    if (g_quadCheck && !g_layerInCheck) {
        const uint32_t args[2] = {origin, scale};
        quad_check(c, "scale", 0xa31f10, q, esp, args, 2, out);
    } else {
        for (int i = 0; i < 8; ++i) WRF(q + 4 * i, out[i]);
    }
    c->r[0] = q;
    c->r[1] = q;
    c->r[2] = scale;
    c->r[4] = esp + 12;
    return 1;
}

extern "C" int hle_quad_rotate(X86* c) {
    if (!g_spriteHooks || g_quadInCheck) return 0;
    const uint32_t q = c->r[1], esp = c->r[4], origin = RD32(esp + 4);
    if (origin + 8 > q && origin < q + 32) return 0;     // the game reads the origin after its writes
    float out[8];
    for (int i = 0; i < 8; ++i) out[i] = RDF(q + 4 * i);
    const float angle = c->x[2].f[X32(0)];
    if (!(angle == 0.0f)) {
        const float co = (float)cos((double)angle), si = (float)sin((double)angle);
        const float ox = RDF(origin), oy = RDF(origin + 4), nx = -ox, ny = -oy;
        for (int i = 0; i < 8; i += 2) {
            const float x = nx + out[i], y = ny + out[i + 1];
            const float xc = x * co, ys = y * si, yc = y * co, xs = x * si;
            const float rx = xc - ys, ry = yc + xs;
            out[i] = rx + ox;
            out[i + 1] = ry + oy;
        }
    }
    if (g_quadCheck && !g_layerInCheck) {
        const uint32_t args[1] = {origin};
        quad_check(c, "rotate", 0xa31d20, q, esp, args, 1, out);
    } else {
        for (int i = 0; i < 8; ++i) WRF(q + 4 * i, out[i]);
    }
    c->r[0] = q;
    c->r[1] = q;
    c->r[4] = esp + 8;
    return 1;
}


// The rest of a sprite layer's quad, natively: F_40abb0 (its crop corners: the frame's rectangle less the crop
// insets over the scale, flips, a shake from the game's xorshift, the layer's offset) and F_40afb0 (its screen quad:
// pivot, flips, position, the white vertex colours of F_a30b10(-1) through F_a322c0, the layer's and the sprite's
// scale and rotation as F_a31f10/F_a31d20). Both run for every layer drawn (~1,700 a frame in the stress test's
// Trisagion, ~6% of its console time). The same float operations on the same values in the same order (each SSE
// instruction's one rounding; flips as sign-bit flips; comparisons ordered, as comiss/seta), the same outputs, and
// the registers as the game's code leaves them with the quad hooks in place (eax, ecx, edx; xmm0-7, which its
// callers reload). ISAAC360_LAYER_HOOKS=0 runs the game's code; ISAAC360_SPRITE_HOOK_CHECK=1 runs both and compares
// every output byte, the shake's state and the registers (the game's results kept).
namespace {
const bool g_layerHooks = !getenv("ISAAC360_LAYER_HOOKS") || atoi(getenv("ISAAC360_LAYER_HOOKS")) != 0;
uint64_t g_layerChecked = 0, g_layerDiffer = 0;

uint32_t f_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
float bits_f(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}
float flip_sign(float f, uint32_t mask) { return bits_f(f_bits(f) ^ mask); }

// the quad transforms as hle_quad_scale/hle_quad_rotate compute them
void corners_scale(float* q, float ox, float oy, float sx, float sy) {
    if (sx == 1.0f && sy == 1.0f) return;
    const float nx = -ox, ny = -oy;
    for (int i = 0; i < 8; i += 2) {
        float x = nx + q[i], y = ny + q[i + 1];
        x = x * sx;
        y = y * sy;
        q[i] = x + ox;
        q[i + 1] = y + oy;
    }
}
void corners_rotate(float* q, float ox, float oy, float angle) {
    if (angle == 0.0f) return;
    const float co = (float)cos((double)angle), si = (float)sin((double)angle);
    const float nx = -ox, ny = -oy;
    for (int i = 0; i < 8; i += 2) {
        const float x = nx + q[i], y = ny + q[i + 1];
        const float xc = x * co, ys = y * si, yc = y * co, xs = x * si;
        const float rx = xc - ys, ry = yc + xs;
        q[i] = rx + ox;
        q[i + 1] = ry + oy;
    }
}

// [a, a + n) and [b, b + m) share a byte
bool spans_meet(uint32_t a, uint32_t n, uint32_t b, uint32_t m) { return a < b + m && b < a + n; }

// the registers a hook leaves: eax, ecx, edx and xmm0-7 (lane 0; the others zero, as each one is here)
struct LayerRegs {
    uint32_t eax, ecx, edx;
    float x[8];
};

void layer_regs_set(X86* c, const LayerRegs& r) {
    c->r[0] = r.eax;
    c->r[1] = r.ecx;
    c->r[2] = r.edx;
    for (int i = 0; i < 8; ++i) {
        X86Xmm v;
        memset(&v, 0, sizeof(v));
        v.u[X32(0)] = f_bits(r.x[i]);
        c->x[i] = v;
    }
}

void put_floats(uint8_t* b, const float* f, int n) {
    for (int i = 0; i < n; ++i) {
        const uint32_t u = f_bits(f[i]);
        b[4 * i] = (uint8_t)u;
        b[4 * i + 1] = (uint8_t)(u >> 8);
        b[4 * i + 2] = (uint8_t)(u >> 16);
        b[4 * i + 3] = (uint8_t)(u >> 24);
    }
}

// The stack a check's call of the game's function runs on: below the hooked call's own (esp - 128), with its seven
// arguments and guest_call's return marker; the esp the function then sees.
const uint32_t kCheckDrop = 128;
uint32_t check_entry_esp(uint32_t esp) { return esp - kCheckDrop - 4 * 7 - 4; }

// check mode: the game's function (args as the call had them), then its outputs and registers against the host's
void layer_check(X86* c, const char* what, uint32_t fn, const uint32_t* args, uint32_t out, const uint8_t* want,
                 uint32_t n, const LayerRegs& regs, uint32_t rngWant, bool rng) {
    const uint32_t esp = c->r[4];
    c->r[4] = esp - kCheckDrop;
    g_layerInCheck = true;
    guest_call(c, fn, 7, args, true);
    g_layerInCheck = false;
    c->r[4] = esp;
    ++g_layerChecked;
    char why[160] = "";
    for (uint32_t i = 0; i < n && !why[0]; ++i)
        if (g_mem[out + i] != want[i])
            snprintf(why, sizeof(why), "output byte %u: the game's %02x, the host's %02x", i, g_mem[out + i], want[i]);
    if (!why[0] && rng && RD32(0xC64C10) != rngWant)
        snprintf(why, sizeof(why), "the shake's state: the game's %08x, the host's %08x", RD32(0xC64C10), rngWant);
    const uint32_t r3[3] = {regs.eax, regs.ecx, regs.edx};
    for (int i = 0; i < 3 && !why[0]; ++i)
        if (c->r[i] != r3[i]) snprintf(why, sizeof(why), "r%d: the game's %08x, the host's %08x", i, c->r[i], r3[i]);
    for (int i = 0; i < 8 && !why[0]; ++i)
        for (int k = 0; k < 4; ++k) {
            const uint32_t w = k ? 0u : f_bits(regs.x[i]);
            if (c->x[i].u[X32(k)] != w) {
                snprintf(why, sizeof(why), "xmm%d lane %d: the game's %08x, the host's %08x", i, k, c->x[i].u[X32(k)],
                         w);
                break;
            }
        }
    if (why[0] && ++g_layerDiffer <= 20) recomp_log("sprite hook check: %s %s", what, why);
    if ((g_layerChecked & (g_layerChecked - 1)) == 0 && g_layerChecked >= 1024)
        recomp_log("sprite hook check: %llu layer quads compared, %llu differ", (unsigned long long)g_layerChecked,
                   (unsigned long long)g_layerDiffer);
}

// one step of the game's xorshift (its shift counts in globals; x86 masks a 32-bit shift's count to 5 bits)
uint32_t shake_step(uint32_t s) {
    const uint32_t a = (s >> (RD32(0xC64C14) & 31)) ^ s;
    const uint32_t b = (a << (RD32(0xC64C18) & 31)) ^ a;
    return (b >> (RD32(0xC64C1C) & 31)) ^ b;
}
// a step's value: the unsigned through a double, rounded to a float, times the scale, less the half, times the span
float shake_value(uint32_t s, float scale, float half, float span) {
    const double d = (double)(int32_t)s + RDD(0xBDA620 + 8 * (s >> 31));
    float f = (float)d;
    f = f * scale;
    f = f - half;
    return f * span;
}
}  // namespace

// F_40abb0(out, unused, frame, layer, v1, v2, sprite), ret 1Ch: out's eight corner floats and its byte 0x20
extern "C" int hle_layer_geometry(X86* c) {
    if (!g_spriteHooks || !g_layerHooks || g_layerInCheck || g_quadInCheck) return 0;
    const uint32_t esp = c->r[4];
    const uint32_t out = RD32(esp + 4), frame = RD32(esp + 12), layer = RD32(esp + 16), v1 = RD32(esp + 20),
                   v2 = RD32(esp + 24), sprite = RD32(esp + 28);
    // the game reads some inputs after its first writes: any overlap with the output, the game's code
    if (spans_meet(out, 0x21, frame, 0x20) || spans_meet(out, 0x21, layer + 0x32, 0x66) ||
        spans_meet(out, 0x21, v1, 8) || spans_meet(out, 0x21, v2, 8) || spans_meet(out, 0x21, sprite + 0x9C, 0x78) ||
        spans_meet(out, 0x21, 0xC64C10, 0x10) || spans_meet(out, 0x21, 0xCA87DD, 1))
        return 0;
    const uint32_t mask = RD32(0xBDA690);
    const uint8_t fx = RD8(sprite + 0x100);
    uint8_t fy = RD8(sprite + 0x101);
    if (RD8(0xCA87DD)) fy = fy == 0;
    const float spriteSy = RDF(sprite + 0xA0);                            // xmm5
    const float sx = RDF(frame + 0x18) * RDF(layer + 0x34);               // xmm6
    const float sy = RDF(frame + 0x1C) * RDF(layer + 0x38);               // xmm4
    const float fx0 = RDF(frame), fy0 = RDF(frame + 4);
    const float x1 = RDF(v1) / sx + fx0;
    const float xr = fx0 + RDF(frame + 8);
    const float y1 = RDF(v1 + 4) / sy + fy0;
    const float x2 = xr - RDF(v2) / sx;
    const float yb = fy0 + RDF(frame + 0xC);
    const float y2 = yb - RDF(v2 + 4) / sy;
    const float spriteSx = RDF(sprite + 0x9C);                            // xmm7
    float q[8] = {x1, y1, x2, y1, x1, y2, x2, y2};
    float xmm1 = y1, xmm3 = y2;
    const float sxf = RD8(layer + 0x32) ? flip_sign(sx, mask) : sx;
    const float sxs = fx ? flip_sign(spriteSx, mask) : spriteSx;
    if ((0.0f > sxs) != (0.0f > sxf)) {                                  // left and right swapped
        const float a0 = q[0], a4 = q[4], a5 = q[5];
        q[0] = x2;
        q[1] = q[3];
        q[2] = a0;
        q[3] = y1;
        q[4] = q[6];
        q[5] = q[7];
        q[7] = a5;
        q[6] = a4;
        xmm1 = a4;
        xmm3 = x2;
    }
    const float syf = RD8(layer + 0x33) ? flip_sign(sy, mask) : sy;
    const float sys = fy ? flip_sign(spriteSy, mask) : spriteSy;
    const bool down = 0.0f > syf;
    if ((0.0f > sys) != down) {                                          // top and bottom swapped
        for (int i = 0; i < 4; ++i) {
            const float t = q[i];
            q[i] = q[i + 4];
            q[i + 4] = t;
        }
    }
    const uint32_t flags = RD32(sprite + 0x110) | RD32(layer + 0x8C);
    const bool shake = (flags & 2) != 0;
    uint32_t s2 = 0, ecx = down ? 1u : 0u;
    float xmm2 = bits_f(mask), xmm4 = syf;
    if (shake) {
        const uint32_t s0 = RD32(0xC64C10);
        if (!s0) return 0;                                               // the game's error path
        const uint32_t s1 = shake_step(s0);
        if (!s1) return 0;
        s2 = shake_step(s1);
        const float w = q[2] - q[0], h = q[5] - q[1];
        const float scale = RDF(0xBD7A48), half = RDF(0xBD7D30);
        const float dy = shake_value(s1, scale, half, h);
        const float dx = shake_value(s2, scale, half, w);
        q[0] = dx + q[0];
        q[1] = dy + q[1];
        q[2] = dx + q[2];
        q[3] = dy + q[3];
        q[4] = dx + q[4];
        q[6] = dx + q[6];
        q[5] = dy + q[5];
        q[7] = dy + q[7];
        xmm1 = q[6];
        xmm2 = q[7];
        xmm3 = scale;
        xmm4 = half;
        ecx = RD32(0xC64C1C);
    }
    const float ox = RDF(layer + 0x90), oy = RDF(layer + 0x94);
    for (int i = 0; i < 8; i += 2) {
        q[i] = ox + q[i];
        q[i + 1] = oy + q[i + 1];
    }
    LayerRegs regs;
    regs.eax = out;
    regs.ecx = ecx;
    regs.edx = layer;
    regs.x[0] = q[7];
    regs.x[1] = xmm1;
    regs.x[2] = xmm2;
    regs.x[3] = xmm3;
    regs.x[4] = xmm4;
    regs.x[5] = sys;
    regs.x[6] = sxf;
    regs.x[7] = sxs;
    uint8_t bytes[0x21];
    put_floats(bytes, q, 8);
    bytes[0x20] = 1;
    if (g_quadCheck) {
        const uint32_t args[7] = {out, RD32(esp + 8), frame, layer, v1, v2, sprite};
        layer_check(c, "geometry", 0x40abb0, args, out, bytes, 0x21, regs, s2, shake);
    } else {
        memcpy(g_mem + out, bytes, 0x21);
        if (shake) WR32(0xC64C10, s2);
        layer_regs_set(c, regs);
    }
    c->r[4] = esp + 4 + 0x1C;
    return 1;
}

// F_40afb0(out, pos, frame, layer, a5, a6, sprite), ret 1Ch: out's quad (eight corner floats, four vertex colours)
extern "C" int hle_layer_quad(X86* c) {
    if (!g_spriteHooks || !g_layerHooks || g_layerInCheck || g_quadInCheck) return 0;
    const uint32_t esp = c->r[4];
    const uint32_t out = RD32(esp + 4), pos = RD32(esp + 8), frame = RD32(esp + 12), layer = RD32(esp + 16),
                   a5 = RD32(esp + 20), a6 = RD32(esp + 24), sprite = RD32(esp + 28);
    if (spans_meet(out, 0x70, frame, 0x60) || spans_meet(out, 0x70, layer + 0x32, 0x5E) ||
        spans_meet(out, 0x70, pos, 8) || spans_meet(out, 0x70, a5, 8) || spans_meet(out, 0x70, a6, 8) ||
        spans_meet(out, 0x70, sprite + 0x94, 0x80))
        return 0;
    const uint32_t mask = RD32(0xBDA690);
    const uint32_t fl = RD32(sprite + 0x110) | RD32(layer + 0x8C);
    const uint8_t fxs = RD8(sprite + 0x100);
    uint8_t fys = RD8(sprite + 0x101);
    if (RD8(0xCA87DD)) fys = fys == 0;
    const float lsx = RDF(layer + 0x34);
    float xmm2 = RDF(sprite + 0xA0), xmm4 = RDF(sprite + 0xA4), xmm3 = RDF(frame + 0x5C);
    float xmm7 = RDF(frame + 0x18), xmm6 = RDF(frame + 0x1C);
    xmm6 = xmm6 * RDF(layer + 0x38);
    xmm7 = xmm7 * lsx;
    float L0C = RDF(frame + 0x20), L10 = RDF(frame + 0x24);
    float xmm0 = RDF(frame + 0x10) + RDF(layer + 0x40);
    xmm3 = xmm3 + RDF(layer + 0x3C);
    xmm0 = xmm0 + RDF(sprite + 0x94);
    float L14 = xmm0;
    float L24 = RDF(frame + 0x14) + RDF(layer + 0x44);
    L24 = L24 + RDF(sprite + 0x98);
    xmm0 = RDF(sprite + 0x9C);
    if (fl & 8) {
        xmm2 = RDF(layer + 0x38);
        xmm0 = lsx * RDF(sprite + 0x9C);
        xmm2 = xmm2 * RDF(sprite + 0xA0);
        xmm7 = RDF(frame + 0x18);
        xmm6 = RDF(frame + 0x1C);
    }
    if (RD8(layer + 0x32)) xmm7 = flip_sign(xmm7, mask);
    if (fxs) xmm0 = flip_sign(xmm0, mask);
    if (0.0f > xmm0) {                                                   // the sprite's x scale negative
        xmm0 = flip_sign(xmm0, mask);
        xmm3 = flip_sign(xmm3, mask);
        xmm4 = flip_sign(xmm4, mask);
        L14 = flip_sign(L14, mask);
        L0C = RDF(frame + 8) - RDF(frame + 0x20);
    }
    const float L34 = xmm0;
    if (0.0f > xmm7) {                                                   // the layer's x scale negative
        L0C = RDF(frame + 8) - L0C;
        xmm7 = flip_sign(xmm7, mask);
    }
    if (RD8(layer + 0x33)) xmm6 = flip_sign(xmm6, mask);
    if (fys) xmm2 = flip_sign(xmm2, mask);
    float py, ybase;
    if (0.0f > xmm2) {                                                   // the sprite's y scale negative
        py = RDF(frame + 0xC) - RDF(frame + 0x24);
        xmm2 = flip_sign(xmm2, mask);
        xmm3 = flip_sign(xmm3, mask);
        xmm4 = flip_sign(xmm4, mask);
        L10 = py;
        ybase = flip_sign(L24, mask);
    } else {
        py = L10;
        ybase = L24;
    }
    const float L38 = xmm2, L1C = xmm3, L20 = xmm4;
    if (0.0f > xmm6) {                                                   // the layer's y scale negative
        py = RDF(frame + 0xC) - L10;
        xmm6 = flip_sign(xmm6, mask);
    }
    const float L2C = xmm7, L30 = xmm6;
    float gx = RDF(0xCAA738), gy = RDF(0xCAA73C);
    const uint32_t game = RD32(0xCA3638);
    if (game && RD8(0xC64C0C)) {
        gx = RDF(game + 0x26520);
        gy = RDF(game + 0x26524);
    }
    gx = gx + RDF(pos);
    gy = gy + RDF(pos + 4);
    float xmm5 = gx + L14;
    const float o1x = gx + RDF(sprite + 0x94), o1y = gy + RDF(sprite + 0x98);
    const float yo = gy + ybase;
    const float o2x = xmm5, o2y = yo;                                    // L24, L28 from here
    xmm5 = xmm5 - L0C;
    const float xmm4b = yo - py;
    // the vertex colour: F_a30b10(-1), each channel's 255 through a double, over the game's 255.0f
    const float chan = (float)((double)255 + RDD(0xBDA620)) / RDF(0xBD8550);
    const float y2 = (xmm4b + RDF(frame + 0xC)) - RDF(a6 + 4) / xmm6;
    const float a6x = RDF(a6) / xmm7;
    const float x2 = (xmm5 + RDF(frame + 8)) - a6x;
    const float y1 = RDF(a5 + 4) / xmm6 + xmm4b;
    const float x1 = RDF(a5) / xmm7 + xmm5;
    float q[8] = {x1, y1, x2, y1, x1, y2, x2, y2};
    corners_scale(q, o2x, o2y, L2C, L30);
    corners_scale(q, o1x, o1y, L34, L38);
    const float k = RDF(0xBD7AE4);
    corners_rotate(q, o2x, o2y, L1C * k);
    const float angle2 = L20 * k;
    corners_rotate(q, o1x, o1y, angle2);
    uint8_t bytes[0x70];
    put_floats(bytes, q, 8);
    const float colour[5] = {chan, chan, chan, chan, 0.0f};
    for (int v = 0; v < 4; ++v) put_floats(bytes + 0x20 + 0x14 * v, colour, 5);
    LayerRegs regs;
    regs.eax = out;
    regs.ecx = out;
    regs.x[0] = y2;
    regs.x[1] = x1;
    regs.x[2] = angle2;
    regs.x[3] = x2;
    regs.x[4] = xmm4b;
    regs.x[5] = xmm5;
    regs.x[6] = xmm6;
    regs.x[7] = xmm7;
    // edx: the second scale's scale pointer (F_40afb0's local at its frame + 0x34), as hle_quad_scale leaves it
    const uint32_t entry = g_quadCheck ? check_entry_esp(esp) : esp;
    regs.edx = (((entry - 4) & ~7u) - 0x50) + 0x34;
    if (g_quadCheck) {
        const uint32_t args[7] = {out, pos, frame, layer, a5, a6, sprite};
        layer_check(c, "quad", 0x40afb0, args, out, bytes, 0x70, regs, 0, false);
    } else {
        memcpy(g_mem + out, bytes, 0x70);
        layer_regs_set(c, regs);
    }
    c->r[4] = esp + 4 + 0x1C;
    return 1;
}


// ---- float helpers the gibs and Hush call thousands of times a frame
// After the Death card or Mama Mega! (twenty deaths at once) a frame calls F_45c310 ~5,000 times (a sprite's depth
// key: max(floor(x * 100 + 10030 + 0.5), 10000) as an unsigned) and the CRT's float-to-unsigned F_b18c80 as often; in
// Hush's fight the float sin and cos wrappers F_41ea60 and F_41ea80 run ~1,300 times a frame each. Translated, each
// is an x87 or SSE round trip through memory (a load right after its store, which the console's core stalls on) and
// an import's dispatch (floor, the CRT's SSE2 sin and cos), for a few float operations. Here: the same operations in
// the same order, and the same host sin, cos and floor the imports run (shims_crt.cpp), so the same bits; the
// registers as the game's code leaves them (eax; xmm0's lanes; ecx where it writes it). ISAAC360_MATH_HOOKS=0 runs
// the game's code; ISAAC360_MATH_HOOK_CHECK=1 runs both and compares (differences logged, the game's result kept).
namespace {
const bool g_mathHooks = !getenv("ISAAC360_MATH_HOOKS") || atoi(getenv("ISAAC360_MATH_HOOKS")) != 0;
const bool g_mathCheck = getenv("ISAAC360_MATH_HOOK_CHECK") && atoi(getenv("ISAAC360_MATH_HOOK_CHECK")) != 0;
bool g_mathInCheck = false;
uint64_t g_mathChecked = 0, g_mathDiffer = 0;

struct MathOut {
    uint32_t eax, ecx;
    uint32_t xmm0[4];
    bool ecxSet;
};

// the game's own function from here (its frame below this one), then its registers against the host's
void math_check(X86* c, const char* what, uint32_t fn, const MathOut& host) {
    const uint32_t esp = c->r[4];
    c->r[4] = esp - 64;
    g_mathInCheck = true;
    guest_call(c, fn, 0, 0, true);
    g_mathInCheck = false;
    ++g_mathChecked;
    bool same = c->r[0] == host.eax && (!host.ecxSet || c->r[1] == host.ecx);
    for (int i = 0; i < 4; ++i) same = same && c->x[0].u[i] == host.xmm0[i];
    if (!same && ++g_mathDiffer <= 20)
        recomp_log("math hook check: %s: the game's eax %08x xmm0 %08x %08x %08x %08x, the host's eax %08x xmm0 %08x %08x "
                   "%08x %08x", what, c->r[0], c->x[0].u[0], c->x[0].u[1], c->x[0].u[2], c->x[0].u[3], host.eax,
                   host.xmm0[0], host.xmm0[1], host.xmm0[2], host.xmm0[3]);
    if ((g_mathChecked & (g_mathChecked - 1)) == 0 && g_mathChecked >= 1024)
        recomp_log("math hook check: %llu calls compared, %llu differ", (unsigned long long)g_mathChecked,
                   (unsigned long long)g_mathDiffer);
    c->r[4] = esp + 4;                              // the return address
}

// F_b18c80's SSE2 path (the CPU level at 0xCA35EC below 6, which the emulated CPUID gives): xmm0's float, truncated,
// as an unsigned; out of range (or NaN), all ones (and ecx the indefinite integer of the NaN at 0xB45540)
uint32_t ftoui(float f, MathOut& out) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    const bool sign = (bits >> 31) != 0;
    const uint32_t twice = bits << 1;
    if (sign ? twice < 0x7F000000u : twice < 0x9E000000u) return (uint32_t)(int32_t)f;
    if (!sign && twice < 0x9F000000u) return (twice << 7) | 0x80000000u;
    out.ecx = 0x80000000u;                          // cvttss2si of a NaN
    out.ecxSet = true;
    return 0xFFFFFFFFu;
}

bool cpu_level_ok() { return RD32(0xCA35EC) < 6; }
}  // namespace

// F_b18c80 (the CRT's float to unsigned: xmm0's first float; eax; ret)
extern "C" int hle_ftoui(X86* c) {
    if (!g_mathHooks || g_mathInCheck || !cpu_level_ok()) return 0;
    MathOut out = MathOut();
    out.eax = ftoui(c->x[0].f[X32(0)], out);
    for (int i = 0; i < 4; ++i) out.xmm0[i] = c->x[0].u[i];
    if (g_mathCheck) {
        math_check(c, "ftoui", 0xb18c80, out);
        return 1;
    }
    c->r[0] = out.eax;
    if (out.ecxSet) c->r[1] = out.ecx;
    c->r[4] += 4;
    return 1;
}

// F_45c310 (a sprite's depth key: xmm0's first float; eax; ret): x * 100 + 10030 + 0.5 in floats, floored as a double
// and stored as a float (exact: a float's floor is a float), at least 10000 (maxss), then F_b18c80. xmm0 ends as that
// float with its upper lanes zero (it came back from memory with movss). The image's four constants are read once
// (each guest read is a byte-reversed load through memory on the console) and the floor is x86.h's, in float
// registers (libm's is a software call there), bit for bit the same.
static uint32_t depth_key_value(float x, X86Xmm& v, MathOut& out) {
    static const float k100 = RDF(0xBD8438), k10030 = RDF(0xBD86A8), kHalf = RDF(0xBD7D30), kLeast = RDF(0xBD86A4);
    x = x * k100;
    x = x + k10030;
    x = x + kHalf;
    const float floored = (float)x86_floor((double)x);
    const float key = floored > kLeast ? floored : kLeast;  // maxss: the second operand unless the first is greater
    memset(&v, 0, sizeof(v));
    v.f[X32(0)] = key;
    for (int i = 0; i < 4; ++i) out.xmm0[i] = v.u[i];
    return ftoui(key, out);
}

// F_425d00, new in v1.9.7.22 (this ecx, an item's number, its configuration; ret 8): every item configuration lookup
// asks it for the Christmas daily's version of the item, up to 7,500 times a frame of a crowded room. While the event
// is off (this+0x120, F_425ab0 sets it) it answers the configuration it was given; the game's code sets up an exception
// frame first. The event's own days run the game's.
extern "C" int hle_seasonal_item(X86* c) {
    if (RD8(c->r[1] + 0x120)) return 0;
    c->r[0] = RD32(c->r[4] + 8);
    c->r[4] += 12;
    return 1;
}
extern "C" int hle_depth_key(X86* c) {
    if (!g_mathHooks || g_mathInCheck || !cpu_level_ok()) return 0;
    MathOut out = MathOut();
    X86Xmm v;
    out.eax = depth_key_value(c->x[0].f[X32(0)], v, out);
    if (g_mathCheck) {
        math_check(c, "depth key", 0x45c310, out);
        return 1;
    }
    c->x[0] = v;
    c->r[0] = out.eax;
    if (out.ecxSet) c->r[1] = out.ecx;
    c->r[4] += 4;
    return 1;
}

// F_41ea60 and F_41ea80 (sin and cos of xmm0's first float; ret): to a double in xmm0's low half, the CRT's SSE2 sin
// or cos on it (the host's, as shims_crt.cpp's LIBM1), the result's float into the first lane (its double's high half
// stays in the second, as cvtsd2ss leaves it)
static int trig_wrap(X86* c, bool isSin, uint32_t fn) {
    if (!g_mathHooks || g_mathInCheck) return 0;
    X86Xmm v = c->x[0];
    v.d[0] = (double)v.f[X32(0)];
    v.d[0] = isSin ? sin(v.d[0]) : cos(v.d[0]);
    v.f[X32(0)] = (float)v.d[0];
    MathOut out = MathOut();
    out.eax = c->r[0];
    for (int i = 0; i < 4; ++i) out.xmm0[i] = v.u[i];
    if (g_mathCheck) {
        math_check(c, isSin ? "sin" : "cos", fn, out);
        return 1;
    }
    c->x[0] = v;
    c->r[4] += 4;
    return 1;
}
extern "C" int hle_sin_wrap(X86* c) { return trig_wrap(c, true, 0x41ea60); }
extern "C" int hle_cos_wrap(X86* c) { return trig_wrap(c, false, 0x41ea80); }

// ---- the render order: an entity's depth, and its insertion
// F_419a30 adds an entity to the room's lists, among them the render list (+0x54, its count +0x5C), kept in depth
// order: it walks the list to the first entity whose depth is at least the new one's (unsigned), calling the depth
// (virtual slot 13, +0x34: F_6bcb10 in every entity class's table found) of both the list's entity and the new one at
// each step. A mass death (Mama Mega!, the Death card) adds hundreds of gibs, blood and effects in a frame: a PC blast
// frame made ~90,000 such calls, and console boot 68's blast frames ran 199-227 ms, 120-131 of them in the game's own
// count of entity spawns; tears in crowded rooms go the same way. Here F_6bcb10 is the same integer and float
// operations (its float path F_45c310's, as hle_depth_key), with the registers its code leaves; F_419a30 the same list
// operations, the walk computing the depth in place for an entity whose slot 13 is F_6bcb10 (any other through the
// game's code), and the calls it makes (the other list's add, the two counters' virtual methods, the overflow logs,
// F_41ca60) through the game's code. ISAAC360_RENDER_LIST_HOOKS=0 runs the game's code; ISAAC360_RENDER_LIST_CHECK=1
// runs both: F_6bcb10's eax, ecx, edx and xmm0 compared; F_419a30's insertion index and the list's new size compared.
namespace {
const bool g_listHooks = !getenv("ISAAC360_RENDER_LIST_HOOKS") || atoi(getenv("ISAAC360_RENDER_LIST_HOOKS")) != 0;
const bool g_listCheck = getenv("ISAAC360_RENDER_LIST_CHECK") && atoi(getenv("ISAAC360_RENDER_LIST_CHECK")) != 0;
bool g_listInCheck = false;
uint64_t g_depthChecked = 0, g_depthDiffer = 0, g_addChecked = 0, g_addDiffer = 0;
const uint32_t kEntityDepth = 0x6bcb10, kListAdd = 0x419a30;

struct DepthOut {
    uint32_t eax, ecx, edx;
    bool edxSet, xmmSet;
    X86Xmm xmm0;
};

// F_6bcb10's four ways (by the entity's +0x35C: 0, 1, else by the room's type)
void entity_depth(uint32_t e, DepthOut& o) {
    const uint32_t kind = RD32(e + 0x35C), idx = RD32(e + 0x20) & 0x3FFu, base = RD32(e + 0x354);
    if (kind == 0) {
        const uint32_t sum = base + 0x64u + idx;
        o.ecx = (int32_t)sum < 0x1387 ? sum : 0x1387u;                  // cmovl
        o.eax = (int32_t)o.ecx > 0 ? o.ecx : 0u;                        // test ecx,ecx; cmovg
        o.edx = idx;
        o.edxSet = true;
        return;
    }
    if (kind == 1) {
        const uint32_t sum = base + 0x13ECu + idx;
        o.ecx = (int32_t)sum < 0x270F ? sum : 0x270Fu;
        o.eax = (int32_t)o.ecx > 0x1388 ? o.ecx : 0x1388u;
        return;
    }
    if (RD32(RD32(RD32(0xCA3638u) + 0x18300u) + 8) == 0x10) {
        o.ecx = idx + (base + 0x272Eu);
        o.eax = (int32_t)o.ecx > 0x2710 ? o.ecx : 0x2710u;
        return;
    }
    MathOut mo = MathOut();
    const uint32_t key = depth_key_value(RDF(e + 0x358) + RDF(e + 0x340), o.xmm0, mo);
    o.xmmSet = true;
    o.ecx = base + key;
    o.eax = (int32_t)o.ecx > 0x2710 ? o.ecx : 0x2710u;
}

void depth_apply(X86* c, const DepthOut& o) {
    c->r[0] = o.eax;
    c->r[1] = o.ecx;
    if (o.edxSet) c->r[2] = o.edx;
    if (o.xmmSet) c->x[0] = o.xmm0;
}

// an entity's depth from the game's slot 13, in place when it is F_6bcb10; the registers as that call leaves them
uint32_t depth_of(X86* c, uint32_t e, DepthOut* last) {
    const uint32_t fn = RD32(RD32(e) + 0x34);
    if (fn == kEntityDepth && !g_listInCheck) {
        DepthOut o = DepthOut();
        entity_depth(e, o);
        depth_apply(c, o);
        if (last && o.xmmSet) *last = o;
        return o.eax;
    }
    c->r[1] = e;
    return guest_call(c, fn, 0, 0, true);
}

// the walk of F_419a30: the first index whose entity's depth is at least the new one's (unsigned), or the count
uint32_t list_walk(X86* c, uint32_t list, uint32_t e) {
    uint32_t i = 0;
    while (i < RD32(list + 0x5C)) {
        const uint32_t there = depth_of(c, RD32(RD32(list + 0x54) + 4 * i), 0);
        if (depth_of(c, e, 0) <= there) break;
        ++i;
    }
    return i;
}

// F_a32880(16, text): the game's log line of an overfull list (it goes on and writes past the end, as here)
void list_overfull(X86* c, uint32_t text) {
    const uint32_t args[2] = {0x10, text};
    guest_call(c, 0xa32880, 2, args, false);
}

// a plain append to one of the lists (data at +at, its capacity at +at+4, count at +at+8)
void list_append(X86* c, uint32_t list, uint32_t at, uint32_t e) {
    if (RD32(list + at + 8) + 1 > RD32(list + at + 4)) list_overfull(c, 0xB467F0);
    const uint32_t n = RD32(list + at + 8);
    WR32(RD32(list + at) + 4 * n, e);
    WR32(list + at + 8, n + 1);
}
}  // namespace

// F_6bcb10 (this ecx: an entity; eax; ret)
extern "C" int hle_entity_depth(X86* c) {
    if (!g_listHooks || g_listInCheck || !cpu_level_ok()) return 0;
    DepthOut o = DepthOut();
    entity_depth(c->r[1], o);
    if (g_listCheck) {
        const uint32_t esp = c->r[4], edx = c->r[2];
        const X86Xmm x0 = c->x[0];
        c->r[4] = esp - 64;
        g_listInCheck = true;
        guest_call(c, kEntityDepth, 0, 0, true);
        g_listInCheck = false;
        ++g_depthChecked;
        const uint32_t wantEdx = o.edxSet ? o.edx : edx;
        const X86Xmm& wantX = o.xmmSet ? o.xmm0 : x0;
        if ((c->r[0] != o.eax || c->r[1] != o.ecx || c->r[2] != wantEdx || memcmp(&c->x[0], &wantX, sizeof(X86Xmm))) &&
            ++g_depthDiffer <= 20)
            recomp_log("render list check: depth of %08x: the game's eax %08x ecx %08x edx %08x, the host's %08x %08x %08x",
                       c->r[1], c->r[0], c->r[1], c->r[2], o.eax, o.ecx, wantEdx);
        if ((g_depthChecked & (g_depthChecked - 1)) == 0 && g_depthChecked >= 1024)
            recomp_log("render list check: %llu depths compared, %llu differ", (unsigned long long)g_depthChecked,
                       (unsigned long long)g_depthDiffer);
        c->r[4] = esp + 4;
        return 1;
    }
    depth_apply(c, o);
    c->r[4] += 4;
    return 1;
}

// F_419a30 (this ecx: the room's entity lists; the entity; ret 4)
extern "C" int hle_entity_list_add(X86* c) {
    if (!g_listHooks || g_listInCheck || !cpu_level_ok()) return 0;
    const uint32_t list = c->r[1], esp = c->r[4], e = RD32(esp + 4);
    if (g_listCheck) {
        // the walk as the host makes it, then the game's whole function, then where the entity went
        const bool walks = RD8(e + 0x170) == 0;
        const uint32_t before = RD32(list + 0x5C);
        const uint32_t want = walks ? list_walk(c, list, e) : 0;
        c->r[1] = list;
        g_listInCheck = true;
        guest_call(c, kListAdd, 1, &e, true);
        g_listInCheck = false;
        if (walks) {
            ++g_addChecked;
            const uint32_t n = RD32(list + 0x5C), data = RD32(list + 0x54);
            uint32_t at = n;
            for (uint32_t i = 0; i < n && at == n; ++i)
                if (RD32(data + 4 * i) == e) at = i;
            if ((at != want || n != before + 1) && ++g_addDiffer <= 20)
                recomp_log("render list check: entity %08x went in at %u of %u, the host's walk said %u of %u", e, at, n,
                           want, before + 1);
            if ((g_addChecked & (g_addChecked - 1)) == 0 && g_addChecked >= 256)
                recomp_log("render list check: %llu insertions compared, %llu differ", (unsigned long long)g_addChecked,
                           (unsigned long long)g_addDiffer);
        }
        c->r[4] = esp + 8;
        return 1;
    }
    if (RD8(e + 0x170)) {
        c->r[1] = list + 0x40;                          // the entity's other list (F_418bf0), then the end
        guest_call(c, 0x418bf0, 1, &e, true);
    } else {
        const uint32_t type = RD32(e + 0x28);
        if (type == 1 || type == 3 || (type == 8 && RD32(e + 0x30) == 0)) {
            list_append(c, list, 0x34, e);
        } else {
            c->r[1] = list + 0x20;
            guest_call(c, 0x418bb0, 1, &e, true);
        }
        c->r[1] = e;                                    // two counters' virtual methods
        if (guest_call(c, RD32(RD32(e) + 0x48), 0, 0, true) & 0xff) {
            if (RD32(e + 0x28) != 0x362) {
                WR32(list + 0xA8, RD32(list + 0xA8) + 1);
                c->r[1] = e;
                if (guest_call(c, RD32(RD32(e) + 0x4C), 0, 0, true) & 0xff) WR32(list + 0xB0, RD32(list + 0xB0) + 1);
            }
        }
        WR8(e + 0x170, 1);
        // the render list, in depth order: the walk, then the tail moved up one
        DepthOut last = DepthOut();
        uint32_t i = 0;
        while (i < RD32(list + 0x5C)) {
            const uint32_t there = depth_of(c, RD32(RD32(list + 0x54) + 4 * i), &last);
            if (depth_of(c, e, &last) <= there) break;
            ++i;
        }
        WR32(esp + 4, i);                               // the game keeps the index in its argument's slot
        uint32_t n = RD32(list + 0x5C);
        if (n + 1 > RD32(list + 0x58)) {
            list_overfull(c, 0xB46834);
            n = RD32(list + 0x5C);
        }
        if (n < i) {
            list_overfull(c, 0xB46858);
            n = RD32(list + 0x5C);
        }
        for (; n > i; --n) {
            const uint32_t data = RD32(list + 0x54);
            WR32(data + 4 * n, RD32(data + 4 * (n - 1)));
        }
        WR32(RD32(list + 0x54) + 4 * i, e);
        WR32(list + 0x5C, RD32(list + 0x5C) + 1);
        if (RD32(e + 0x28) == 3 && RD32(e + 0x2C) == 0xCE) list_append(c, list, 0x94, e);
        if (last.xmmSet) c->x[0] = last.xmm0;          // xmm0 as the last depth the game's walk computed left it
    }
    if (!(RD32(e + 0x168) & 8)) list_append(c, list, 0x44, e);
    const uint32_t args[3] = {RD32(e + 0x28), RD32(e + 0x2C), RD32(e + 0x30)};
    c->r[1] = list;
    guest_call(c, 0x41ca60, 3, args, true);
    c->r[4] = esp + 8;
    return 1;
}

// ---- the sprite batch's vertices (F_a8f180)
// Each sprite drawn (~1,950 a frame in Trisagion, ~700 in a crowded Downpour room) goes through F_a8f180 with its
// layer quads (0x70 bytes: four corners, four colours of five floats) and their texture coordinates (36 bytes: four
// pairs and a "in texels" flag): it copies both into two vectors it allocates, drops quads off the screen (F_a32070,
// when the display's flag 2 is set) or nearly transparent (alpha sum under 0.001), turns texels into the texture's
// [0, 1] and scales them, snaps axis-aligned quads to the display's pixels (flag 0x10), premultiplies the colours'
// alpha (flag 4), then asks the batch for room and writes each corner by the vertex format (position with the origin
// and the running depth, which steps down 0.01 a quad; colour; texture coordinates), and frees the vectors. Console
// boot 68: 12.5% of Trisagion's samples in its own code, ~6 us a call. Here the same operations in the same order on
// host copies, the batch's allocator, the display's size getters and the logs through the game's code.
// ISAAC360_BATCH_HOOKS=0 runs the game's code; ISAAC360_BATCH_CHECK=1 runs both: the written vertex bytes, the depth,
// the arguments' slots and the result compared.
namespace {
const bool g_batchHooks = !getenv("ISAAC360_BATCH_HOOKS") || atoi(getenv("ISAAC360_BATCH_HOOKS")) != 0;
const bool g_batchCheck = getenv("ISAAC360_BATCH_CHECK") && atoi(getenv("ISAAC360_BATCH_CHECK")) != 0;
bool g_batchInCheck = false;
uint64_t g_batchChecked = 0, g_batchDiffer = 0;
const uint32_t kBatch = 0xa8f180, kDisplay = 0xCA8990, kTarget = 0xCA89F8, kFlags = 0xCA8994, kDepth = 0xCA89AC;

inline float fbits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
inline uint32_t bitsf(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
inline float u2f(uint32_t v) { return (float)(double)v; }     // MSVC's cvtdq2pd, the 2^32 fix-up, cvtpd2ps
inline float ss_min(float a, float b) { return a < b ? a : b; }   // minss a, b
inline float ss_max(float a, float b) { return a > b ? a : b; }   // maxss a, b

// the display's width and height as F_a32070 and the batch read them: the target's, or the display's own
void display_size(float& w, float& h) {
    const uint32_t target = RD32(kTarget), flags = RD32(kFlags);
    const bool own = target && !(flags & 0x20);
    w = own ? u2f(RD32(target + 0x10)) : RDF(0xCA8A2C);
    h = own ? u2f(RD32(target + 0x14)) : RDF(0xCA8A30);
}

// F_a32070: a quad's box against the display (its corners as words)
bool quad_on_screen(const uint32_t* q, float w, float h) {
    const float zero = RDF(0xBD7A3C);
    float mx = ss_max(fbits(q[0]), zero), mn = ss_min(fbits(q[0]), w);
    for (int k = 1; k < 4; ++k) {
        mx = ss_max(fbits(q[2 * k]), mx);
        mn = ss_min(fbits(q[2 * k]), mn);
    }
    float ymn = ss_min(fbits(q[1]), h), ymx = ss_max(fbits(q[1]), 0.0f);
    for (int k = 1; k < 4; ++k) {
        ymn = ss_min(fbits(q[2 * k + 1]), ymn);
        ymx = ss_max(fbits(q[2 * k + 1]), ymx);
    }
    return !(mn >= w) && !(0.0f >= mx) && !(ymn >= h) && !(0.0f >= ymx);   // comiss, jae
}

uint32_t attr_size(uint32_t type) {
    static const uint32_t sizes[8] = {4, 8, 12, 16, 12, 16, 8, 4};
    return type - 1 < 8 ? sizes[type - 1] : 0;
}

struct BatchQuad {
    uint32_t q[28];         // the quad's copy (0x70 bytes)
    uint32_t uv[9];         // its texture coordinates' copy (36 bytes)
};

// the vertices: written to the batch's buffer, or (check) into an image with a mask of the bytes written
struct BatchWrite {
    uint32_t buffer;        // guest buffer (0 for the image)
    std::vector<uint8_t>* image;
    std::vector<uint8_t>* mask;
    void word(uint32_t at, uint32_t v) {
        if (buffer) {
            WR32(buffer + at, v);
            return;
        }
        for (int i = 0; i < 4; ++i) {
            (*image)[at + i] = (uint8_t)(v >> (8 * i));             // little-endian, as the guest's memory
            (*mask)[at + i] = 1;
        }
    }
};

struct BatchResult {
    uint32_t n, stride;
    float depth;            // the running depth after the last quad
    std::vector<uint8_t> image, mask;
};

// F_a8f180's work; check: into result's image, nothing written to the game's memory
uint32_t sprite_batch(X86* c, uint32_t self, uint32_t uvs, uint32_t quads, uint32_t count, bool check,
                      BatchResult* result) {
    const uint32_t flags = RD32(kFlags);
    float scale = 0.0f;
    if (flags & 0x10) {                                 // the display's size over the target's, the smaller
        uint32_t target = RD32(kTarget), wpx;
        if (target) {
            wpx = RD32(target + 0x10);
        } else {
            c->r[1] = kDisplay;
            wpx = guest_call(c, RD32(RD32(kDisplay) + 0x30), 0, 0, true);
            target = RD32(kTarget);
        }
        const float tw = target && !(RD32(kFlags) & 0x20) ? u2f(RD32(target + 0x10)) : RDF(0xCA8A2C);
        const float sx = u2f(wpx) / tw;
        uint32_t hpx;
        if (target) {
            hpx = RD32(target + 0x14);
        } else {
            c->r[1] = kDisplay;
            hpx = guest_call(c, RD32(RD32(kDisplay) + 0x34), 0, 0, true);
            target = RD32(kTarget);
        }
        const float th = target && !(RD32(kFlags) & 0x20) ? u2f(RD32(target + 0x14)) : RDF(0xCA8A30);
        scale = ss_min(sx, u2f(hpx) / th);
    }
    float sw, sh;
    if (flags & 2) display_size(sw, sh);
    const float alphaLeast = RDF(0xBD7A78);
    static std::vector<BatchQuad> kept;                 // the main thread's (the game draws there alone)
    kept.clear();
    for (uint32_t k = 0; k < count; ++k) {
        BatchQuad b;
        const uint32_t qa = quads + 0x70 * k, ua = uvs + 0x24 * k;
        for (int i = 0; i < 28; ++i) b.q[i] = RD32(qa + 4 * i);
        if ((flags & 2) && !quad_on_screen(b.q, sw, sh)) continue;
        const float alphas = ((fbits(b.q[0x40 / 4]) + fbits(b.q[0x2C / 4])) + fbits(b.q[0x54 / 4])) + fbits(b.q[0x68 / 4]);
        if (alphaLeast > alphas) continue;
        for (int i = 0; i < 9; ++i) b.uv[i] = RD32(ua + 4 * i);
        const uint32_t tex = RD32(self + 8);
        if (tex) {
            if (b.uv[8] & 0xff) {                        // the flag byte at +0x20: texels, made [0, 1]
                const float w = u2f(RD32(tex + 0x10)), h = u2f(RD32(tex + 0x14));
                b.uv[8] &= ~0xffu;
                for (int i = 0; i < 8; ++i) b.uv[i] = bitsf(fbits(b.uv[i]) / (i & 1 ? h : w));
            }
            const float su = RDF(tex + 0x20), sv = RDF(tex + 0x24);
            for (int i = 0; i < 8; ++i) b.uv[i] = bitsf((i & 1 ? sv : su) * fbits(b.uv[i]));
            if ((flags & 0x10) && !(RD32(tex + 0x30) && RD32(tex + 0x34))) {
                const float x0 = fbits(b.q[0]);
                if (x0 == fbits(b.q[4])) {               // ucomiss x0, x2 equal: the quad snapped to pixels
                    // roundf of the corner times the scale, divided by it in the x87's double precision
                    const float rx0 = (float)((double)x86_roundf(x0 * scale) / (double)scale);
                    b.q[4] = b.q[0] = bitsf(rx0);
                    const float ry0 = (float)((double)x86_roundf(scale * fbits(b.q[1])) / (double)scale);
                    b.q[3] = b.q[1] = bitsf(ry0);
                    const float rx3 = (float)((double)x86_roundf(scale * fbits(b.q[6])) / (double)scale);
                    b.q[6] = b.q[2] = bitsf(rx3);
                    const float ry3 = (float)((double)x86_roundf(scale * fbits(b.q[7])) / (double)scale);
                    b.q[7] = b.q[5] = bitsf(ry3);
                }                                       // else eight roundf calls whose results are dropped
            }
        }
        if (flags & 4) {                                // premultiplied alpha, each corner's colour
            for (int k2 = 0; k2 < 4; ++k2) {
                uint32_t* col = &b.q[(0x20 + 0x14 * k2) / 4];
                const float a = fbits(col[3]);
                col[0] = bitsf(a * fbits(col[0]));
                col[1] = bitsf(a * fbits(col[1]));
                col[2] = bitsf(a * fbits(col[2]));
                col[4] = 0;
            }
        }
        kept.push_back(b);
    }
    if (!check && count) {                              // the arguments' slots as the game's loop leaves them
        WR32(c->r[4] + 4, uvs + 0x24 * count);
        WR32(c->r[4] + 8, quads + 0x70 * count);
        WR32(c->r[4] + 12, 0);
    }
    const uint32_t n = (uint32_t)kept.size();
    if (result) {
        result->n = n;
        result->depth = RDF(kDepth);
    }
    if (!n) return 0;
    uint32_t fmt = RD32(self + 0x24), stride = 0;
    for (uint32_t a = 0; a < RD32(fmt + 0x10); ++a) {
        const uint32_t size = attr_size(RD32(RD32(fmt + 0x0C) + 8 * a + 4));
        if (!size && !check) {
            const uint32_t args[2] = {0x10, 0xBB01C8};
            guest_call(c, 0xa32880, 2, args, false);
        }
        stride += size;
    }
    BatchWrite out;
    out.buffer = 0;
    if (check) {
        result->stride = stride;
        result->image.assign((size_t)n * 4 * stride, 0);
        result->mask.assign((size_t)n * 4 * stride, 0);
        out.image = &result->image;
        out.mask = &result->mask;
    } else {
        const uint32_t bytes = n * stride * 4;
        c->r[1] = self + 0x34;
        out.buffer = guest_call(c, RD32(RD32(self + 0x34) + 8), 1, &bytes, true);
    }
    const uint32_t target = RD32(kTarget);
    const uint8_t fl = (uint8_t)RD32(kFlags);
    const uint32_t origin = (!target && !(fl & 0x40)) ? 0xCAA738u : (!target || (fl & 0x80)) ? 0xCA8A34u : 0xCAA738u;
    const float ox = RDF(origin), oy = RDF(origin + 4);
    float depth = RDF(kDepth);
    const float step = RDF(0xBD7AC4);
    for (uint32_t j = 0; j < n; ++j) {
        const BatchQuad& b = kept[j];
        uint32_t at = j * 4 * stride;
        fmt = RD32(self + 0x24);
        for (uint32_t a = 0; a < RD32(fmt + 0x10); ++a) {
            const uint32_t type = RD32(RD32(fmt + 0x0C) + 8 * a + 4);
            if (type == 5) {                             // position: the origin plus the corner, the running depth
                for (uint32_t k = 0; k < 4; ++k) {
                    out.word(at + k * stride, bitsf(ox + fbits(b.q[2 * k])));
                    out.word(at + k * stride + 4, bitsf(oy + fbits(b.q[2 * k + 1])));
                    out.word(at + k * stride + 8, bitsf(depth));
                }
            } else if (type == 6) {                      // colour
                for (uint32_t k = 0; k < 4; ++k)
                    for (int i = 0; i < 4; ++i) out.word(at + k * stride + 4 * i, b.q[(0x20 + 0x14 * k) / 4 + i]);
            } else if (type == 7) {                      // texture coordinates
                for (uint32_t k = 0; k < 4; ++k) {
                    out.word(at + k * stride, b.uv[2 * k]);
                    out.word(at + k * stride + 4, b.uv[2 * k + 1]);
                }
            }
            const uint32_t size = attr_size(type);
            if (!size && !check) {
                const uint32_t args[2] = {0x10, 0xBB01C8};
                guest_call(c, 0xa32880, 2, args, false);
            }
            at += size;
        }
        depth = depth - step;
        if (!check) WRF(kDepth, depth);
    }
    if (result) result->depth = depth;
    return out.buffer;
}
}  // namespace

// F_a8f180 (this ecx; the texture coordinates, the quads, their count, a word; ret 0x10)
extern "C" int hle_sprite_batch(X86* c) {
    static int busy = 0;                                // a batch inside the allocator's work: the game's code
    if (!g_batchHooks || g_batchInCheck || busy) return 0;
    struct Busy {
        Busy() { ++busy; }
        ~Busy() { --busy; }
    } guard;
    const uint32_t self = c->r[1], esp = c->r[4];
    const uint32_t uvs = RD32(esp + 4), quads = RD32(esp + 8), count = RD32(esp + 12);
    const uint32_t seh = c->fs_base ? RD32(c->fs_base) : 0;
    if (g_batchCheck) {
        BatchResult want;
        sprite_batch(c, self, uvs, quads, count, true, &want);
        const uint32_t args[4] = {uvs, quads, count, RD32(esp + 16)};
        c->r[1] = self;
        g_batchInCheck = true;
        const uint32_t buffer = guest_call(c, kBatch, 4, args, true);
        g_batchInCheck = false;
        ++g_batchChecked;
        bool same = (buffer != 0) == (want.n != 0) && bitsf(RDF(kDepth)) == bitsf(want.depth);
        for (size_t i = 0; same && buffer && i < want.image.size(); ++i)
            if (want.mask[i] && RD8(buffer + (uint32_t)i) != want.image[i]) same = false;
        if (!same && ++g_batchDiffer <= 20)
            recomp_log("batch check: %u quads (%u kept, stride %u): the game's buffer %08x depth %08x, the host's depth %08x",
                       count, want.n, want.stride, buffer, bitsf(RDF(kDepth)), bitsf(want.depth));
        if ((g_batchChecked & (g_batchChecked - 1)) == 0 && g_batchChecked >= 1024)
            recomp_log("batch check: %llu batches compared, %llu differ", (unsigned long long)g_batchChecked,
                       (unsigned long long)g_batchDiffer);
        c->r[4] = esp + 4 + 0x10;
        return 1;
    }
    c->r[0] = sprite_batch(c, self, uvs, quads, count, false, 0);
    c->r[1] = seh;                                      // the game's leaves its exception frame's link in ecx
    c->r[4] = esp + 4 + 0x10;
    return 1;
}
