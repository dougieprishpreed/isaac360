// The game's videos on a host Theora decoder (translate.py HOST, docs/RECOMP_PLAN.md). isaac-ng.exe plays its
// cutscenes (960x540 at 24-30 frames a second) with theoraplayer on libtheora 1.2.0alpha and libyuv, all on one
// worker thread. Translated, that thread could not keep up on the console (boot 34: 97% busy; libyuv's
// I422ToRGB24Row_C half of it, libtheora's decode the rest), so the video dropped frames.
//
// Here libtheora 1.1.1's decoder (src/third_party/libtheora) decodes instead: the game's th_decode_headerin and
// th_decode_alloc still run (their guest state keeps answering th_granule_frame and th_granule_time), and the same
// header packets go to a host decoder made beside each game decoder; th_decode_packetin then decodes on the host
// alone, and th_decode_ycbcr_out hands the game the host's frame, copied into a guest buffer, top row first. Theora's
// decoding is fully specified and the game's player never turns post-processing on (its only th_decode_ctl request
// is TH_DECCTL_SET_GRANPOS), so the frames are the same. A decoder whose headers the host missed stays the game's.
// The row conversion to 24-bit RGB (libyuv's I422ToRGB24Row_C, the C path the game's CPU check picks) is native
// too, with the game's own constants. ISAAC360_THEORA=0 leaves both to the game's code.
#include "runtime.h"
#include <map>
#include <mutex>
#include <set>
#include <string.h>
#include <stdlib.h>
extern "C" {
#include "theora/theoradec.h"
}

extern "C" void F_adffc0(X86* c);                   // th_decode_headerin (translated)
extern "C" void F_ade980(X86* c);                   // th_decode_alloc
extern "C" void F_adebd0(X86* c);                   // th_decode_packetin
extern "C" void F_adf8c0(X86* c);                   // th_decode_ycbcr_out

namespace {
struct Headers {
    th_info info;
    th_comment tc;
    th_setup_info* setup;
};
struct Dec {
    th_dec_ctx* ctx;
    uint32_t frame, frameBytes;                     // the guest buffer the planes are copied to
};

std::mutex g_lock;
std::map<uint32_t, Headers*> g_headers;             // the game's th_info -> the host's headers
std::map<uint32_t, Dec> g_decs;                     // the game's th_dec_ctx -> the host's decoder
std::set<X86*> g_inner;                             // CPUs inside a wrapped call of the game's own function

bool theora_on() {
    static const bool on = !getenv("ISAAC360_THEORA") || atoi(getenv("ISAAC360_THEORA")) != 0;
    return on;
}

// ISAAC360_THEORA_CHECK=1: the game's decoder decodes each packet too, and each frame's planes are compared byte for
// byte with the host's (a "theora check" line every 300 frames and at the first difference)
bool theora_check() {
    static const bool on = getenv("ISAAC360_THEORA_CHECK") && atoi(getenv("ISAAC360_THEORA_CHECK")) != 0;
    return on;
}
uint64_t g_checkFrames = 0, g_checkBad = 0, g_checkBytes = 0;

// runs the game's function (its hook declines the nested call); false if this CPU is already inside it
bool run_game(X86* c, void (*fn)(X86*)) {
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (g_inner.count(c)) return false;
        g_inner.insert(c);
    }
    fn(c);
    std::lock_guard<std::mutex> l(g_lock);
    g_inner.erase(c);
    return true;
}

bool inside(X86* c) {
    std::lock_guard<std::mutex> l(g_lock);
    return g_inner.count(c) != 0;
}

// a guest ogg_packet (packet, bytes, b_o_s, e_o_s, granulepos, packetno: 32 bytes) for the host decoder
ogg_packet host_packet(uint32_t op) {
    ogg_packet p;
    p.packet = g_mem + RD32(op);
    p.bytes = (long)RD32(op + 4);
    p.b_o_s = (long)RD32(op + 8);
    p.e_o_s = (long)RD32(op + 12);
    p.granulepos = (ogg_int64_t)RD64(op + 16);
    p.packetno = (ogg_int64_t)RD64(op + 24);
    return p;
}

void drop_headers(Headers* h) {
    th_setup_free(h->setup);
    th_comment_clear(&h->tc);
    th_info_clear(&h->info);
    delete h;
}
}  // namespace

// th_decode_headerin(info, tc, setup, op), cdecl: the game's, then the same packet to the host's headers for that
// th_info (an identification header, 0x80, starts them again)
extern "C" int hle_theora_headerin(X86* c) {
    if (!theora_on() || inside(c)) return 0;
    uint32_t info = ARG(c, 0), op = ARG(c, 3);
    run_game(c, F_adffc0);
    int game = (int)c->r[0];
    if (!info || !op || !RD32(op) || (int32_t)RD32(op + 4) <= 0) return 1;
    ogg_packet p = host_packet(op);
    std::lock_guard<std::mutex> l(g_lock);
    Headers*& h = g_headers[info];
    if (p.packet[0] == 0x80 || !h) {
        if (h) drop_headers(h);
        h = new Headers;
        th_info_init(&h->info);
        th_comment_init(&h->tc);
        h->setup = 0;
    }
    int host = th_decode_headerin(&h->info, &h->tc, &h->setup, &p);
    if (host != game) {
        static int logged = 0;
        if (logged++ < 4) recomp_log("theora: a header packet gave %d on the host and %d in the game", host, game);
    }
    return 1;
}

// th_decode_alloc(info, setup), cdecl: the game's decoder, and a host one from that th_info's headers
extern "C" int hle_theora_alloc(X86* c) {
    if (!theora_on() || inside(c)) return 0;
    uint32_t info = ARG(c, 0);
    run_game(c, F_ade980);
    uint32_t dec = c->r[0];
    if (!dec) return 1;
    std::lock_guard<std::mutex> l(g_lock);
    std::map<uint32_t, Headers*>::iterator it = g_headers.find(info);
    if (it == g_headers.end() || !it->second->setup) {
        recomp_log("theora: a decoder without the host's headers stays the game's");
        return 1;
    }
    th_dec_ctx* ctx = th_decode_alloc(&it->second->info, it->second->setup);
    if (!ctx) {
        recomp_log("theora: the host's th_decode_alloc failed; the game's decoder stays");
        return 1;
    }
    Dec& d = g_decs[dec];
    if (d.ctx) th_decode_free(d.ctx);
    d.ctx = ctx;
    static int logged = 0;
    if (logged++ < 4)
        recomp_log("theora: a %ux%u video at %u/%u frames a second decodes on the host", it->second->info.pic_width,
                   it->second->info.pic_height, it->second->info.fps_numerator, it->second->info.fps_denominator);
    return 1;
}

// th_decode_free(dec), cdecl: the host's goes first, then the game's runs
extern "C" int hle_theora_free(X86* c) {
    if (!theora_on()) return 0;
    uint32_t dec = ARG(c, 0);
    std::lock_guard<std::mutex> l(g_lock);
    std::map<uint32_t, Dec>::iterator it = g_decs.find(dec);
    if (it != g_decs.end()) {
        th_decode_free(it->second.ctx);
        if (it->second.frame) guest_free(it->second.frame);
        g_decs.erase(it);
    }
    return 0;
}

// th_decode_ctl(dec, req, buf, size), cdecl: requests that set something reach the host's decoder too; the game's
// runs as before and answers
extern "C" int hle_theora_ctl(X86* c) {
    if (!theora_on()) return 0;
    uint32_t dec = ARG(c, 0), req = ARG(c, 1), buf = ARG(c, 2), size = ARG(c, 3);
    std::lock_guard<std::mutex> l(g_lock);
    std::map<uint32_t, Dec>::iterator it = g_decs.find(dec);
    if (it == g_decs.end() || !buf) return 0;
    if (req == TH_DECCTL_SET_GRANPOS && size == 8) {
        ogg_int64_t g = (ogg_int64_t)RD64(buf);
        th_decode_ctl(it->second.ctx, req, &g, sizeof(g));
    } else if ((req == TH_DECCTL_SET_PPLEVEL || req == TH_DECCTL_SET_TELEMETRY_MBMODE ||
                req == TH_DECCTL_SET_TELEMETRY_MV || req == TH_DECCTL_SET_TELEMETRY_QI ||
                req == TH_DECCTL_SET_TELEMETRY_BITS) && size == 4) {
        int v = (int)RD32(buf);
        th_decode_ctl(it->second.ctx, req, &v, sizeof(v));
    } else if (req != TH_DECCTL_GET_PPLEVEL_MAX && req != TH_DECCTL_SET_GRANPOS) {
        static int logged = 0;
        if (logged++ < 4) recomp_log("theora: th_decode_ctl request %u (size %u) not passed to the host", req, size);
    }
    return 0;
}

// th_decode_packetin(dec, op, granpos), cdecl: the host's decoder alone
extern "C" int hle_theora_packetin(X86* c) {
    if (!theora_on() || inside(c)) return 0;
    uint32_t dec = ARG(c, 0), op = ARG(c, 1), gp = ARG(c, 2);
    th_dec_ctx* ctx = 0;
    {
        std::lock_guard<std::mutex> l(g_lock);
        std::map<uint32_t, Dec>::iterator it = g_decs.find(dec);
        if (it == g_decs.end()) return 0;
        ctx = it->second.ctx;
    }
    int game = 0;
    if (theora_check()) {
        uint32_t esp = c->r[4];
        run_game(c, F_adebd0);
        game = (int)c->r[0];
        c->r[4] = esp;                              // as at the call: the host's result below returns from it
    }
    int r = TH_EFAULT;
    if (op) {
        ogg_packet p = host_packet(op);
        if (!RD32(op)) p.packet = 0;
        ogg_int64_t granpos = 0;
        r = th_decode_packetin(ctx, &p, gp ? &granpos : 0);
        if (gp) WR64(gp, (uint64_t)granpos);
    }
    if (theora_check() && r != game) {
        static int logged = 0;
        if (logged++ < 8) recomp_log("theora check: a packet gave %d on the host and %d in the game", r, game);
    }
    RET_CDECL(c, (uint32_t)r);
    return 1;
}

// th_decode_ycbcr_out(dec, ycbcr), cdecl: the host's frame, its three planes copied top row first into the decoder's
// guest buffer, described in the game's th_ycbcr_buffer (width, height, stride, data for each plane)
extern "C" int hle_theora_ycbcr_out(X86* c) {
    if (!theora_on() || inside(c)) return 0;
    uint32_t dec = ARG(c, 0), out = ARG(c, 1);
    std::lock_guard<std::mutex> l(g_lock);
    std::map<uint32_t, Dec>::iterator it = g_decs.find(dec);
    if (it == g_decs.end()) return 0;
    if (!out) {
        RET_CDECL(c, (uint32_t)TH_EFAULT);
        return 1;
    }
    th_ycbcr_buffer yb;
    th_decode_ycbcr_out(it->second.ctx, yb);
    if (theora_check()) {
        uint32_t esp = c->r[4];
        th_dec_ctx* ctx = it->second.ctx;
        g_lock.unlock();
        run_game(c, F_adf8c0);
        g_lock.lock();
        c->r[4] = esp;
        uint64_t bad = 0;
        for (int p = 0; p < 3; ++p) {
            int w = (int)RD32(out + 16 * p), h = (int)RD32(out + 16 * p + 4), stride = (int)RD32(out + 16 * p + 8);
            uint32_t data = RD32(out + 16 * p + 12);
            if (w != yb[p].width || h != yb[p].height) {
                bad += (uint64_t)yb[p].width * yb[p].height;
                continue;
            }
            for (int y = 0; y < h; ++y) {
                const uint8_t* g = g_mem + data + (int64_t)y * stride;
                const uint8_t* hst = yb[p].data + (ptrdiff_t)y * yb[p].stride;
                for (int x = 0; x < w; ++x) bad += g[x] != hst[x];
            }
            g_checkBytes += (uint64_t)w * h;
        }
        (void)ctx;
        ++g_checkFrames;
        if (bad) {
            ++g_checkBad;
            static int logged = 0;
            if (logged++ < 8) recomp_log("theora check: frame %llu differs in %llu bytes", (unsigned long long)g_checkFrames,
                                         (unsigned long long)bad);
        }
        if (g_checkFrames % 300 == 0)
            recomp_log("theora check: %llu frames compared (%llu MB), %llu differ", (unsigned long long)g_checkFrames,
                       (unsigned long long)(g_checkBytes >> 20), (unsigned long long)g_checkBad);
        it = g_decs.find(dec);
        if (it == g_decs.end()) return 0;
    }
    uint32_t need = 0;
    for (int p = 0; p < 3; ++p) need += (uint32_t)yb[p].width * (uint32_t)yb[p].height;
    Dec& d = it->second;
    if (need > d.frameBytes) {
        if (d.frame) guest_free(d.frame);
        d.frame = guest_malloc(need);
        d.frameBytes = d.frame ? need : 0;
        if (!d.frame) {
            recomp_log("theora: no guest memory for a %u-byte frame", need);
            RET_CDECL(c, (uint32_t)TH_EFAULT);
            return 1;
        }
    }
    uint32_t at = d.frame;
    for (int p = 0; p < 3; ++p) {
        uint32_t w = (uint32_t)yb[p].width, h = (uint32_t)yb[p].height;
        for (uint32_t y = 0; y < h; ++y) memcpy(g_mem + at + y * w, yb[p].data + (ptrdiff_t)y * yb[p].stride, w);
        WR32(out + 16 * p, w);
        WR32(out + 16 * p + 4, h);
        WR32(out + 16 * p + 8, w);
        WR32(out + 16 * p + 12, at);
        at += w * h;
    }
    RET_CDECL(c, 0);
    return 1;
}

namespace {
inline uint8_t clamp255(int32_t v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
}

// libyuv's I422ToRGB24Row_C(src_y, src_u, src_v, dst_rgb24, yuvconstants, width), cdecl, as the game's copy computes
// it (F_accdd0): per pixel y1 = (y * 0x0101 * yg) >> 16 (unsigned), then b, g, r = clamp((bias - uv terms + y1) >> 6)
// with the constants' signed bytes ub (+0), ug (+0x20), vg (+0x21), vr (+0x41) and words bb (+0x60), bg (+0x80),
// br (+0xA0), yg (+0xC0); bytes B, G, R; a u and v for each two pixels
extern "C" int hle_yuv_rgb24_row(X86* c) {
    if (!theora_on()) return 0;
    const uint8_t* sy = g_mem + ARG(c, 0);
    const uint8_t* su = g_mem + ARG(c, 1);
    const uint8_t* sv = g_mem + ARG(c, 2);
    uint8_t* dst = g_mem + ARG(c, 3);
    uint32_t k = ARG(c, 4);
    int width = (int)ARG(c, 5);
    const int ub = (int8_t)RD8(k), ug = (int8_t)RD8(k + 0x20), vg = (int8_t)RD8(k + 0x21), vr = (int8_t)RD8(k + 0x41);
    const int bb = (int16_t)RD16(k + 0x60), bg = (int16_t)RD16(k + 0x80), br = (int16_t)RD16(k + 0xa0);
    const int yg = (int16_t)RD16(k + 0xc0);
    for (int x = 0; x < width; ++x) {
        int u = su[x >> 1], v = sv[x >> 1];
        int32_t y1 = (int32_t)((uint32_t)(sy[x] * yg * 0x0101) >> 16);
        dst[0] = clamp255((bb - ub * u + y1) >> 6);
        dst[1] = clamp255((y1 - vg * v - ug * u + bg) >> 6);
        dst[2] = clamp255((y1 - vr * v + br) >> 6);
        dst += 3;
    }
    c->r[4] += 4;
    return 1;
}
