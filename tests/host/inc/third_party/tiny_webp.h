#pragma once
#define twp_FORMAT_YUV 1
#define twp_FORMAT_RGBA 2
#define twp_FLAG_SKIP_LOOP_FILTER 1
int twp_get_info_from_memory(void*,int,int*,int*,int*,int*);
unsigned char *twp_read_from_memory(void*,int,int*,int*,int,int);
void twp_unpack_yuv(unsigned char*,int,int,unsigned char**,unsigned char**,unsigned char**,unsigned char**,int*,int*,int*);
