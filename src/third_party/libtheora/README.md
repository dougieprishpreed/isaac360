libtheora 1.1.1's decoder (https://downloads.xiph.org/releases/theora/libtheora-1.1.1.tar.bz2, SHA-256
b6ae1ee2fa3d42ac489287d3ec34c5885730b1296f0801ae577a35193d3affbc), BSD licence (COPYING): the files the th_decode_*
API needs, unchanged, plus include/ogg/ogg.h, a stand-in for libogg's types. The game links libtheora 1.2.0alpha;
Theora's decoding is fully specified, and the game's player leaves post-processing off, so both give the same
frames. Used by src/recomp/hle_theora.cpp.
