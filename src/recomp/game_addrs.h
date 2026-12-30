// Addresses in the game's isaac-ng.exe (Repentance+ v1.9.7.22) that the runtime calls, patches or reads, found from
// v1.9.7.17's with tools/recomp/port_version.py (and by hand where the code changed). 0: not found yet, and the
// feature that needs it stays off. translate.py's HOST and PATCHES tables hold the hooked functions' own.
#pragma once
#include <stdint.h>

namespace game {
// the program these addresses and the translated code were made from: its PE header's time stamp (runtime.cpp refuses
// any other; tools/convert/360convert.py checks the same one)
const uint32_t kExeStamp = 0x6b2e00d5;
// the Game object's pointer, and the boss intro ("versus" screen) in it: its sprite, and Sprite::Load (shims_warm.cpp)
// (the transition F_83dbf0, "[Frame %d] Starting room transition", at Game+0x1B83C as its callers pass it)
const uint32_t kGamePtr = 0xca3638, kIntro = 0x1b83c, kIntroSprite = 0x38, kSpriteLoaded = 0x109;
const uint32_t kSpriteLoad = 0x40d050;
// the game's own load time totals (ms, 64-bit; the low words are read): ANM2 loading and entity spawns (shims_gl.cpp's
// room lines), printed at its shutdown as "Total ANM2 loading time" and "Total entity spawn time" (F_6f4180)
const uint32_t kAnm2Total = 0xca8d38, kSpawnTotal = 0xcaa728;
// the archive reader (hle_archive.cpp): the stream's vtable (KAGE::Filesys::ArchivedFile) and its Seek, its next
// block, an entry's ISAAC keystream (seed, round, a block XORed) and miniz's tinfl_decompress
const uint32_t kStreamVtable = 0xbce230, kArchiveSeek = 0xa91450, kArchiveNextBlock = 0xa90ca0;
const uint32_t kIsaacSeed = 0xad2550, kIsaacRound = 0xad2610, kIsaacXor = 0xab2f20, kTinfl = 0xaae980;
// zlib's inflate and libpng's row unfiltering (hle_inflate.cpp, hle_png.cpp: their checks call the game's)
const uint32_t kInflate = 0xad89e0, kPngFilterRow = 0xadbd90, kPremultiply = 0xa8e3d0;
// stb_vorbis: vorbis_pump_first_frame (hle_vorbis.cpp)
const uint32_t kVorbisPumpFirstFrame = 0xace200;
// the engine's lock object (KAGE::Mutex): its vtable (shims_kernel32.cpp's lock and reference count hooks)
const uint32_t kMutexVtable = 0xbaeee8;
// stb_vorbis_get_samples_short_interleaved (hle_vorbis.cpp's ISAAC360_VORBIS_CHECK)
const uint32_t kVorbisGetSamples = 0xad1110;
// the player's vtable and Entity::SetColor (shims_looks.cpp's ISAAC360_TRACE_LOOKS)
const uint32_t kPlayerVtable = 0, kSetColor = 0;
// the engine's reference count add-ref (ISAAC360_BENCH)
const uint32_t kRefcountAdd = 0x40d940;
// the run's loading screen (shims_gl.cpp's load frames): the manager's pointer, its two pictures (texture objects with
// their GL names at kTextureName; F_96ebb0 loads them, v1.7.5 +0x4A364) and the frame counter the drawing alternates
// them by (F_96ef00: the second picture while the count mod 16 is 8 or more; v1.7.5 +0x4A230). v1.7.5: 0xBC9B0C, 0x78.
const uint32_t kManagerPtr = 0xca41dc, kLoadPictures = 0x4b0e4, kLoadCounter = 0x4ae94, kTextureName = 0x60;
// the job worker's loop (0xAADFA0, Repentance+'s worker thread): the return address of its queue lock's lock call;
// the worker object holds its flags at +0 (bit 1: stop), the queued count at +0x1C and the lock object at +0x20
// (shims_kernel32.cpp's idle wait). 0: not in this version.
const uint32_t kJobWorkerLockReturn = 0xaae007;
// the image cache (hle_image.cpp): KAGE::Graphics::ImagePng's vtable, the image's size setter (F_a343c0(w, h, w),
// thiscall, ret 0xC), the game's typed allocator (F_a44ce0(type, &size64), stdcall) and the decoder's settings byte
// (4: premultiplied alpha, 8: sRGB textures); translate.py HOST hooks the decode (F_a8c960) and the upload (F_a91e60)
const uint32_t kImagePngVtable = 0xbcdbf8, kImageSetSize = 0xa343c0, kTypedAlloc = 0xa44ce0, kDecoderSettings = 0xca8994;
// theoraplayer's TheoraVideoManager (the pointer at 0xCA7DA0): the decoded frames each new clip keeps ahead at +0x24
// (createVideoClip, F_ab3d10, reads it; F_ab56c0 sets it to 16 at start-up)
const uint32_t kVideoManagerPtr = 0xca7da0, kVideoPrecacheOff = 0x24;
}  // namespace game
