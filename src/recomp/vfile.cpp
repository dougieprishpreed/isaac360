// Guest stdio streams on the host (vfile.h).
#include "vfile.h"
#include "runtime.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <stdlib.h>
#include <string.h>
#include <vector>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

// plain counters: a lost increment between threads only blurs a diagnostic (64-bit atomics need libatomic on PPC32)
volatile uint64_t g_opens = 0, g_bytes = 0, g_disk = 0;
double g_diskMs = 0;                                 // time in drive reads, all threads (the slow frame lines)

// Blocks of 16 KB: a room's textures and animations are small entries spread over the archives. The console's USB
// reads ~20 MB/s with little cost a request (boot 23's slow frames: 64 KB in 3.5 ms, 320 KB in 16 ms), so a block
// costs its size: with 64 KB blocks a door read 320 KB from the drive for 7 KB the game asked for (16 ms), and the
// run's load 7.2 MB for 1.3 MB (373 ms). A miss after blocks already read reads on as many as it follows (an entry
// read through: 1, 1, 2, 4, 8, then 16 blocks, 256 KB, a request), else one.
enum { BLOCK = 16 << 10, AHEAD = 16, DIRECT = 1 << 20 };

// blocks each reader keeps (ISAAC360_READ_CACHE, 256: 4 MB) and all readers together (ISAAC360_READ_BUDGET MB, 24):
// vf_trim drops the least recently read past the budget, and any block unread for a minute
int g_cacheBlocks = -1;
uint32_t g_budgetBlocks = 0;
std::atomic<uint32_t> g_cachedBlocks(0);             // all readers' (the frame log's memory line)
std::atomic<uint32_t> g_readTick(0);                 // vf_trim's clock: one tick a call

// The blocks' storage, four to a 64 KB slab, which malloc takes from the kernel's pages on the console (big_alloc.c:
// 64 KB and up) and gives back whole once its four are free. As newlib allocations of their own the read cache's
// blocks (9-10 MB through the start-up and the menu, trimmed to none in play) left newlib's arena that large, and it
// never shrinks: console boot 40, newlib's arena 37 MB with 17-20 in use, for good.
enum { SLAB_BLOCKS = 4, SLAB_FULL = (1 << SLAB_BLOCKS) - 1 };
struct Slab {
    uint8_t* base;
    unsigned used;                                   // a bit a block
};
std::mutex g_slabLock;
std::vector<Slab*> g_openSlabs;                      // slabs with a free block

// a block's storage (and its slab), or 0 with no memory for one
uint8_t* block_alloc(Slab** slab) {
    std::lock_guard<std::mutex> l(g_slabLock);
    if (g_openSlabs.empty()) {
        uint8_t* base = (uint8_t*)malloc((size_t)BLOCK * SLAB_BLOCKS);
        if (!base) return 0;
        Slab* s = new Slab;
        s->base = base;
        s->used = 0;
        g_openSlabs.push_back(s);
    }
    Slab* s = g_openSlabs.back();
    unsigned i = 0;
    while (s->used & (1u << i)) ++i;
    s->used |= 1u << i;
    if (s->used == SLAB_FULL) g_openSlabs.pop_back();
    *slab = s;
    return s->base + (size_t)i * BLOCK;
}

void block_free(Slab* s, uint8_t* p) {
    if (!s) return;
    std::lock_guard<std::mutex> l(g_slabLock);
    const bool wasFull = s->used == SLAB_FULL;
    s->used &= ~(1u << (unsigned)((p - s->base) / BLOCK));
    if (s->used) {
        if (wasFull) g_openSlabs.push_back(s);
        return;
    }
    if (!wasFull)
        for (size_t i = 0; i < g_openSlabs.size(); ++i)
            if (g_openSlabs[i] == s) {
                g_openSlabs[i] = g_openSlabs.back();
                g_openSlabs.pop_back();
                break;
            }
    free(s->base);
    delete s;
}

struct Block {
    int64_t index;
    uint32_t used;                                   // g_readTick when last read
    uint8_t* data;                                   // BLOCK bytes of a slab
    uint32_t len;                                    // the bytes it holds (the file's last block: fewer)
    Slab* slab;
};

// one per game data file, kept open for the run; blocks of BLOCK bytes, least recently used dropped
struct Reader {
#if defined(_WIN32)
    FILE* f;
#else
    int fd;
#endif
    int64_t size;
    std::mutex lock;
    std::string path;
    uint64_t gameBytes, diskBytes, reads, bigReads;   // ISAAC360_TRACE_READS (vf_dump_readers)
    std::list<Block> blocks;                         // most recent first

    size_t raw_read(int64_t off, void* buf, size_t n) {
        g_disk += n;
        diskBytes += n;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
#if defined(_WIN32)
        size_t got = _fseeki64(f, off, SEEK_SET) != 0 ? 0 : fread(buf, 1, n, f);
#else
        ssize_t r = pread(fd, buf, n, (off_t)off);
        size_t got = r < 0 ? 0 : (size_t)r;
#endif
        g_diskMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return got;
    }

    Block* find(int64_t index) {
        for (std::list<Block>::iterator it = blocks.begin(); it != blocks.end(); ++it)
            if (it->index == index) {
                if (it != blocks.begin()) blocks.splice(blocks.begin(), blocks, it);
                blocks.front().used = g_readTick;
                return &blocks.front();
            }
        return 0;
    }

    // a block for index at the front (the oldest one's storage once the reader holds its share, or with no memory for
    // another); 0 with none
    Block* fresh(int64_t index) {
        if (g_cacheBlocks < 0)
            g_cacheBlocks = getenv("ISAAC360_READ_CACHE") ? atoi(getenv("ISAAC360_READ_CACHE")) : (4 << 20) / BLOCK;
        Slab* slab = 0;
        uint8_t* data = blocks.size() >= (size_t)(g_cacheBlocks < 1 ? 1 : g_cacheBlocks) ? 0 : block_alloc(&slab);
        if (data) {
            Block b;
            b.data = data;
            b.slab = slab;
            b.len = 0;
            blocks.push_front(b);
            ++g_cachedBlocks;
        } else if (!blocks.empty()) {
            blocks.splice(blocks.begin(), blocks, --blocks.end());
        } else {
            return 0;
        }
        blocks.front().index = index;
        blocks.front().used = g_readTick;
        return &blocks.front();
    }

    // the block at index, read from the drive if it isn't held; 0 with no memory to hold it
    const Block* block(int64_t index) {
        if (Block* b = find(index)) return b;
        // read on through what follows blocks just read, in one request: as many blocks as it follows
        int64_t count = 1, last = (size - 1) / BLOCK, before = 0;
        while (before < AHEAD && index - before > 0 && find(index - before - 1)) ++before;
        if (before > 1)
            while (count < before && index + count <= last && !find(index + count)) ++count;
        int64_t off = index * BLOCK;
        size_t want = (size_t)((index + count - 1 >= last ? size : (index + count) * BLOCK) - off);
        std::vector<uint8_t> run(want);
        run.resize(raw_read(off, want ? &run[0] : 0, want));
        for (int64_t k = count - 1; k >= 0; --k) {      // the asked-for block ends up in front
            Block* b = fresh(index + k);
            if (!b) return 0;
            size_t from = (size_t)(k * BLOCK);
            size_t len = from >= run.size() ? 0 : run.size() - from < (size_t)BLOCK ? run.size() - from : (size_t)BLOCK;
            if (len) memcpy(b->data, &run[from], len);
            b->len = (uint32_t)len;
        }
        return &blocks.front();
    }

    size_t read(int64_t off, uint8_t* out, size_t n) {
        if (off >= size) return 0;
        if ((int64_t)n > size - off) n = (size_t)(size - off);
        std::lock_guard<std::mutex> l(lock);
        gameBytes += n;
        ++reads;
        if (n >= 65536) ++bigReads;
        if (n >= DIRECT) return raw_read(off, out, n);
        size_t done = 0;
        while (done < n) {
            int64_t index = (off + (int64_t)done) / BLOCK;
            const Block* b = block(index);
            if (!b) {                                   // no memory to hold blocks: the rest straight from the drive
                done += raw_read(off + (int64_t)done, out + done, n - done);
                break;
            }
            size_t in = (size_t)(off + (int64_t)done - index * BLOCK);
            if (in >= b->len) break;
            size_t take = b->len - in;
            if (take > n - done) take = n - done;
            memcpy(out + done, b->data + in, take);
            done += take;
        }
        return done;
    }
};

std::mutex g_readersLock;
std::map<std::string, Reader*> g_readers;

Reader* reader_for(const std::string& path) {
    std::lock_guard<std::mutex> l(g_readersLock);
    std::map<std::string, Reader*>::iterator it = g_readers.find(path);
    if (it != g_readers.end()) return it->second;
    Reader* r = new Reader;
#if defined(_WIN32)
    r->f = fopen(path.c_str(), "rb");
    if (!r->f) {
        delete r;
        return 0;
    }
    _fseeki64(r->f, 0, SEEK_END);
    r->size = _ftelli64(r->f);
#else
    r->fd = open(path.c_str(), O_RDONLY);
    if (r->fd < 0) {
        delete r;
        return 0;
    }
    r->size = (int64_t)lseek(r->fd, 0, SEEK_END);
#endif
    r->path = path;
    r->gameBytes = r->diskBytes = r->reads = r->bigReads = 0;
    g_readers[path] = r;
    return r;
}

// Files the game only writes (log.txt, saves, options.ini) go through one writer thread: their opens, writes,
// flushes and closes run there in order, so the game's thread never waits on the drive (a USB write on the console
// takes milliseconds, and the game flushes its log every 100 ms holding the log's lock). Anything that looks at
// the files again (an open, a stat, a listing, remove, rename, a seek) first waits for the queue to empty.
struct AsyncFile {
    FILE* f;
    std::string key;                                // path_key of its path
};

// a host path as one key whatever its spelling: '/' for '\', lower case, no "./" or doubled slashes
std::string path_key(const std::string& p) {
    std::string k;
    for (size_t i = 0; i < p.size(); ++i) {
        char ch = p[i] == '\\' ? '/' : (char)tolower((unsigned char)p[i]);
        if (ch == '/' && !k.empty() && k[k.size() - 1] == '/') continue;
        k += ch;
    }
    for (size_t at; (at = k.find("/./")) != std::string::npos;) k.erase(at, 2);
    while (k.compare(0, 2, "./") == 0) k.erase(0, 2);
    return k;
}

// Files only written, by path_key: the writer's operations queued or running for each, and for each file open for
// writing or not yet done by the writer, the bytes the game wrote to it (a file opened with "w": the whole file, up to
// WRITTEN_MAX) or none (append modes, past WRITTEN_MAX). A read-open of a file the game has closed but the writer has
// not finished is served from those bytes, and a read-open of a file with nothing queued doesn't wait for the writer.
// Console boot 39: at an exit the game writes each save slot's files and reads them straight back, 15 read-opens in
// the menu's load, each of which waited for the whole queue (a USB open for writing ~110 ms): fopen was 20% of the
// exit's load.
struct Written {
    std::shared_ptr<std::vector<uint8_t> > data;    // the bytes written, or none
    AsyncFile* stream;                              // the stream that writes it
    bool open;                                      // not closed yet
};
enum { WRITTEN_MAX = 1 << 20 };
std::map<std::string, int> g_pendingOps;            // under g_writeLock
std::map<std::string, Written> g_written;

struct WriteOp {
    enum Kind { OPEN, WRITE, FLUSH, CLOSE } kind;
    AsyncFile* file;
    std::string path, mode;
    std::vector<uint8_t> data;
};

std::mutex g_writeLock;
std::condition_variable g_writeWork, g_writeIdle;
std::deque<WriteOp> g_writes;
bool g_writerBusy = false, g_writerStarted = false;

void writer_thread(void*) {
    std::unique_lock<std::mutex> l(g_writeLock);
    for (;;) {
        g_writeWork.wait(l, [] { return !g_writes.empty(); });
        WriteOp op;
        op.kind = g_writes.front().kind;
        op.file = g_writes.front().file;
        op.path.swap(g_writes.front().path);
        op.mode.swap(g_writes.front().mode);
        op.data.swap(g_writes.front().data);
        g_writes.pop_front();
        g_writerBusy = true;
        l.unlock();
        AsyncFile* a = op.file;
        const std::string key = a->key;                 // a CLOSE deletes the file's record
        bool failed = false;
        switch (op.kind) {
        case WriteOp::OPEN: {
            // ISAAC360_WRITE_DELAY_MS=N (the PC): each open takes N ms longer, as a USB open for writing on the console
            static const int delayMs = getenv("ISAAC360_WRITE_DELAY_MS") ? atoi(getenv("ISAAC360_WRITE_DELAY_MS")) : 0;
            if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
            a->f = fopen(op.path.c_str(), op.mode.c_str());
            if (a->f) setvbuf(a->f, 0, _IOFBF, 64 << 10);   // the drive's requests in 64 KB, not newlib's 1 KB
            failed = !a->f;
            break;
        }
        case WriteOp::WRITE:
            if (a->f) fwrite(&op.data[0], 1, op.data.size(), a->f);
            break;
        case WriteOp::FLUSH:
            if (a->f) fflush(a->f);
            break;
        case WriteOp::CLOSE:
            if (a->f) fclose(a->f);
            delete a;
            break;
        }
        l.lock();
        g_writerBusy = false;
        std::map<std::string, int>::iterator p = g_pendingOps.find(key);
        if (p != g_pendingOps.end() && --p->second <= 0) {
            g_pendingOps.erase(p);
            std::map<std::string, Written>::iterator w = g_written.find(key);
            if (w != g_written.end() && !w->second.open) g_written.erase(w);   // on the drive now
        }
        if (failed) {                                   // nothing reaches the drive: no read-backs of its bytes
            std::map<std::string, Written>::iterator w = g_written.find(key);
            if (w != g_written.end() && w->second.stream == a) w->second.data.reset();
        }
        if (g_writes.empty()) g_writeIdle.notify_all();
    }
}

// queues an operation (the caller holds g_writeLock)
void push_write(WriteOp& op) {
    if (!g_writerStarted) {
        g_writerStarted = true;
        // a small stack, as the other host threads (a thread without a size takes the .xex's default)
        host_thread_start(writer_thread, 0, 256u << 10);
    }
    ++g_pendingOps[op.file->key];
    g_writes.push_back(WriteOp());
    WriteOp& back = g_writes.back();
    back.kind = op.kind;
    back.file = op.file;
    back.path.swap(op.path);
    back.mode.swap(op.mode);
    back.data.swap(op.data);
    g_writeWork.notify_one();
}

void queue_write(WriteOp::Kind kind, AsyncFile* a, const void* data, size_t bytes) {
    std::lock_guard<std::mutex> l(g_writeLock);
    // the bytes for read-backs (g_written) of the file this stream writes, and its close
    std::map<std::string, Written>::iterator w = g_written.find(a->key);
    if (w != g_written.end() && w->second.stream == a && w->second.open) {
        if (kind == WriteOp::WRITE && w->second.data) {
            if (w->second.data->size() + bytes > WRITTEN_MAX) w->second.data.reset();
            else w->second.data->insert(w->second.data->end(), (const uint8_t*)data, (const uint8_t*)data + bytes);
        }
        if (kind == WriteOp::CLOSE) w->second.open = false;
    }
    // a write after a write to the same file joins it, and a flush after a flush is one flush
    if (!g_writes.empty() && g_writes.back().file == a && g_writes.back().kind == kind &&
        (kind == WriteOp::WRITE || kind == WriteOp::FLUSH)) {
        if (kind == WriteOp::WRITE)
            g_writes.back().data.insert(g_writes.back().data.end(), (const uint8_t*)data, (const uint8_t*)data + bytes);
        return;
    }
    WriteOp op;
    op.kind = kind;
    op.file = a;
    if (bytes) op.data.assign((const uint8_t*)data, (const uint8_t*)data + bytes);
    push_write(op);
}

}  // namespace

void vf_drain() {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> l(g_writeLock);
    if (g_writes.empty() && !g_writerBusy) return;
    g_writeIdle.wait(l, [] { return g_writes.empty() && !g_writerBusy; });
    // ISAAC360_TRACE_FILES=1: each wait for the writer of 5 ms or more, and the shim that waited
    static const bool trace = getenv("ISAAC360_TRACE_FILES") != 0;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (trace && ms >= 5.0) recomp_log("files: %s waited %.1f ms for the writer", current_thunk_name(), ms);
}

bool vf_writing(const std::string& hostPath) {
    const std::string key = path_key(hostPath);
    std::lock_guard<std::mutex> l(g_writeLock);
    return g_pendingOps.count(key) != 0 || g_written.count(key) != 0;
}

struct VFile {
    FILE* f;                            // a plain host file, or
    Reader* r;                          // a shared reader with this stream's position, or
    AsyncFile* a;                       // a file only written, through the writer thread, or
    std::shared_ptr<const std::vector<uint8_t> > mem;   // the bytes of a file the writer still holds (g_written)
    std::string path;                   // the host path it was opened with (empty for stdin/stdout/stderr)
    std::string mode;                   // and its mode
    int64_t pos;
    bool eof, err;
    int unget;
};

void vf_dump_readers(void (*line)(const char*)) {
    std::lock_guard<std::mutex> l(g_readersLock);
    for (std::map<std::string, Reader*>::iterator it = g_readers.begin(); it != g_readers.end(); ++it) {
        Reader* r = it->second;
        char buf[512];
        snprintf(buf, sizeof(buf), "  %s: %llu reads (%llu of 64 KB+), game %llu KB, drive %llu KB, file %llu KB",
                 r->path.c_str(), (unsigned long long)r->reads, (unsigned long long)r->bigReads,
                 (unsigned long long)(r->gameBytes >> 10), (unsigned long long)(r->diskBytes >> 10),
                 (unsigned long long)(r->size >> 10));
        line(buf);
    }
}

uint32_t vf_cached_bytes() { return g_cachedBlocks * (uint32_t)BLOCK; }
double vf_disk_ms() { return g_diskMs; }

void vf_trim(uint32_t idleCalls) {
    uint32_t now = ++g_readTick;
    if (!g_budgetBlocks)
        g_budgetBlocks = (uint32_t)(getenv("ISAAC360_READ_BUDGET") ? atoi(getenv("ISAAC360_READ_BUDGET")) : 24) * ((1u << 20) / BLOCK);
    std::lock_guard<std::mutex> l(g_readersLock);
    for (;;) {
        // each reader's oldest block, the oldest of them goes while the total is past the budget; any idle too long
        Reader* oldest = 0;
        uint32_t oldestUsed = 0;
        for (std::map<std::string, Reader*>::iterator it = g_readers.begin(); it != g_readers.end(); ++it) {
            Reader* r = it->second;
            std::lock_guard<std::mutex> rl(r->lock);
            while (!r->blocks.empty() && now - r->blocks.back().used > idleCalls) {
                block_free(r->blocks.back().slab, r->blocks.back().data);
                r->blocks.pop_back();
                --g_cachedBlocks;
            }
            if (!r->blocks.empty() && (!oldest || now - r->blocks.back().used > now - oldestUsed)) {
                oldest = r;
                oldestUsed = r->blocks.back().used;
            }
        }
        if (!oldest || g_cachedBlocks <= g_budgetBlocks) break;
        std::lock_guard<std::mutex> rl(oldest->lock);
        if (!oldest->blocks.empty()) {
            block_free(oldest->blocks.back().slab, oldest->blocks.back().data);
            oldest->blocks.pop_back();
            --g_cachedBlocks;
        }
    }
}

void vf_stats(uint64_t* opens, uint64_t* bytes, uint64_t* disk) {
    *opens = g_opens;
    *bytes = g_bytes;
    *disk = g_disk;
}

// a read-back served from written bytes: ISAAC360_WRITTEN_CHECK=1 waits for the writer and compares them with the
// file on the drive (the PC), and the first few are logged
static void served_read_back(VFile* v) {
    static uint32_t served = 0, differ = 0;
    static const bool check = getenv("ISAAC360_WRITTEN_CHECK") != 0;
    ++served;
    if (check) {
        vf_drain();
        std::vector<uint8_t> disk;
        if (FILE* f = fopen(v->path.c_str(), "rb")) {
            uint8_t buf[16384];
            for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) disk.insert(disk.end(), buf, buf + n);
            fclose(f);
        }
        if (disk != *v->mem && ++differ <= 8)
            recomp_log("written check: %s read back from memory (%u bytes) differs from the drive's (%u)", v->path.c_str(),
                       (unsigned)v->mem->size(), (unsigned)disk.size());
        if (served % 10 == 0)
            recomp_log("written check: %u read-backs served from memory, %u differ", served, differ);
    }
    if (served <= 3)
        recomp_log("files: %s read back from the bytes written while the writer finishes it (%u bytes)", v->path.c_str(),
                   (unsigned)v->mem->size());
}

// A plain file opened only to read (the saves, options.ini) is read whole if it is small, and the stream reads those
// bytes: the game reads its saves with many seeks, and newlib's fseek on a read stream fills its buffer again at the
// new position from the drive (console boot 40: with 64 KB buffers fseek was 35% of an exit's load, 4% at 1 KB).
// One read in 64 KB requests instead. A larger file is read through newlib's FILE as before.
enum { WHOLE_MAX = 1 << 20 };
static void read_whole(VFile* v) {
    setvbuf(v->f, 0, _IOFBF, 64 << 10);             // the drive's requests in 64 KB, not newlib's 1 KB
    std::shared_ptr<std::vector<uint8_t> > data(new std::vector<uint8_t>());
    uint8_t buf[16384];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), v->f)) > 0;) {
        data->insert(data->end(), buf, buf + n);
        if (data->size() > WHOLE_MAX) break;
    }
    if (data->size() > WHOLE_MAX || ferror(v->f)) {
        fclose(v->f);                                // read on as a plain file, with newlib's own buffer
        v->f = fopen(v->path.c_str(), v->mode.c_str());
        return;
    }
    fclose(v->f);
    v->f = 0;
    v->mem = data;
}

VFile* vf_open(const std::string& hostPath, const std::string& mode, bool shared) {
    ++g_opens;
    VFile* v = new VFile;
    v->f = 0;
    v->r = 0;
    v->a = 0;
    v->pos = 0;
    v->eof = v->err = false;
    v->unget = -1;
    bool readOnlyBinary = mode.find('r') != std::string::npos && mode.find('b') != std::string::npos &&
                          mode.find('+') == std::string::npos;
    v->path = hostPath;
    v->mode = mode;
    bool writeOnly = (mode.find('w') != std::string::npos || mode.find('a') != std::string::npos) &&
                     mode.find('+') == std::string::npos && mode.find('r') == std::string::npos;
    const std::string key = path_key(hostPath);
    if (writeOnly) {
        // the open itself goes to the writer (on the console it costs ~110 ms); a failure shows as lost writes
        WriteOp op;
        op.kind = WriteOp::OPEN;
        op.file = v->a = new AsyncFile;
        v->a->f = 0;
        v->a->key = key;
        op.path = hostPath;
        op.mode = mode;
        std::lock_guard<std::mutex> l(g_writeLock);
        push_write(op);
        // "w" starts the file empty, so its bytes are what the game writes; an append adds to bytes not known here
        Written& w = g_written[key];
        w.data.reset(mode.find('w') != std::string::npos ? new std::vector<uint8_t>() : 0);
        w.stream = v->a;
        w.open = true;
        return v;
    }
    // the game's data (resources/, never written) needn't wait for the writer: the console's doors waited on the game's
    // log flushes in each archive open (boot 24: 11% of slow frames in fopen)
    if (shared && readOnlyBinary) {
        v->r = reader_for(hostPath);
    } else {
        // another file waits for the writer only if the writer holds this one; a file the game closed but the writer
        // has yet to finish is read from the bytes written (g_written)
        bool readOnly = mode.find_first_of("wa+") == std::string::npos, wait = !readOnly;
        if (readOnly) {
            std::lock_guard<std::mutex> l(g_writeLock);
            std::map<std::string, Written>::iterator w = g_written.find(key);
            if (w != g_written.end() && !w->second.open && w->second.data) v->mem = w->second.data;
            else wait = w != g_written.end() || g_pendingOps.count(key) != 0;
        }
        if (v->mem) {
            served_read_back(v);
            return v;
        }
        if (wait) {                     // it may read what the writer still holds
            std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
            vf_drain();
            static const bool trace = getenv("ISAAC360_TRACE_FILES") != 0;
            if (trace)
                recomp_log("files: %s (%s) waited %.1f ms for the writer", hostPath.c_str(), mode.c_str(),
                           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        v->f = fopen(hostPath.c_str(), mode.c_str());
        if (v->f && readOnly) read_whole(v);
    }
    if (!v->f && !v->r && !v->mem) {
        delete v;
        return 0;
    }
    return v;
}

VFile* vf_wrap(FILE* f) {
    VFile* v = new VFile;
    v->f = f;
    v->r = 0;
    v->a = 0;
    v->pos = 0;
    v->eof = v->err = false;
    v->unget = -1;
    return v;
}

void vf_close(VFile* v) {
    if (v->a) queue_write(WriteOp::CLOSE, v->a, 0, 0);
    else if (v->f && v->f != stdin && v->f != stdout && v->f != stderr) fclose(v->f);
    delete v;
}

// a file only written becomes a plain one (a seek): its queue done, the writer's FILE is the stream's (and its bytes
// are no longer all in g_written)
static void make_direct(VFile* v) {
    if (!v->a) return;
    vf_drain();
    {
        std::lock_guard<std::mutex> l(g_writeLock);
        std::map<std::string, Written>::iterator w = g_written.find(v->a->key);
        if (w != g_written.end() && w->second.stream == v->a) g_written.erase(w);
    }
    v->f = v->a->f;
    delete v->a;
    v->a = 0;
}

size_t vf_read(VFile* v, void* buf, size_t size, size_t n) {
    if (!size || !n) return 0;
    g_bytes += (uint64_t)size * n;
    if (v->f) return fread(buf, size, n, v->f);
    if (!v->r && !v->mem) {             // a file only written
        v->err = true;
        return 0;
    }
    size_t want = size * n, got = 0;
    uint8_t* out = (uint8_t*)buf;
    if (v->unget >= 0) {                // the byte put back sits at the position
        out[got++] = (uint8_t)v->unget;
        v->unget = -1;
        v->pos += 1;
    }
    // ISAAC360_TRACE_ENTRIES=1 (with ISAAC360_COUNT_CALLS=mark): each read inside a script's marked window, its
    // archive and offset (tools: the entries a door reads, by their offsets in the archives' tables)
    static const bool traceEntries = getenv("ISAAC360_TRACE_ENTRIES") != 0;
    if (traceEntries && recomp_count_window())
        recomp_log("entry read %s +%lld %u", v->path.c_str(), (long long)v->pos, (unsigned)(want - got));
    size_t r = 0;
    if (v->r) {
        r = v->r->read(v->pos, out + got, want - got);
    } else if (v->pos < (int64_t)v->mem->size()) {
        r = (size_t)((int64_t)v->mem->size() - v->pos);
        if (r > want - got) r = want - got;
        memcpy(out + got, &(*v->mem)[(size_t)v->pos], r);
    }
    v->pos += (int64_t)r;
    got += r;
    if (got < want) v->eof = true;
    return got / size;
}

size_t vf_write(VFile* v, const void* buf, size_t size, size_t n) {
    if (v->a) {
        if (size && n) queue_write(WriteOp::WRITE, v->a, buf, size * n);
        v->pos += (int64_t)(size * n);
        return n;
    }
    if (v->f) return fwrite(buf, size, n, v->f);
    v->err = true;
    return 0;
}

int vf_seek(VFile* v, int64_t off, int whence) {
    make_direct(v);
    if (v->f) {
#if defined(_WIN32)
        return _fseeki64(v->f, off, whence);
#else
        return fseeko(v->f, (off_t)off, whence);
#endif
    }
    int64_t end = v->r ? v->r->size : v->mem ? (int64_t)v->mem->size() : v->pos;
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? v->pos : end;
    if (base + off < 0) return -1;
    v->pos = base + off;
    v->unget = -1;
    v->eof = false;
    return 0;
}

int64_t vf_tell(VFile* v) {
    if (v->a) return v->pos;
    if (v->f) {
#if defined(_WIN32)
        return _ftelli64(v->f);
#else
        return (int64_t)ftello(v->f);
#endif
    }
    return v->pos;
}

int vf_getc(VFile* v) {
    if (v->f) return fgetc(v->f);
    uint8_t ch;
    return vf_read(v, &ch, 1, 1) == 1 ? ch : EOF;
}

int vf_ungetc(int ch, VFile* v) {
    if (v->f) return ungetc(ch, v->f);
    if (ch == EOF || v->unget >= 0 || v->pos == 0) return EOF;
    // the byte goes back in front of the position (the reader's data is not changed)
    v->unget = ch & 0xff;
    v->pos -= 1;
    v->eof = false;
    return ch;
}

char* vf_gets(char* buf, int n, VFile* v) {
    if (v->f) return fgets(buf, n, v->f);
    int i = 0;
    while (i < n - 1) {
        int ch = vf_getc(v);
        if (ch == EOF) break;
        buf[i++] = (char)ch;
        if (ch == '\n') break;
    }
    if (i == 0) return 0;
    buf[i] = 0;
    return buf;
}

int vf_putc(int ch, VFile* v) {
    if (v->a) {
        uint8_t b = (uint8_t)ch;
        vf_write(v, &b, 1, 1);
        return ch & 0xff;
    }
    return v->f ? fputc(ch, v->f) : EOF;
}
int vf_puts(const char* s, VFile* v) {
    if (v->a) {
        if (*s) vf_write(v, s, strlen(s), 1);
        return 0;
    }
    return v->f ? fputs(s, v->f) : EOF;
}
int vf_eof(VFile* v) { return v->f ? feof(v->f) : v->eof ? 1 : 0; }
int vf_error(VFile* v) { return v->f ? ferror(v->f) : v->err ? 1 : 0; }
void vf_clearerr(VFile* v) {
    if (v->f) clearerr(v->f);
    v->eof = v->err = false;
}
const std::string& vf_path(VFile* v) { return v->path; }

void vf_flush(VFile* v) {
    if (v->a) queue_write(WriteOp::FLUSH, v->a, 0, 0);
    else if (v->f) fflush(v->f);
}
