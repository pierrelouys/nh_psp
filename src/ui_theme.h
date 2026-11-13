#pragma once
#include <stdint.h>

/* Flat 2000s-era PSP homebrew palette: black field, white text, red cursor,
 * and yellow highlights. No gradients, rounded surfaces, or modern cards. */
#define UI_COLOR_BG       0xFF000000u
#define UI_COLOR_FG       0xFFFFFFFFu
#define UI_COLOR_SUB      0xFFB8B8B8u
#define UI_COLOR_MUTED    0xFF777777u
#define UI_COLOR_ACCENT   0xFFFF3030u
#define UI_COLOR_ALT      0xFFFFFF00u
#define UI_COLOR_LINE     0xFF484848u
#define UI_COLOR_BAR      0xFF202020u
