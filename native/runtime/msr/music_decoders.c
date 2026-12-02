/* The music mods' decoders (externals/audio-decoders), compiled here once with their own warnings off (native/CMakeLists.txt):
 * music.cpp uses their declarations only. */
#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"
#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"
#include "stb_vorbis.c"
