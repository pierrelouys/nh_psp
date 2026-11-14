#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
void ui_loading_note(const char*); void http_set_activity(const char*);
unsigned int nh_ms(void); void nh_diag(const char*,...); void nh_diag_mem(const char*); void ui_bitmap_scale_cache_invalidate(void);
