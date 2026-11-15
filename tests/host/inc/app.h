#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <pspkernel.h>
int me_start(void);
typedef struct ImageAsync ImageAsync;
ImageAsync *image_async_begin(const unsigned char*,size_t,int,int); int image_async_poll(ImageAsync*,uint32_t**,int*,int*);
int image_load_memory(const unsigned char*,size_t,uint32_t**,int*,int*,int,int);
const char *image_last_error(void);
void ui_loading_note(const char*); void http_set_activity(const char*);
unsigned int nh_ms(void); void nh_diag(const char*,...); void nh_diag_mem(const char*); void ui_bitmap_scale_cache_invalidate(void);
