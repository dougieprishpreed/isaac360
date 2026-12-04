// The game's OpenGL drawn with Vulkan (gl_vk.cpp): the console's renderer through vulkan4xenon, and on the PC
// (ISAAC360_GL=vk) the same code checked against the host driver's pass-through.
#ifndef ISAAC360_RECOMP_GL_VK_H
#define ISAAC360_RECOMP_GL_VK_H
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>
#include <stdint.h>
#include <memory>
#include <string>
#include <vector>
#include "runtime.h"

struct GlVkHooks {
    PFN_vkGetInstanceProcAddr getInstanceProcAddr;
    const char* surfaceExtension;      // 0: headless (frames are only read back)
    VkResult (*createSurface)(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR* out);
    bool validation;
};

// one program the game can link, converted by tools/recomp/shaders.py (build/recomp/gl_shaders.inc)
struct GlVkProgramDesc {
    uint64_t vsHash, fsHash;           // FNV-1a 64 of the sources the game hands glShaderSource
    const uint32_t* vs;
    uint32_t vsWords;
    const uint32_t* fs;
    uint32_t fsWords;
    const char* attribs;               // "name:location:components,..."
    const char* samplers;              // "name:binding,..."
    const char* uniforms;              // "name:offset:bytes,..." in the push constants
    const char* label;
};

void gl_vk_configure(const GlVkHooks& hooks);   // the platform, before recomp_run; turns the layer on
bool gl_vk_enabled();
uint64_t gl_vk_image_bytes();       // device memory held by images
uint64_t gl_vk_buffer_bytes();      // and by buffers (vertex, index, upload rings, read-backs)
// what the frames did so far, summed: images made, bytes uploaded, ms waited for the display (acquiring an image),
// for a frame's GPU work (its fence, two frames on) and for the GPU to finish (read-backs, full rings)
struct GlVkWork {
    uint32_t imagesMade;
    uint64_t uploaded;
    double waitAcquire, waitFence, waitIdle;
    double texMs, materializeMs;    // in glTexImage2D (converting and packing), making packed textures' images
    uint64_t texBytes;              // pixels glTexImage2D was given (as RGBA)
    double gpuMs;                   // the GPU's work on the frames timed (first to last command), and how many
    uint32_t gpuFrames;
    uint64_t readPixels;            // glReadPixels calls
    uint64_t readPixelsWaited;      // those that waited for the GPU
    uint64_t reused;                // textures given the image a file's earlier load had (the reload pool)
    double fillSprite, fillPlain, fillOther;   // ISAAC360_FILL_STATS: pixels the draws covered (sprites with their
                                               // effects, sprites drawn plain, the rest)
    uint32_t pipesMade;             // pipelines made (a draw's first use of a program and state), and their ms
    double pipeMs;
};
void gl_vk_work(GlVkWork* w);
// hle_image.cpp: the next glTexImage2D given the guest buffer buf (bytes long, RGBA) gets the pixels of the image
// file key, whose packed copy (lz.h) is packed: RGBA rows, or one byte a texel with alpha (Texture::alpha); filled:
// buf holds them too (false: a cached load left it unwritten, for the texture to take the packed copy or the file's
// earlier image). buf 0 clears it.
// the serial mode (gl_vk.cpp g_serial): each GPU command written to isaac360_serial.log and waited for; and a line of the
// game's own (its log, a script's prints) to that file while it is on
void gl_vk_serial(bool on);
void gl_vk_serial_note(const char* line);
// the flight recorder (gl_vk.cpp g_flight): the same lines into a ring a thread of its own writes to isaac360_flight.log
// every 20 ms, nothing waited for; the platform's part of its status lines (the GPU's registers, threads' heartbeats)
void gl_vk_flight(bool on);
void gl_vk_flight_status(void (*fn)(char* out, size_t size));
void gl_vk_next_pixels(uint32_t buf, uint32_t bytes, const std::string& key,
                       const std::shared_ptr<const std::vector<uint8_t> >& packed, bool filled, bool alpha = false);
double gl_vk_gpu_max_reset();       // the longest frame of GPU work since the last call
void gl_vk_gpu_trace_next();        // ISAAC360_PROFILE: stamp the next frame's draws one by one (gpu trace lines)
void gl_vk_memory_parts(uint64_t* lz, uint64_t* rawKept, uint64_t* packQueue, uint64_t* poolImages);
uint64_t gl_vk_packed_bytes();      // host memory held by packed texture pixels (gl_vk.cpp, lazy textures)
void gl_vk_write_texture_list();    // build/recomp/textures.txt
void gl_vk_write_stats();           // build/recomp/gl_stats.txt (ISAAC360_GL_STATS)
ShimFn gl_vk_shim(const std::string& name);
bool gl_vk_create_context();
void gl_vk_present();
void gl_vk_wait_idle();              // the GPU done with everything submitted (before a quit)
// the default framebuffer as BGRA rows, bottom row first (screenshots)
bool gl_vk_read_frame(std::vector<uint8_t>& bgra, int& w, int& h);
const char* gl_vk_take_effect_shot();    // ISAAC360_EFFECT_SHOTS: the effect whose picture is due, once (else null)
std::vector<uint32_t> gl_vk_targets(int w = 0, int h = 0);   // the textures the game renders to (of that size)
bool gl_vk_read_texture(uint32_t name, std::vector<uint8_t>& bgra, int& w, int& h);
void gl_vk_frame_counts(char* buf, size_t size);   // the last frame's passes and draws (frame lines)

// Frames drawn again (shims_gl.cpp's loading screen): while recording is on, each clear and draw of a frame is kept
// with the GL state it was made in and its vertices as packed, from the next present on. gl_vk_replay draws the last
// whole frame again in the middle of a later one, the texture names in from[] drawn as those in to[], presents it and
// puts the game's GL state back. It declines (false) a frame that drew bloom, named a texture or program that is
// gone, or renders into a texture the frame under way has rendered into.
void gl_vk_record_frames(bool on);
bool gl_vk_last_frame_samples(uint32_t texture);   // the last whole frame drew with it
bool gl_vk_texture_exists(uint32_t texture);
bool gl_vk_replay_waits();                   // a target's depth is in use: try the replay at a later chance
bool gl_vk_present_again();                  // the default framebuffer presented again mid-frame (the keep-alive)
bool gl_vk_replay(const uint32_t* from, const uint32_t* to, int n);

#endif
