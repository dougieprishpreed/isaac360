// imgpack.dll: the slow loops of tools/convert/image_pack.py (360convert's prepared image pack), called through ctypes.
// The archives' two scramblers and checksum (tools/recomp/archives.py, same results) and an image's decode as the
// game's ImagePng decode (F_a64a50) leaves it for its upload: an 8-bit RGBA PNG's inflated scanlines (Adam7 too)
// unfiltered, premultiplied (the table at 0xC23640, round(a * c / 255): alpha 0 clears the texel, 255 leaves it),
// placed at the top left of its power-of-two texture (zeros around it), then packed as the runtime packs a texture
// (src/recomp/gl_vk.cpp alpha_texels: 512x512 texels or more, all with r = g = b = a, one byte a texel; the LZ4 block
// codec of src/recomp/lz.cpp, compiled in). Every function is pure, so Python's threads run them side by side.
// Built by tools/convert/build_imgpack.cmd (clang-cl or cl, x64 for 360convert's Python).
#include "../../src/recomp/lz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#define EXPORT extern "C" __declspec(dllexport)

namespace {

const uint32_t MASK = 0xffffffffu;

void mix(uint32_t v[8]) {
    uint32_t a = v[0], b = v[1], c = v[2], d = v[3], e = v[4], f = v[5], g = v[6], h = v[7];
    a ^= b << 11; d += a; b += c;
    b ^= c >> 2; e += b; c += d;
    c ^= d << 8; f += c; d += e;
    d ^= e >> 16; g += d; e += f;
    e ^= f << 10; h += e; f += g;
    f ^= g >> 4; a += f; g += h;
    g ^= h << 8; b += g; h += a;
    h ^= a >> 9; c += h; a += b;
    v[0] = a; v[1] = b; v[2] = c; v[3] = d; v[4] = e; v[5] = f; v[6] = g; v[7] = h;
}

// archives.py ArchiveRng
struct Rng {
    uint32_t memory[256], results[256], a, b, c;
    int position;

    explicit Rng(uint32_t seed) {
        uint64_t state = (uint64_t)seed << 32 | (uint32_t)((seed << 8) ^ (seed >> 9) ^ seed ^ (seed << 23));
        uint32_t res[256];
        for (int i = 0; i < 256; ++i) {
            uint32_t word = (uint32_t)(((state >> 18) ^ state) >> 27);
            uint32_t rotate = (uint32_t)(state >> 59);
            res[i] = (word >> rotate) | (word << ((32 - rotate) & 31));
            state = state * 0x5851f42d4c957f2dull + 0x7f;
        }
        uint32_t v[8];
        for (int i = 0; i < 8; ++i) v[i] = 0x9e3779b9u;
        for (int i = 0; i < 4; ++i) mix(v);
        for (int i = 0; i < 256; i += 8) {
            for (int k = 0; k < 8; ++k) v[k] += res[i + k];
            mix(v);
            memcpy(memory + i, v, sizeof(v));
        }
        for (int i = 0; i < 256; i += 8) {
            for (int k = 0; k < 8; ++k) v[k] += memory[i + k];
            mix(v);
            memcpy(memory + i, v, sizeof(v));
        }
        a = b = c = 0;
        generate();
    }

    void generate() {
        c += 1;
        uint32_t x, y, aa = a, bb = b + c;
        for (int i = 0; i < 256; ++i) {
            x = memory[i];
            switch (i & 3) {
            case 0: aa ^= aa << 13; break;
            case 1: aa ^= aa >> 6; break;
            case 2: aa ^= aa << 2; break;
            default: aa ^= aa >> 16; break;
            }
            aa += memory[(i + 128) & 255];
            y = memory[(x >> 2) & 255] + aa + bb;
            memory[i] = y;
            bb = memory[(y >> 10) & 255] + x;
            results[i] = bb;
        }
        a = aa;
        b = bb;
        position = 0;
    }

    uint32_t next() {
        uint32_t v = results[position++];
        if (position == 256) generate();
        return v;
    }
};

uint32_t next_pow2(uint32_t v) {
    uint32_t r = 1;
    while (r < v) r <<= 1;
    return r;
}

uint8_t paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (uint8_t)(pa <= pb && pa <= pc ? a : (pb <= pc ? b : c));
}

}  // namespace

// archives.py checksum: words added after a rotate right, over 512-byte chunks (a short last chunk read through the
// same buffer, its tail rounded up to a word with what the previous chunk left there)
EXPORT uint32_t ip_checksum(const uint8_t* data, size_t n) {
    uint32_t value = 0xababeb98u;
    uint8_t buffer[512] = {0};
    for (size_t start = 0; start < n; start += 512) {
        size_t len = n - start < 512 ? n - start : 512;
        memcpy(buffer, data + start, len);
        size_t words = (len + 3) / 4;
        for (size_t i = 0; i < words; ++i) {
            uint32_t w;
            memcpy(&w, buffer + 4 * i, 4);
            value = ((value >> 1) | (value << 31)) + w;
        }
    }
    return value;
}

// archives.py unscramble_words (version 0), in place; n a multiple of four
EXPORT void ip_unscramble_words(uint8_t* data, size_t n, uint32_t seed) {
    for (size_t off = 0; off + 4 <= n; off += 4) {
        uint32_t w;
        memcpy(&w, data + off, 4);
        w ^= seed;
        switch (seed & 15) {
        case 9: w = ((w & 0x00ff00ffu) << 8) | ((w & 0xff00ff00u) >> 8); break;
        case 13: w = (w << 16) | (w >> 16); break;
        case 2: w = (w >> 24) | ((w >> 8) & 0xff00u) | ((w << 8) & 0xff0000u) | (w << 24); break;
        default: break;
        }
        memcpy(data + off, &w, 4);
        seed = (seed << 8) ^ seed;
        seed ^= seed >> 9;
        seed = (seed << 23) ^ seed;
    }
}

// version 2's "raw" blocks, in place: one generator seeded by the name's second hash, each block XORed a word of
// keys at a time (a block's last key covers what is left of it)
EXPORT void ip_unscramble_blocks(uint8_t* data, const uint32_t* lens, size_t blocks, uint32_t hash2) {
    Rng rng(hash2);
    for (size_t b = 0; b < blocks; ++b) {
        uint32_t len = lens[b];
        for (uint32_t off = 0; off < len; off += 4) {
            uint32_t key = rng.next();
            for (uint32_t i = 0; i < 4 && off + i < len; ++i) data[off + i] ^= (uint8_t)(key >> (8 * i));
        }
        data += len;
    }
}

namespace {
// one (sub)image's filtered rows, unfiltered to w * 4 bytes a row; the bytes read, or 0 (short, a bad filter)
size_t unfilter(const uint8_t* rows, size_t len, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    const size_t stride = (size_t)w * 4;
    out.assign(stride * h, 0);
    if (!w || !h) return 0;
    if (len < (stride + 1) * h) return 0;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = rows + (stride + 1) * y + 1;
        uint8_t* cur = &out[stride * y];
        const uint8_t* prev = y ? cur - stride : 0;
        switch (s[-1]) {
        case 0: memcpy(cur, s, stride); break;
        case 1:
            for (size_t i = 0; i < stride; ++i) cur[i] = (uint8_t)(s[i] + (i >= 4 ? cur[i - 4] : 0));
            break;
        case 2:
            for (size_t i = 0; i < stride; ++i) cur[i] = (uint8_t)(s[i] + (prev ? prev[i] : 0));
            break;
        case 3:
            for (size_t i = 0; i < stride; ++i)
                cur[i] = (uint8_t)(s[i] + (((i >= 4 ? cur[i - 4] : 0) + (prev ? prev[i] : 0)) >> 1));
            break;
        case 4:
            for (size_t i = 0; i < stride; ++i)
                cur[i] = (uint8_t)(s[i] + paeth(i >= 4 ? cur[i - 4] : 0, prev ? prev[i] : 0,
                                                i >= 4 && prev ? prev[i - 4] : 0));
            break;
        default: return 0;
        }
    }
    return (stride + 1) * h;
}
}  // namespace

// one image: the inflated IDAT (rows of a filter byte + w * 4, or Adam7's seven passes when interlaced); fields: w, h,
// tw, th, fmt, ratioX, ratioY, alpha. Returns the packed bytes (ip_free them) and their length, or null (rows short or
// a bad filter).
EXPORT uint8_t* ip_image(const uint8_t* rows, size_t rowsLen, uint32_t w, uint32_t h, int interlaced, uint32_t fields[8],
                         size_t* outLen) {
    if (!w || !h || w > 16384 || h > 16384) return 0;
    const size_t stride = (size_t)w * 4;
    std::vector<uint8_t> img;
    if (!interlaced) {
        if (!unfilter(rows, rowsLen, w, h, img)) return 0;
    } else {
        static const uint32_t X0[7] = {0, 4, 0, 2, 0, 1, 0}, Y0[7] = {0, 0, 4, 0, 2, 0, 1};
        static const uint32_t DX[7] = {8, 8, 4, 4, 2, 2, 1}, DY[7] = {8, 8, 8, 4, 4, 2, 2};
        img.assign(stride * h, 0);
        std::vector<uint8_t> sub;
        size_t at = 0;
        for (int p = 0; p < 7; ++p) {
            const uint32_t pw = w > X0[p] ? (w - X0[p] + DX[p] - 1) / DX[p] : 0;
            const uint32_t ph = h > Y0[p] ? (h - Y0[p] + DY[p] - 1) / DY[p] : 0;
            if (!pw || !ph) continue;
            const size_t used = unfilter(rows + at, rowsLen - at, pw, ph, sub);
            if (!used) return 0;
            at += used;
            for (uint32_t y = 0; y < ph; ++y)
                for (uint32_t x = 0; x < pw; ++x)
                    memcpy(&img[(size_t)(Y0[p] + y * DY[p]) * stride + (size_t)(X0[p] + x * DX[p]) * 4],
                           &sub[((size_t)y * pw + x) * 4], 4);
        }
    }
    const uint32_t tw = next_pow2(w), th = next_pow2(h);
    std::vector<uint8_t> tex((size_t)tw * th * 4, 0);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* cur = &img[stride * y];
        uint8_t* out = &tex[(size_t)y * tw * 4];
        for (size_t x = 0; x < stride; x += 4) {
            const uint32_t a = cur[x + 3];
            if (a == 255) {
                memcpy(out + x, cur + x, 4);
            } else if (a == 0) {
                memset(out + x, 0, 4);
            } else {
                for (int k = 0; k < 3; ++k) out[x + k] = (uint8_t)((a * cur[x + k] + 127) / 255);
                out[x + 3] = (uint8_t)a;
            }
        }
    }
    // gl_vk.cpp alpha_texels
    const size_t n = (size_t)tw * th;
    bool alpha = n >= 512 * 512;
    for (size_t i = 0; alpha && i < n; ++i) {
        const uint8_t* p = &tex[4 * i];
        alpha = p[0] == p[1] && p[0] == p[2] && p[0] == p[3];
    }
    std::vector<uint8_t> packed;
    if (alpha) {
        std::vector<uint8_t> one(n);
        for (size_t i = 0; i < n; ++i) one[i] = tex[4 * i];
        lz_compress(&one[0], n, packed);
    } else {
        lz_compress(&tex[0], tex.size(), packed);
    }
    float rx = (float)w / (float)tw, ry = (float)h / (float)th;
    fields[0] = w; fields[1] = h; fields[2] = tw; fields[3] = th; fields[4] = 8;
    memcpy(&fields[5], &rx, 4);
    memcpy(&fields[6], &ry, 4);
    fields[7] = alpha ? 1 : 0;
    uint8_t* out = (uint8_t*)malloc(packed.size() ? packed.size() : 1);
    if (!out) return 0;
    if (!packed.empty()) memcpy(out, &packed[0], packed.size());
    *outLen = packed.size();
    return out;
}

// unpacks a packed image (the check against the runtime's dumps): false when it does not fill n bytes
EXPORT int ip_unpack(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t n) {
    return lz_decompress(src, srcLen, dst, n) ? 1 : 0;
}

EXPORT void ip_free(uint8_t* p) { free(p); }
