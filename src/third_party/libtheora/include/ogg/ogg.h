/* The part of libogg's ogg/ogg.h that libtheora 1.1.1's decoder uses: its integer types and ogg_packet (isaac360
   feeds the decoder packets itself, src/recomp/hle_theora.cpp; no libogg is linked). */
#ifndef ISAAC360_OGG_H
#define ISAAC360_OGG_H
#include <stdint.h>
#include <stdlib.h>

/* libogg's os_types.h allocator names */
#define _ogg_malloc malloc
#define _ogg_calloc calloc
#define _ogg_realloc realloc
#define _ogg_free free

typedef int16_t ogg_int16_t;
typedef uint16_t ogg_uint16_t;
typedef int32_t ogg_int32_t;
typedef uint32_t ogg_uint32_t;
typedef int64_t ogg_int64_t;

typedef struct {
    unsigned char* packet;
    long bytes;
    long b_o_s;
    long e_o_s;
    ogg_int64_t granulepos;
    ogg_int64_t packetno;
} ogg_packet;

#endif
