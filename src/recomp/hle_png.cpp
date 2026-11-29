// libpng's row unfiltering on the host (translate.py HOST). isaac-ng.exe decodes its textures with libpng, and
// png_read_filter_row (0x9b2b60) undoes each row's filter a byte at a time, Paeth with its branches and Sub and Up
// through SSE: translated, over the 5-14 MB of pixels a room loads, a large part of the console's pause at a door.
// The filters are the PNG specification's, so the bytes are the same; ISAAC360_PNG_CHECK=1 runs the game's as well
// and logs any row that differs.
#include "game_addrs.h"
#include "runtime.h"
#include <stdlib.h>
#include <string.h>
#include <vector>

namespace {
int g_check = -1;
bool g_inCheck = false;                                 // the check's own call to the game's function (main thread)
uint64_t g_rows = 0, g_differ = 0;

// Paeth's predictor without branches: the console's in-order CPU paid a mispredicted branch on most bytes. Masks from
// sign bits (an arithmetic shift of a negative int on both compilers) pick the predictor as the branches did.
static inline int paeth(int a, int b, int cc) {
    int pa = b - cc, pb = a - cc, pc = pa + pb;
    int sa = pa >> 31, sb = pb >> 31, sc = pc >> 31;
    pa = (pa ^ sa) - sa;
    pb = (pb ^ sb) - sb;
    pc = (pc ^ sc) - sc;
    int useA = ~((pb - pa) >> 31) & ~((pc - pa) >> 31);   // pa <= pb && pa <= pc
    int useB = ~useA & ~((pc - pb) >> 31);                 // else pb <= pc
    return (a & useA) | (b & useB) | (cc & ~(useA | useB));
}

// RGBA rows (all but a few of the game's images): the pixel to the left (and the one above it) carried in registers.
// The byte loops below read r[i - bpp], a byte stored a moment before, and the Xenon stalls ~16 ns on each such load
// (load-hit-store): ~70 MB/s, 15% of the console's start-up (224 MB of images). The arithmetic is the same.
bool unfilter4(uint8_t* r, const uint8_t* p, uint32_t n, uint32_t filter) {
    if (n < 4 || (n & 3) || (filter != 1 && filter != 3 && filter != 4)) return false;   // None and Up: no carry
    int a0 = 0, a1 = 0, a2 = 0, a3 = 0;                 // the pixel to the left, as written
    int c0 = 0, c1 = 0, c2 = 0, c3 = 0;                 // the one above that
    for (uint32_t i = 0; i < n; i += 4) {
        int x0 = r[i], x1 = r[i + 1], x2 = r[i + 2], x3 = r[i + 3];
        int b0 = p[i], b1 = p[i + 1], b2 = p[i + 2], b3 = p[i + 3];
        switch (filter) {
        case 1:                                         // Sub
            x0 += a0, x1 += a1, x2 += a2, x3 += a3;
            break;
        case 3:                                         // Average
            x0 += (a0 + b0) >> 1, x1 += (a1 + b1) >> 1, x2 += (a2 + b2) >> 1, x3 += (a3 + b3) >> 1;
            break;
        default:                                        // Paeth (the first pixel: a = c = 0, so b)
            x0 += paeth(a0, b0, c0), x1 += paeth(a1, b1, c1), x2 += paeth(a2, b2, c2), x3 += paeth(a3, b3, c3);
            c0 = b0, c1 = b1, c2 = b2, c3 = b3;
            break;
        }
        a0 = x0 & 0xff, a1 = x1 & 0xff, a2 = x2 & 0xff, a3 = x3 & 0xff;
        r[i] = (uint8_t)a0, r[i + 1] = (uint8_t)a1, r[i + 2] = (uint8_t)a2, r[i + 3] = (uint8_t)a3;
    }
    return true;
}

void unfilter(uint8_t* r, const uint8_t* p, uint32_t n, uint32_t bpp, uint32_t filter) {
    if (bpp == 4 && unfilter4(r, p, n, filter)) return;
    switch (filter) {
    case 1:                                             // Sub
        for (uint32_t i = bpp; i < n; ++i) r[i] = (uint8_t)(r[i] + r[i - bpp]);
        break;
    case 2:                                             // Up
        for (uint32_t i = 0; i < n; ++i) r[i] = (uint8_t)(r[i] + p[i]);
        break;
    case 3:                                             // Average
        for (uint32_t i = 0; i < bpp; ++i) r[i] = (uint8_t)(r[i] + (p[i] >> 1));
        for (uint32_t i = bpp; i < n; ++i) r[i] = (uint8_t)(r[i] + ((r[i - bpp] + p[i]) >> 1));
        break;
    case 4:                                             // Paeth
        for (uint32_t i = 0; i < bpp; ++i) r[i] = (uint8_t)(r[i] + p[i]);
        for (uint32_t i = bpp; i < n; ++i) r[i] = (uint8_t)(r[i] + paeth(r[i - bpp], p[i], p[i - bpp]));
        break;
    }
}
}  // namespace

// png_read_filter_row(png_ptr in ecx, row_info in edx, row, prev_row, filter): the caller pops the arguments.
// row_info: width (u32), rowbytes (u32), color_type, bit_depth, channels, pixel_depth (bytes).
extern "C" int hle_png_filter_row(X86* c) {
    if (g_inCheck) return 0;
    uint32_t esp = c->r[4], info = c->r[2];
    uint32_t row = RD32(esp + 4), prevRow = RD32(esp + 8), filter = RD32(esp + 12);
    if (filter > 4) return 0;                           // the game's own error
    uint32_t n = RD32(info + 4), bpp = ((uint32_t)RD8(info + 11) + 7) >> 3;
    if (!bpp || row >= g_mem_size || prevRow >= g_mem_size || n > g_mem_size - row || n > g_mem_size - prevRow)
        return 0;
    if (bpp > n) bpp = n;
    if (g_check < 0) g_check = getenv("ISAAC360_PNG_CHECK") ? 1 : 0;
    if (g_check) {
        // the host's on a copy, the game's on the row, compared
        std::vector<uint8_t> mine(g_mem + row, g_mem + row + n);
        unfilter(&mine[0], g_mem + prevRow, n, bpp, filter);
        uint32_t regs[8];
        memcpy(regs, c->r, sizeof(regs));
        uint32_t args[3] = {row, prevRow, filter};
        g_inCheck = true;
        guest_call(c, game::kPngFilterRow, 3, args, false);
        g_inCheck = false;
        memcpy(c->r, regs, sizeof(regs));
        ++g_rows;
        if (memcmp(&mine[0], g_mem + row, n) != 0 && ++g_differ <= 8)
            recomp_log("png check: a row differs (filter %u, %u bytes, %u a pixel)", filter, n, bpp);
        if (g_rows % 20000 == 0)
            recomp_log("png check: %llu rows, %llu differ", (unsigned long long)g_rows, (unsigned long long)g_differ);
    } else {
        unfilter(g_mem + row, g_mem + prevRow, n, bpp, filter);
    }
    c->r[4] = esp + 4;                                  // the return address; the caller pops the rest
    return 1;
}

// The game's premultiply of a decoded image (F_a663c0, translate.py HOST; called by the image loaders after libpng):
// each RGBA pixel's colour bytes through a 256x256 table by its alpha (table[a * 256 + c]: 0xC13640, or 0xC23640 when
// bit 3 of 0xC798E4 is clear), a pixel of alpha 0 zeroed, one of 255 left as it is. ecx the pixels, edx the width,
// [esp+4] the height (the caller pops it). Translated it was a byte loop over every pixel of every image: 10% of the
// PC's start-up (152 MB of font pages among 224 MB of images), 4-5% of a console exit's load. ISAAC360_PREMUL_CHECK=1
// runs the game's own on the image and compares it with the host's on a copy.
namespace {
bool g_inPremulCheck = false;
uint64_t g_premulImages = 0, g_premulDiffer = 0;

void premultiply(uint8_t* p, uint32_t n, const uint8_t* table) {
    for (uint32_t i = 0; i < n; ++i, p += 4) {
        const uint8_t a = p[3];
        if (a == 0xFF) continue;
        if (!a) {
            p[0] = p[1] = p[2] = p[3] = 0;
            continue;
        }
        const uint8_t* t = table + ((uint32_t)a << 8);
        p[0] = t[p[0]];
        p[1] = t[p[1]];
        p[2] = t[p[2]];
    }
}
}  // namespace

extern "C" int hle_premultiply(X86* c) {
    if (g_inPremulCheck) return 0;
    uint32_t px = c->r[1], w = c->r[2], esp = c->r[4];
    uint32_t n = w * RD32(esp + 4);                     // imul: the 32-bit product
    if (n && (px >= g_mem_size || (uint64_t)n * 4 > g_mem_size - px)) return 0;
    const uint32_t table = (RD8(0xC798E4) & 8) ? 0xC13640u : 0xC23640u;
    static int check = -1;
    if (check < 0) check = getenv("ISAAC360_PREMUL_CHECK") ? 1 : 0;
    if (check && n) {
        std::vector<uint8_t> mine(g_mem + px, g_mem + px + (size_t)n * 4);
        premultiply(&mine[0], n, g_mem + table);
        uint32_t regs[8];
        memcpy(regs, c->r, sizeof(regs));
        uint32_t args[1] = {RD32(esp + 4)};
        g_inPremulCheck = true;
        guest_call(c, game::kPremultiply, 1, args, false);
        g_inPremulCheck = false;
        memcpy(c->r, regs, sizeof(regs));
        ++g_premulImages;
        if (memcmp(&mine[0], g_mem + px, mine.size()) != 0 && ++g_premulDiffer <= 8)
            recomp_log("premultiply check: a %ux%u image differs", w, n / (w ? w : 1));
        if (g_premulImages % 200 == 0)
            recomp_log("premultiply check: %llu images, %llu differ", (unsigned long long)g_premulImages,
                       (unsigned long long)g_premulDiffer);
    } else if (n) {
        premultiply(g_mem + px, n, g_mem + table);
    }
    c->r[0] = n ? px + 1 + 4 * n : 0xC13640u;          // eax as the game's leaves it (its callers reload theirs)
    c->r[4] = esp + 4;                                  // the return address; the caller pops the height
    return 1;
}
