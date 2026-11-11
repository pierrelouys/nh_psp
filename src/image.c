#include "app.h"
#include <stdarg.h>
#include <jpeglib.h>
#include <png.h>
#include <gif_lib.h>
#include <setjmp.h>
#include "../third_party/tiny_webp.h"

typedef struct { const unsigned char *p; size_t len, pos; } PngMem;
static char g_image_error[256];
static void image_set_error(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vsnprintf(g_image_error, sizeof(g_image_error), fmt, ap); va_end(ap);
}
const char *image_last_error(void) { return g_image_error[0] ? g_image_error : "none"; }
const char *image_detect_type(const unsigned char *data, size_t len) {
    if (!data || !len) return "empty";
    if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8) return "jpeg";
    if (len >= 8 && !png_sig_cmp(data, 0, 8)) return "png";
    if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) return "webp";
    if (len >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)) return "gif";
    return "unknown";
}
static jmp_buf g_jpeg_jmp;
static void jpeg_error_exit(j_common_ptr cinfo) { (void)cinfo; longjmp(g_jpeg_jmp, 1); }

static uint32_t *load_jpeg_mem(const unsigned char *data, size_t len, int *outw, int *outh, int max_w, int max_h) {
    struct jpeg_decompress_struct c; struct jpeg_error_mgr base;
    c.err = jpeg_std_error(&base); base.error_exit = jpeg_error_exit;
    if (setjmp(g_jpeg_jmp)) { image_set_error("JPEG decoder signalled an error"); jpeg_destroy_decompress(&c); return NULL; }
    jpeg_create_decompress(&c); jpeg_mem_src(&c, data, len);
    if (jpeg_read_header(&c, TRUE) != JPEG_HEADER_OK) { image_set_error("JPEG header rejected"); jpeg_destroy_decompress(&c); return NULL; }
    c.out_color_space = JCS_RGB; c.scale_num = 1; c.scale_denom = 1;
    if (max_w > 0 && max_h > 0)
        while ((c.image_width / c.scale_denom > max_w || c.image_height / c.scale_denom > max_h) && c.scale_denom < 8) c.scale_denom *= 2;
    while ((unsigned long)c.image_width * (unsigned long)c.image_height / ((unsigned long)c.scale_denom * c.scale_denom) > 2400000UL && c.scale_denom < 8) c.scale_denom *= 2;
    jpeg_start_decompress(&c);
    int w=(int)c.output_width,h=(int)c.output_height;
    uint32_t *pix=(uint32_t*)malloc((size_t)w*h*4); unsigned char *row=(unsigned char*)malloc((size_t)w*3);
    if(!pix||!row){image_set_error("JPEG output allocation failed");free(pix);free(row);jpeg_destroy_decompress(&c);return NULL;}
    while(c.output_scanline<c.output_height){JSAMPROW r=row;jpeg_read_scanlines(&c,&r,1);int y=(int)c.output_scanline-1;for(int x=0;x<w;x++){unsigned char*q=row+x*3;pix[y*w+x]=0xFF000000u|((uint32_t)q[2]<<16)|((uint32_t)q[1]<<8)|q[0];}}
    free(row);jpeg_finish_decompress(&c);jpeg_destroy_decompress(&c);*outw=w;*outh=h;return pix;
}

static void png_read_mem(png_structp png, png_bytep out, png_size_t n) {
    PngMem *m=(PngMem*)png_get_io_ptr(png);
    if(!m || m->pos+n>m->len){png_error(png,"short read");return;}
    memcpy(out,m->p+m->pos,n);m->pos+=n;
}

static uint32_t *load_png_mem(const unsigned char *data,size_t len,int*outw,int*outh,int max_w,int max_h){
    if(len<8||png_sig_cmp((png_const_bytep)data,0,8)){image_set_error("PNG signature rejected");return NULL;}
    png_structp png=png_create_read_struct(PNG_LIBPNG_VER_STRING,NULL,NULL,NULL);if(!png){image_set_error("PNG read struct allocation failed");return NULL;}
    png_infop info=png_create_info_struct(png);if(!info){image_set_error("PNG info struct allocation failed");png_destroy_read_struct(&png,NULL,NULL);return NULL;}
    if(setjmp(png_jmpbuf(png))){image_set_error("PNG decoder signalled an error");png_destroy_read_struct(&png,&info,NULL);return NULL;}
    PngMem mem={data,len,0};png_set_read_fn(png,&mem,png_read_mem);png_read_info(png,info);
    png_uint_32 w,h;int depth,type,interlace;png_get_IHDR(png,info,&w,&h,&depth,&type,&interlace,NULL,NULL);
    if(interlace!=PNG_INTERLACE_NONE){image_set_error("PNG interlaced image is unsupported");png_destroy_read_struct(&png,&info,NULL);return NULL;}
    png_set_strip_16(png);if(type==PNG_COLOR_TYPE_PALETTE)png_set_palette_to_rgb(png);if(type==PNG_COLOR_TYPE_GRAY&&depth<8)png_set_expand_gray_1_2_4_to_8(png);if(png_get_valid(png,info,PNG_INFO_tRNS))png_set_tRNS_to_alpha(png);if(type==PNG_COLOR_TYPE_GRAY||type==PNG_COLOR_TYPE_GRAY_ALPHA)png_set_gray_to_rgb(png);if(type==PNG_COLOR_TYPE_RGB||type==PNG_COLOR_TYPE_GRAY)png_set_add_alpha(png,0xFF,PNG_FILLER_AFTER);png_read_update_info(png,info);
    int step=1;if(max_w>0&&max_h>0)while(((int)w/step>max_w||(int)h/step>max_h)&&step<16)step*=2;while(((unsigned long)w*h)/((unsigned long)step*step)>2400000UL&&step<16)step*=2;
    int rw=(int)w/step;if(rw<1)rw=1;int rh=(int)h/step;if(rh<1)rh=1;png_size_t rb=png_get_rowbytes(png,info);png_bytep row=(png_bytep)malloc(rb);uint32_t*pix=(uint32_t*)malloc((size_t)rw*rh*4);if(!row||!pix){free(row);free(pix);png_destroy_read_struct(&png,&info,NULL);return NULL;}
    for(png_uint_32 sy=0;sy<h;sy++){png_read_row(png,row,NULL);if(sy%(png_uint_32)step)continue;int y=(int)(sy/step);for(int x=0;x<rw;x++){int sx=x*step;if(sx>=(int)w)sx=(int)w-1;unsigned char*q=row+(size_t)sx*4;pix[y*rw+x]=((uint32_t)q[3]<<24)|((uint32_t)q[2]<<16)|((uint32_t)q[1]<<8)|q[0];}}
    free(row);png_read_end(png,NULL);png_destroy_read_struct(&png,&info,NULL);*outw=rw;*outh=rh;return pix;
}


static uint32_t *load_webp_mem(const unsigned char *data,size_t len,int*outw,int*outh,int max_w,int max_h){
    if(len<16 || memcmp(data,"RIFF",4)!=0 || memcmp(data+8,"WEBP",4)!=0) return NULL;
    if(len<21 || memcmp(data+12,"VP8 ",4)!=0) return NULL; /* lossy VP8 only */
    int w=0,h=0,lossless=0,alpha=0;
    if(!twp_get_info_from_memory((void*)data,(int)len,&w,&h,&lossless,&alpha)){
        image_set_error("WebP header/info parse failed");
        return NULL;
    }
    if(lossless){
        image_set_error("WebP is lossless and this decoder path rejects lossless input");
        return NULL;
    }
    if(w<=0||h<=0 || (unsigned long)w*(unsigned long)h>2400000UL){
        image_set_error("WebP dimensions rejected: %dx%d",w,h);
        return NULL;
    }
    int dw=w,dh=h;
    (void)max_w; (void)max_h;
    unsigned char *rgba=twp_read_from_memory((void*)data,(int)len,&dw,&dh,twp_FORMAT_RGBA,twp_FLAG_SKIP_LOOP_FILTER);
    if(!rgba){
        image_set_error("WebP pixel decode failed: decoded dimensions %dx%d",w,h);
        return NULL;
    }
    uint32_t *pix=(uint32_t*)rgba;
    for(int y=dh-1;y>=0;y--){
        for(int x=dw-1;x>=0;x--){
            const unsigned char *q=rgba+((size_t)y*(size_t)dw+(size_t)x)*4;
            pix[(size_t)y*(size_t)dw+x]=0xFF000000u|((uint32_t)q[2]<<16)|((uint32_t)q[1]<<8)|q[0];
        }
    }
    *outw=dw; *outh=dh;
    return pix;
}

static int read_file(const char *path,unsigned char**data,size_t*len){FILE*fp=fopen(path,"rb");if(!fp)return 0;fseek(fp,0,SEEK_END);long n=ftell(fp);fseek(fp,0,SEEK_SET);if(n<=0||n>14*1024*1024){fclose(fp);return 0;}unsigned char*p=(unsigned char*)malloc((size_t)n);if(!p){fclose(fp);return 0;}if(fread(p,1,(size_t)n,fp)!=(size_t)n){free(p);fclose(fp);return 0;}fclose(fp);*data=p;*len=(size_t)n;return 1;}

static int image_load_memory_impl(const unsigned char *data,size_t len,uint32_t**pixels,int*w,int*h,int max_w,int max_h){
    if(pixels)*pixels=NULL; if(w)*w=0; if(h)*h=0; g_image_error[0]=0;
    if(!data||!len){image_set_error("no input bytes");return 0;}
    image_set_error("unknown image format");
    if(len>=2&&data[0]==0xFF&&data[1]==0xD8){
        image_set_error("JPEG decoder failed");
        if(pixels)*pixels=load_jpeg_mem(data,len,w,h,max_w,max_h);
        if(pixels && *pixels) { g_image_error[0]=0; return 1; }
        return 0;
    }
    if(len>=8&&!png_sig_cmp(data,0,8)){
        image_set_error("PNG decoder failed");
        if(pixels)*pixels=load_png_mem(data,len,w,h,max_w,max_h);
        if(pixels && *pixels) { g_image_error[0]=0; return 1; }
        return 0;
    }
    if(len>=16 && memcmp(data,"RIFF",4)==0 && memcmp(data+8,"WEBP",4)==0){
        int ww=0,hh=0,lossless=0,alpha=0;
        if(!twp_get_info_from_memory((void*)data,(int)len,&ww,&hh,&lossless,&alpha)){
            image_set_error("WebP header/info parse failed");
            return 0;
        }
        image_set_error("WebP info: %dx%d lossless=%d alpha=%d",ww,hh,lossless,alpha);
        if(lossless){image_set_error("WebP is lossless and this decoder path rejects lossless input: %dx%d",ww,hh);return 0;}
        if(ww<=0||hh<=0){image_set_error("WebP dimensions invalid: %dx%d",ww,hh);return 0;}
        unsigned char *rgba=twp_read_from_memory((void*)data,(int)len,&ww,&hh,twp_FORMAT_RGBA,0);
        if(!rgba){image_set_error("WebP pixel decode failed after info: %dx%d",ww,hh);return 0;}
        int step=1;
        if(max_w>0&&max_h>0)while((ww/step>max_w||hh/step>max_h)&&step<8)step*=2;
        while(((unsigned long long)ww*hh)/((unsigned long long)step*step)>2400000ULL&&step<8)step*=2;
        int rw=ww/step;if(rw<1)rw=1;int rh=hh/step;if(rh<1)rh=1;
        image_set_error("WebP decoded RGBA: src=%dx%d step=%d dst=%dx%d rgba_bytes=%lu",ww,hh,step,rw,rh,(unsigned long)((size_t)ww*(size_t)hh*4));

        /* When no downsampling is required, convert the decoder's RGBA buffer
           in-place. This avoids requesting a second full image-sized buffer.
           For step > 1, retain the separate output allocation because an
           in-place vertical decimation would overwrite source rows that have
           not yet been consumed. */
        if(step==1){
            uint32_t *out=(uint32_t*)rgba;
            for(int y=hh-1;y>=0;y--){
                for(int x=ww-1;x>=0;x--){
                    const unsigned char *q=rgba+((size_t)y*(size_t)ww+(size_t)x)*4;
                    out[(size_t)y*(size_t)ww+(size_t)x]=((uint32_t)q[3]<<24)|((uint32_t)q[2]<<16)|((uint32_t)q[1]<<8)|q[0];
                }
            }
            *pixels=out;*w=rw;*h=rh;g_image_error[0]=0;return 1;
        }

        size_t out_bytes=(size_t)rw*(size_t)rh*4;
        uint32_t *out=(uint32_t*)malloc(out_bytes);
        if(!out){
            image_set_error("WebP output allocation failed: src=%dx%d step=%d dst=%dx%d output_bytes=%lu rgba_bytes=%lu",ww,hh,step,rw,rh,(unsigned long)out_bytes,(unsigned long)((size_t)ww*(size_t)hh*4));
            free(rgba);
            return 0;
        }
        for(int y=0;y<rh;y++){
            int sy=y*step;if(sy>=hh)sy=hh-1;
            for(int x=0;x<rw;x++){
                int sx=x*step;if(sx>=ww)sx=ww-1;
                const unsigned char*q=rgba+((size_t)sy*(size_t)ww+(size_t)sx)*4;
                out[(size_t)y*(size_t)rw+(size_t)x]=((uint32_t)q[3]<<24)|((uint32_t)q[2]<<16)|((uint32_t)q[1]<<8)|q[0];
            }
        }
        free(rgba);*pixels=out;*w=rw;*h=rh;g_image_error[0]=0;return 1;
    }
    if(len>=6 && (memcmp(data,"GIF87a",6)==0 || memcmp(data,"GIF89a",6)==0)){image_set_error("GIF format detected but GIF decoding is not implemented");return 0;}
    image_set_error("unknown image signature"); return 0;
}

int image_load_memory(const unsigned char *data,size_t len,uint32_t**pixels,int*w,int*h,int max_w,int max_h){
    unsigned int t0=nh_ms();
    nh_diag("DECODE start type=%s bytes=%lu max=%dx%d",image_detect_type(data,len),(unsigned long)len,max_w,max_h);
    int ok=image_load_memory_impl(data,len,pixels,w,h,max_w,max_h);
    if(ok)nh_diag("DECODE ok in %ums -> %dx%d (%lu KB of pixels)",nh_ms()-t0,w?*w:0,h?*h:0,(unsigned long)((w&&h)?((size_t)*w*(size_t)*h*4/1024):0));
    else nh_diag("DECODE FAILED in %ums: %s",nh_ms()-t0,image_last_error());
    nh_diag_mem("after-decode");
    return ok;
}
int image_load_fit(const char*path,uint32_t**pixels,int*w,int*h){unsigned char*d=NULL;size_t n=0;if(!read_file(path,&d,&n))return 0;int ok=image_load_memory(d,n,pixels,w,h,480,272);free(d);return ok;}
void image_free(uint32_t*pixels){free(pixels);}
