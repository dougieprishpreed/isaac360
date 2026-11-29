/* (From Cuphead360's console/xsdk/big_alloc.c, written for Spire360.)
 * Big blocks (64 KB and up: the archive readers' cached blocks, which come
 * and go, a texture's pixels, a sound effect's samples)
 * from the kernel's pages instead of newlib's heap, each given back whole
 * when freed. xsdk's sbrk returns only the heap's top, so a 10 MB block
 * freed between smaller live ones stayed the heap's: a console session's
 * heap held 139 MB with 97 in use (each shop's 10 MB backdrop took more),
 * and the GPU's memory ran out (a texture made again and again after a
 * save and quit). The link wraps malloc, free, realloc and calloc, and
 * newlib's _free_r and _realloc_r (CMakeLists.txt): newlib frees some
 * blocks the caller's malloc made through those (setvbuf's buffer, freed by
 * fclose), and a 64 KB setvbuf buffer from the kernel's pages given to
 * newlib's free read the heap's bookkeeping before the region and froze the
 * console (boot 13). A block this file did not make goes to newlib's free.
 * Without the kernel's pages (address space gone) a big block comes from the
 * heap as before. */
#include <reent.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <xsdk/kernel.h>

void* __real_malloc(size_t n);
void __real_free(void* p);
void __real__free_r(struct _reent* r, void* p);
void* __real__realloc_r(struct _reent* r, void* p, size_t n);
void* __real_realloc(void* p, size_t n);
void* __real_calloc(size_t n, size_t size);

/* the live big blocks by address: open addressing with linear probing, the
   kernel's regions starting on 64 KB boundaries */
/* isaac360: 64 KB, the archive readers' block size; at 256 KB their blocks and
   the smaller textures' pixels came from newlib's heap, and the menu's host
   heap stood at 116 MB in boot 12 against 53 MB in boot 11 */
enum { BIG = 64 * 1024, SLOTS = 4096, MAX_BIG = SLOTS * 3 / 4 };

static struct {
    void* p;
    size_t n;
} g_big[SLOTS];
static int g_count;
static volatile int g_lock;
/* the span of every big block made so far (never shrinks): a pointer out of
 * it is newlib's, without the lock */
static volatile uintptr_t g_lo = UINTPTR_MAX, g_hi = 0;
static volatile size_t g_bytes;

static unsigned slot_of(const void* p) { return (unsigned)(((uintptr_t)p >> 16) * 2654435761u) & (SLOTS - 1); }

static void lock(void) {
    while (__sync_lock_test_and_set(&g_lock, 1))
        while (g_lock) {
        }
}

static void unlock(void) { __sync_lock_release(&g_lock); }

static void* pages(size_t n) {
    void* p = NULL;
    uint32_t size = (uint32_t)n;
    if (n > 0x7FFFFFFFu || !NT_SUCCESS(NtAllocateVirtualMemory(&p, &size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 0)))
        return NULL;
    lock();
    if (g_count == MAX_BIG) {
        unlock();
        uint32_t none = 0;
        NtFreeVirtualMemory(&p, &none, MEM_RELEASE, 0);
        return NULL;
    }
    unsigned i = slot_of(p);
    while (g_big[i].p) i = (i + 1) & (SLOTS - 1);
    g_big[i].p = p;
    g_big[i].n = n;
    ++g_count;
    g_bytes += n;
    if ((uintptr_t)p < g_lo) g_lo = (uintptr_t)p;
    if ((uintptr_t)p + n > g_hi) g_hi = (uintptr_t)p + n;
    unlock();
    return p;
}

/* the big block at p (its size in *n), taken out of the table if take; a
   pointer off a 64 KB boundary is newlib's without the lock */
static int big_block(void* p, size_t* n, int take) {
    if (!p || ((uintptr_t)p & 0xFFFF) || (uintptr_t)p < g_lo || (uintptr_t)p >= g_hi) return 0;
    int found = 0;
    lock();
    unsigned i = slot_of(p);
    while (g_big[i].p && g_big[i].p != p) i = (i + 1) & (SLOTS - 1);
    if (g_big[i].p) {
        *n = g_big[i].n;
        found = 1;
        if (take) {
            g_bytes -= g_big[i].n;
            --g_count;
            /* backward shift: the blocks after it in its run move up if their home allows */
            unsigned hole = i, j = i;
            for (;;) {
                j = (j + 1) & (SLOTS - 1);
                if (!g_big[j].p) break;
                unsigned home = slot_of(g_big[j].p);
                if (((j - home) & (SLOTS - 1)) >= ((j - hole) & (SLOTS - 1))) {
                    g_big[hole] = g_big[j];
                    hole = j;
                }
            }
            g_big[hole].p = NULL;
        }
    }
    unlock();
    return found;
}

static void release(void* p) {
    uint32_t none = 0;
    NtFreeVirtualMemory(&p, &none, MEM_RELEASE, 0);
}

size_t spire_big_bytes(void) { return g_bytes; }

/* isaac360: big requests the kernel's pages refused (memory or the table short), which newlib's heap took instead:
   its arena keeps what it grows to (the memory parts line) */
static volatile size_t g_fallbackBytes, g_fallbacks;
void spire_big_fallbacks(size_t* count, size_t* bytes) {
    *count = g_fallbacks;
    *bytes = g_fallbackBytes;
}

/* isaac360: an allocation that finds no memory asks the host's emergency reserve (host_xsdk.cpp) once and tries
   again; the GL layer's next safe point makes room and takes the reserve back. Console boot 38 went back to the
   dashboard on one failed allocation (std::bad_alloc) in the menu's load after a run. The hook allocates nothing. */
int (*spire_alloc_failed)(void) = 0;

static int retry_after_failure(int* tried) {
    if (*tried || !spire_alloc_failed) return 0;
    *tried = 1;
    return spire_alloc_failed();
}

void* __wrap_malloc(size_t n) {
    int tried = 0;
    for (;;) {
        if (n >= BIG) {
            void* p = pages(n);
            if (p) return p;
            ++g_fallbacks;
            g_fallbackBytes += n;
        }
        void* p = __real_malloc(n);
        if (p || !n || !retry_after_failure(&tried)) return p;
    }
}

void __wrap_free(void* p) {
    size_t n;
    if (big_block(p, &n, 1)) release(p);
    else __real_free(p);
}

void* __wrap_calloc(size_t count, size_t size) {
    if (size && count > (size_t)-1 / size) return NULL;
    /* the kernel's pages come zeroed */
    int tried = 0;
    for (;;) {
        if (count * size >= BIG) {
            void* p = pages(count * size);
            if (p) return p;
        }
        void* p = __real_calloc(count, size);
        if (p || !count || !size || !retry_after_failure(&tried)) return p;
    }
}

/* a big block moved into a new one of n bytes (had: its size) */
static void* big_realloc(void* p, size_t had, size_t n) {
    if (n <= had && n >= BIG) return p;
    void* q = __wrap_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, n < had ? n : had);
    __wrap_free(p);
    return q;
}

void* __wrap_realloc(void* p, size_t n) {
    size_t had;
    if (!big_block(p, &had, 0)) {
        /* newlib's block: grown or shrunk where it is (a failed realloc leaves p as it was) */
        int tried = 0;
        for (;;) {
            void* q = __real_realloc(p, n);
            if (q || !n || !retry_after_failure(&tried)) return q;
        }
    }
    return big_realloc(p, had, n);
}

/* newlib's own frees and reallocs, of blocks a caller's malloc may have made */
void __wrap__free_r(struct _reent* r, void* p) {
    size_t n;
    if (big_block(p, &n, 1)) release(p);
    else __real__free_r(r, p);
}

void* __wrap__realloc_r(struct _reent* r, void* p, size_t n) {
    size_t had;
    if (!big_block(p, &had, 0)) return __real__realloc_r(r, p, n);
    return big_realloc(p, had, n);
}

/* isaac360: newlib's heap with a cap on its address space (the link wraps sbrk, which newlib's _sbrk_r calls). xsdk's
   sbrk reserves all the memory the title has free at its first growth (~350-400 MB at the first malloc) as the heap's
   address space; with the guest's 320 MB (--mem) that left ~50 MB of the title's 767 MB (0x00070000-0x2FFF0000) for
   the big blocks above, which hold 32-39 MB. So a 16 MB block was refused at start-up with 42 MB of memory free
   (console boot 43: 2 big requests, 32 MB, went to newlib by frame 3), and each big block refused later grew newlib's
   arena for good: 41 then 49 MB with 18 in use, until a Continue found 3 MB free and stopped. The same sbrk, its
   reservation at most SBRK_MAX (newlib's arena has been 37-60 MB): the big blocks get the address space back. */
#include <errno.h>
#include <xsdk/log.h>

enum { SBRK_MAX = 128u << 20, SBRK_COMMIT = 64 * 1024 };
static uintptr_t s_base, s_end, s_break, s_committed;

size_t spire_sbrk_reserved(void) { return (size_t)(s_end - s_base); }

static int sbrk_reserve(void) {
    MM_QUERY_STATISTICS_RESULT st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    if (!NT_SUCCESS(MmQueryStatistics(&st))) return 0;
    uint32_t size = st.title.available_pages * 4096u;
    if (size > SBRK_MAX) size = SBRK_MAX;
    size = (size + SBRK_COMMIT - 1) & ~(uint32_t)(SBRK_COMMIT - 1);
    void* base = NULL;
    if (!NT_SUCCESS(NtAllocateVirtualMemory(&base, &size, MEM_RESERVE, PAGE_READWRITE, 0))) return 0;
    s_base = s_break = s_committed = (uintptr_t)base;
    s_end = s_base + size;
    return 1;
}

void* __wrap_sbrk(ptrdiff_t increment) {
    if (!s_base && !sbrk_reserve()) {
        errno = ENOMEM;
        return (void*)-1;
    }
    if (increment < 0 && 0 - (uintptr_t)increment > s_break - s_base) {
        errno = EINVAL;
        return (void*)-1;
    }
    if (increment > 0 && (uintptr_t)increment > s_end - s_break) {
        errno = ENOMEM;
        return (void*)-1;
    }
    uintptr_t next = s_break + increment;
    if (next > s_committed) {
        void* base = (void*)s_committed;
        uint32_t size = (uint32_t)((next - s_committed + SBRK_COMMIT - 1) & ~(uintptr_t)(SBRK_COMMIT - 1));
        NTSTATUS status = NtAllocateVirtualMemory(&base, &size, MEM_COMMIT, PAGE_READWRITE, 0);
        if (!NT_SUCCESS(status)) {
            xsdk_log_write("sbrk: NtAllocateVirtualMemory(commit) failed: 0x%08X", (unsigned)status);
            errno = ENOMEM;
            return (void*)-1;
        }
        s_committed += size;
    }
    uintptr_t kept = (next + SBRK_COMMIT - 1) & ~(uintptr_t)(SBRK_COMMIT - 1);
    if (kept < s_committed) {                   /* newlib's trim: the pages past the new top go back */
        void* base = (void*)kept;
        uint32_t size = (uint32_t)(s_committed - kept);
        if (!NT_SUCCESS(NtFreeVirtualMemory(&base, &size, MEM_DECOMMIT, 0))) {
            errno = ENOMEM;
            return (void*)-1;
        }
        s_committed = kept;
    }
    void* old = (void*)s_break;
    s_break = next;
    return old;
}
