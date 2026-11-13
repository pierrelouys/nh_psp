#pragma once
#include <stdint.h>
extern const unsigned char hankaku_font10[1600];
extern const unsigned short zenkaku_font10[68770];
#define NAGA10_HALF_GLYPHS 160U
#define NAGA10_FULL_GLYPHS 6877U
typedef struct { uint16_t codepoint; uint16_t glyph; uint8_t width; } Naga10Map;
extern const Naga10Map naga10_unicode_map[];
extern const unsigned int naga10_unicode_map_count;
