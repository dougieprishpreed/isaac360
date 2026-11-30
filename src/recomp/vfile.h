// Host side of the game's stdio streams (shims_crt*.cpp). The game reopens its archives (resources/packed/*.a)
// for every entry it reads, 22,500 opens during start-up; an open on the console's USB costs ~110 ms. So
// read-only binary opens of game data share one reader per file, opened once and read in 256 KB blocks (the
// USB's good request size), each stream keeping its own position. Everything else is a plain host file.
#ifndef ISAAC360_RECOMP_VFILE_H
#define ISAAC360_RECOMP_VFILE_H
#include <stdint.h>
#include <stdio.h>
#include <string>

struct VFile;

VFile* vf_open(const std::string& hostPath, const std::string& mode, bool shared);
VFile* vf_wrap(FILE* f);               // stdin/stdout/stderr
void vf_close(VFile* f);
size_t vf_read(VFile* f, void* buf, size_t size, size_t n);
size_t vf_write(VFile* f, const void* buf, size_t size, size_t n);
int vf_seek(VFile* f, int64_t off, int whence);
int64_t vf_tell(VFile* f);
int vf_getc(VFile* f);
int vf_ungetc(int ch, VFile* f);
char* vf_gets(char* buf, int n, VFile* f);
int vf_putc(int ch, VFile* f);
int vf_puts(const char* s, VFile* f);
int vf_eof(VFile* f);
int vf_error(VFile* f);
void vf_clearerr(VFile* f);
void vf_flush(VFile* f);
const std::string& vf_path(VFile* f);     // the host path it was opened with
// waits until the writer thread has done every queued open, write, flush and close (files only written go
// through it): before anything looks at the files again
void vf_drain();
// whether the writer thread holds this file (operations queued, or it is open for writing): a remove, rename or
// existence check of it waits for the writer (vf_drain) first, of any other file not
bool vf_writing(const std::string& hostPath);
// totals since start (the console's watchdog): opens, bytes the game read, bytes read from the drive
void vf_stats(uint64_t* opens, uint64_t* bytes, uint64_t* disk);
void vf_lock_states(bool* writesFree, bool* readersFree);   // the stall report: the writer's and readers' locks
// the shared readers' cached blocks, in bytes
uint32_t vf_cached_bytes();
// ms spent reading the drive so far (shared readers)
double vf_disk_ms();
uint64_t vf_disk_reads();             // the drive read requests the game data's readers made so far
// called now and then (the end of every 60th frame): the least recently read blocks past the cache's budget go,
// and blocks no read touched in the last idleCalls calls
void vf_trim(uint32_t idleCalls);
// per shared reader: reads, bytes the game read, bytes read from the drive (ISAAC360_TRACE_READS)
void vf_dump_readers(void (*line)(const char*));

#endif
