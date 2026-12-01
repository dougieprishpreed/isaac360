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
#include <xsdk/thread.h>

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

/* isaac360: a spin that waits long sleeps 1 ms, so a holder of any priority runs. A pure spin froze the console
   (boot 57: nothing logged, no stall report, the watchdog's end never came; boot 45 likewise): a thread that takes
   the lock and is preempted on its hardware thread by a higher-priority one (xsdk's audio feeder runs raised) that
   then spins for it never runs again, nor does anything waiting on what it holds (xsdk's log lock among them). */
static void spin_wait(volatile int* l) {
    unsigned spins = 0;
    while (__sync_lock_test_and_set(l, 1))
        while (*l)
            if (++spins >= 256) {
                spins = 0;
                xsdk_thread_sleep(1);
            }
}

/* the holder's hardware thread, for the stall report (-1: free) */
static volatile int g_lockHw = -1;

static void lock(void) {
    spin_wait(&g_lock);
    g_lockHw = (int)xsdk_thread_hardware_thread();
}

static void unlock(void) {
    g_lockHw = -1;
    __sync_lock_release(&g_lock);
}

/* the stall report: the big blocks' lock, free or the hardware thread that holds it */
int spire_big_lock_holder(void) { return g_lock ? g_lockHw : -2; }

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

/* isaac360: where newlib's heap goes, with ISAAC360_ALLOC_SITES=1 (isaac360_args.txt; staged for the stress test).
   Console boots 46-52: newlib's heap had 33 MB in use at frame 3 and 18-22 MB later, its arena keeping the peak (the
   image cache, the raw-kept pixels and xsc ruled out). From the program's start to frame 3 each small block newlib hands
   out is kept in a table (its pointer, size and call site: three return addresses, the back chain walked with bounds
   checks, as xsdk has no fault handler) and its free takes it back out; the tables are the kernel's pages, made before
   the first record. spire_alloc_sites_dump logs the sites by live bytes at frame 3 and later by what they gave back
   since (the peak's holders); tools/xsdk/alloc_sites.py names them from the build's map. */
#include <stdio.h>

enum { SITE_SLOTS = 4096, SITE_MAX = SITE_SLOTS * 3 / 4, BLOCK_SLOTS = 1 << 18, BLOCK_MAX = BLOCK_SLOTS * 3 / 4 };
struct Site {
    uint32_t ra[3];
    uint32_t used, count, live, total, liveAtStop;
};
struct Block {
    uint32_t p, n, site;
};
static struct Site* g_sites;
static struct Block* g_blocks;
static volatile int g_siteLock, g_recording, g_tracking;  /* new blocks; frees */
static uint32_t g_blockCount, g_dropped, g_siteCount;

static void site_lock(void) { spin_wait(&g_siteLock); }

static void site_unlock(void) { __sync_lock_release(&g_siteLock); }

static void* raw_pages(uint32_t size) {
    void* p = NULL;
    return NT_SUCCESS(NtAllocateVirtualMemory(&p, &size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 0)) ? p : NULL;
}

void spire_alloc_sites_start(void) {
    if (g_blocks) return;
    g_sites = (struct Site*)raw_pages(SITE_SLOTS * sizeof(struct Site));
    g_blocks = g_sites ? (struct Block*)raw_pages(BLOCK_SLOTS * sizeof(struct Block)) : NULL;
    if (g_blocks) g_recording = g_tracking = 1;
}

/* The SysV 32-bit frame: the back chain at 0, a function's return address saved at 4 of its caller's frame. Frames
   up from here: site_record's, the __wrap_ function's, then its caller's (ra[0] saved there by the __wrap_ function)
   and two more. A chain that does not climb by under 256 KB ends the walk. */
static __attribute__((noinline)) void call_sites(uint32_t ra[3]) {
    uintptr_t f = (uintptr_t)__builtin_frame_address(0);
    int i;
    ra[0] = ra[1] = ra[2] = 0;
    for (i = 0; i < 5; ++i) {
        uintptr_t next = *(volatile uint32_t*)f;
        if (!next || next <= f || next - f > 256 * 1024 || (next & 7)) return;
        if (i >= 2) ra[i - 2] = *(volatile uint32_t*)(next + 4);
        f = next;
    }
}

static unsigned block_slot(uint32_t p) { return (unsigned)((p >> 3) * 2654435761u) & (BLOCK_SLOTS - 1); }

/* the site's slot (the lock held), or -1 with the table full */
static int site_slot(const uint32_t ra[3]) {
    unsigned h = (unsigned)((ra[0] ^ ra[1] * 31u ^ ra[2] * 131u) * 2654435761u) & (SITE_SLOTS - 1);
    int k;
    for (k = 0; k < SITE_SLOTS; ++k, h = (h + 1) & (SITE_SLOTS - 1)) {
        struct Site* s = &g_sites[h];
        if (s->used && !memcmp(s->ra, ra, 3 * sizeof(uint32_t))) return (int)h;
        if (!s->used) {
            if (g_siteCount >= SITE_MAX) return -1;
            memcpy(s->ra, ra, 3 * sizeof(uint32_t));
            s->used = 1;
            ++g_siteCount;
            return (int)h;
        }
    }
    return -1;
}

static __attribute__((noinline)) void site_record(void* p, size_t n) {
    uint32_t ra[3];
    call_sites(ra);
    site_lock();
    if (!g_recording) {
        site_unlock();
        return;
    }
    int h = g_blockCount < BLOCK_MAX ? site_slot(ra) : -1;
    if (h < 0) {
        ++g_dropped;
        site_unlock();
        return;
    }
    unsigned b = block_slot((uint32_t)(uintptr_t)p);
    while (g_blocks[b].p) b = (b + 1) & (BLOCK_SLOTS - 1);
    g_blocks[b].p = (uint32_t)(uintptr_t)p;
    g_blocks[b].n = (uint32_t)n;
    g_blocks[b].site = (uint32_t)h;
    ++g_blockCount;
    g_sites[h].count += 1;
    g_sites[h].live += (uint32_t)n;
    g_sites[h].total += (uint32_t)n;
    site_unlock();
}

static void site_forget(void* p) {
    if (!p) return;
    site_lock();
    if (!g_tracking) {
        site_unlock();
        return;
    }
    unsigned i = block_slot((uint32_t)(uintptr_t)p);
    while (g_blocks[i].p && g_blocks[i].p != (uint32_t)(uintptr_t)p) i = (i + 1) & (BLOCK_SLOTS - 1);
    if (g_blocks[i].p) {
        g_sites[g_blocks[i].site].live -= g_blocks[i].n;
        --g_blockCount;
        /* backward shift, as big_block */
        unsigned hole = i, j = i;
        for (;;) {
            j = (j + 1) & (BLOCK_SLOTS - 1);
            if (!g_blocks[j].p) break;
            unsigned home = block_slot(g_blocks[j].p);
            if (((j - home) & (BLOCK_SLOTS - 1)) >= ((j - hole) & (BLOCK_SLOTS - 1))) {
                g_blocks[hole] = g_blocks[j];
                hole = j;
            }
        }
        g_blocks[hole].p = 0;
    }
    site_unlock();
}

/* the sites' lines: at the first call (frame 3; recording stops) by live bytes, later by what they gave back since;
   the last call ends the tracking (each free looks itself up until then) */
void spire_alloc_sites_dump(void (*line)(const char*), const char* when, int last) {
    enum { TOP = 40 };
    struct Site top[TOP];
    static unsigned char taken[SITE_SLOTS];
    int n = 0, first, i, k;
    uint32_t blocks, dropped, sites, liveSum = 0;
    if (!g_blocks || !g_tracking) return;
    site_lock();
    first = g_recording;
    g_recording = 0;
    if (last) g_tracking = 0;
    memset(taken, 0, sizeof(taken));
    for (i = 0; i < SITE_SLOTS; ++i) {
        if (!g_sites[i].used) continue;
        if (first) g_sites[i].liveAtStop = g_sites[i].live;
        liveSum += g_sites[i].live;
    }
    for (n = 0; n < TOP; ++n) {
        int best = -1;
        uint32_t bestV = 0;
        for (k = 0; k < SITE_SLOTS; ++k) {
            const struct Site* s = &g_sites[k];
            if (!s->used || taken[k]) continue;
            uint32_t v = first ? s->live : (s->liveAtStop > s->live ? s->liveAtStop - s->live : 0);
            if (v > bestV) {
                bestV = v;
                best = k;
            }
        }
        if (best < 0) break;
        taken[best] = 1;
        top[n] = g_sites[best];
    }
    blocks = g_blockCount;
    dropped = g_dropped;
    sites = g_siteCount;
    site_unlock();
    /* no lock held from here: the line's logging allocates */
    char buf[220];
    snprintf(buf, sizeof(buf), "alloc sites (%s): %u sites, %u blocks recorded, %u KB live, %u not recorded (tables "
             "full); %s", when, (unsigned)sites, (unsigned)blocks, (unsigned)(liveSum >> 10), (unsigned)dropped,
             first ? "by live KB now" : "by KB given back since frame 3");
    line(buf);
    for (i = 0; i < n; ++i) {
        uint32_t v = first ? top[i].live : top[i].liveAtStop - top[i].live;
        snprintf(buf, sizeof(buf), "alloc site: %u KB (%u blocks made, %u KB in all, %u KB live at frame 3, %u now) "
                 "%08x %08x %08x", (unsigned)(v >> 10), (unsigned)top[i].count, (unsigned)(top[i].total >> 10),
                 (unsigned)(top[i].liveAtStop >> 10), (unsigned)(top[i].live >> 10), (unsigned)top[i].ra[0],
                 (unsigned)top[i].ra[1], (unsigned)top[i].ra[2]);
        line(buf);
    }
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
        if (p && g_recording) site_record(p, n);
        if (p || !n || !retry_after_failure(&tried)) return p;
    }
}

void __wrap_free(void* p) {
    size_t n;
    if (big_block(p, &n, 1)) {
        release(p);
    } else {
        if (g_tracking) site_forget(p);
        __real_free(p);
    }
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
        if (p && g_recording) site_record(p, count * size);
        if (p || !count || !size || !retry_after_failure(&tried)) return p;
    }
}

/* isaac360: aligned blocks (the link wraps memalign; xsdk's posix_memalign calls it). vulkan4xenon's cached memory is
   memalign(128, n): the GL layer's upload staging (an 8 MB font page's at start-up) and its rings. Unwrapped, they
   came from newlib's heap, which keeps the top it grows to: console boot 53 had 30 MB of newlib in use at frame 3,
   20 MB of it out of sight of the call-site record, and 15-18 MB later. A big one now takes the kernel's pages
   (64 KB-aligned), given back whole by free. */
void* __real_memalign(size_t align, size_t n);

void* __wrap_memalign(size_t align, size_t n) {
    int tried = 0;
    for (;;) {
        if (n >= BIG && align <= BIG) {
            void* p = pages(n);
            if (p) return p;
            ++g_fallbacks;
            g_fallbackBytes += n;
        }
        void* p = __real_memalign(align, n);
        if (p && g_recording) site_record(p, n);
        if (p || !n || !retry_after_failure(&tried)) return p;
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
            if (g_tracking && (q || !n)) {            /* moved, or freed (n 0) */
                site_forget(p);
                if (q && g_recording) site_record(q, n);
            }
            if (q || !n || !retry_after_failure(&tried)) return q;
        }
    }
    return big_realloc(p, had, n);
}

/* newlib's own frees and reallocs, of blocks a caller's malloc may have made */
void __wrap__free_r(struct _reent* r, void* p) {
    size_t n;
    if (big_block(p, &n, 1)) {
        release(p);
    } else {
        if (g_tracking) site_forget(p);
        __real__free_r(r, p);
    }
}

void* __wrap__realloc_r(struct _reent* r, void* p, size_t n) {
    size_t had;
    if (!big_block(p, &had, 0)) {
        void* q = __real__realloc_r(r, p, n);
        if (g_tracking && (q || !n)) {
            site_forget(p);
            if (q && g_recording) site_record(q, n);
        }
        return q;
    }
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
