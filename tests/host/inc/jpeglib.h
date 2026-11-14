#pragma once
#include <stddef.h>
#include <stdio.h>
typedef unsigned char *JSAMPROW; typedef int boolean; typedef struct jpeg_common_struct *j_common_ptr;
#define TRUE 1
#define JPEG_HEADER_OK 1
#define JCS_RGB 2
struct jpeg_error_mgr { void (*error_exit)(j_common_ptr); };
struct jpeg_decompress_struct { struct jpeg_error_mgr *err; unsigned image_width,image_height,output_width,output_height,output_scanline; int out_color_space,scale_num,scale_denom; };
struct jpeg_common_struct {int x;};
struct jpeg_error_mgr *jpeg_std_error(struct jpeg_error_mgr*);
void jpeg_create_decompress(struct jpeg_decompress_struct*); void jpeg_mem_src(struct jpeg_decompress_struct*,const unsigned char*,unsigned long);
int jpeg_read_header(struct jpeg_decompress_struct*,int); void jpeg_start_decompress(struct jpeg_decompress_struct*);
unsigned jpeg_read_scanlines(struct jpeg_decompress_struct*,JSAMPROW*,unsigned); void jpeg_finish_decompress(struct jpeg_decompress_struct*);
void jpeg_destroy_decompress(struct jpeg_decompress_struct*); void jpeg_abort_decompress(struct jpeg_decompress_struct*);
