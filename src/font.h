#pragma once
#include <stdint.h>
int font_init(void);
void font_shutdown(void);
void font_draw(int x,int y,int scale,const char *s,uint32_t color);
void font_draw_rotated(int x,int y,int scale,const char *s,uint32_t color);
void font_draw_box(int x,int y,int w,int scale,const char *s,uint32_t color,int scroll_px);
void font_draw_box_wrap(int x,int y,int w,int scale,const char *s,uint32_t color,int scroll_px,int gap_px);
int font_width(int scale,const char *s);
int font_line_height(int scale);
int font_ascent(int scale);
void font_flush(uint32_t *draw_fb, int stride);
/* 1.5x single-line text (ASCII), for key caps etc. Nearest-neighbour from the 5x11 glyphs. */
void font_draw_big(int x,int y,const char *s,uint32_t color);
int font_width_big(const char *s);
int font_height_big(void);
