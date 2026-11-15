#define _DEFAULT_SOURCE 1
#include <unistd.h>
#include "app.h"
#include <time.h>
#include <jpeglib.h>
void ui_loading_note(const char*t){(void)t;} void http_set_activity(const char*t){(void)t;}
unsigned int nh_ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (unsigned)(t.tv_sec*1000+t.tv_nsec/1000000);}
void nh_diag(const char*f,...){ if(getenv("DIAG")){va_list a;va_start(a,f);vfprintf(stderr,f,a);fputc('\n',stderr);va_end(a);} }
void nh_diag_mem(const char*t){(void)t;} void ui_bitmap_scale_cache_invalidate(void){} void memprof_mark(const char*t){(void)t;}
int sceKernelDelayThread(unsigned us){usleep(us);return 0;}
int scePowerGetCpuClockFrequency(void){return 333;} int scePowerGetBusClockFrequency(void){return 166;}
int scePowerSetClockFrequency(int a,int b,int c){(void)a;(void)b;(void)c;return 0;} int scePowerSetCpuClockFrequency(int a){(void)a;return 0;} int scePowerSetBusClockFrequency(int a){(void)a;return 0;}
int sceJpegInitMJpeg(void){return -1;} int sceJpegFinishMJpeg(void){return 0;} int sceJpegCreateMJpeg(int a,int b){(void)a;(void)b;return -1;} int sceJpegDeleteMJpeg(void){return 0;}
int sceJpegDecodeMJpeg(unsigned char*a,unsigned b,void*c,int d){(void)a;(void)b;(void)c;(void)d;return -1;}
int sceUtilityLoadAvModule(int a){(void)a;return 0;} int sceUtilityUnloadAvModule(int a){(void)a;return 0;}
int twp_get_info_from_memory(void*a,int b,int*c,int*d,int*e,int*f){(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;return 0;}
unsigned char *twp_read_from_memory(void*a,int b,int*c,int*d,int e,int f){(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;return 0;}
void twp_unpack_yuv(unsigned char*a,int b,int c,unsigned char**d,unsigned char**e,unsigned char**f,unsigned char**g,int*h,int*i,int*j){(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;(void)h;(void)i;(void)j;}
int main(int argc,char**argv){
  FILE*f=fopen(argv[1],"rb"); fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
  unsigned char*d=malloc(n); if(fread(d,1,n,f)!=(size_t)n)return 2; fclose(f);
  me_start(); int mw=atoi(argv[2]),mh=atoi(argv[3]),w=0,h=0; uint32_t*px=0; int reps=argc>5?atoi(argv[5]):1; unsigned t0=nh_ms();
  int ok=0; for(int i=0;i<reps;i++){ if(px)free(px);
    if(getenv("ASYNC")){ ImageAsync*a=image_async_begin(d,n,mw,mh); if(!a){printf("ASYNC-REFUSED\n"); ok=image_load_memory(d,n,&px,&w,&h,mw,mh);} else { int r; while((r=image_async_poll(a,&px,&w,&h))==0) usleep(500); ok=r>0; if(!ok){printf("ASYNC-FAILED %s\n",image_last_error()); ok=image_load_memory(d,n,&px,&w,&h,mw,mh);} } }
    else ok=image_load_memory(d,n,&px,&w,&h,mw,mh);} unsigned t1=nh_ms();
  if(!ok){printf("FAIL %s\n",image_last_error());return 1;}
  FILE*o=fopen(argv[4],"wb"); fwrite(px,4,(size_t)w*h,o); fclose(o);
  printf("%d %d %.2f\n",w,h,(double)(t1-t0)/reps); return 0;}
struct jpeg_error_mgr *jpeg_std_error(struct jpeg_error_mgr*e){return e;}
void jpeg_create_decompress(struct jpeg_decompress_struct*c){(void)c;} void jpeg_mem_src(struct jpeg_decompress_struct*c,const unsigned char*d,unsigned long n){(void)c;(void)d;(void)n;}
int jpeg_read_header(struct jpeg_decompress_struct*c,int t){(void)c;(void)t;return 0;} void jpeg_start_decompress(struct jpeg_decompress_struct*c){(void)c;}
unsigned jpeg_read_scanlines(struct jpeg_decompress_struct*c,JSAMPROW*r,unsigned n){(void)c;(void)r;(void)n;return 0;} void jpeg_finish_decompress(struct jpeg_decompress_struct*c){(void)c;}
void jpeg_destroy_decompress(struct jpeg_decompress_struct*c){(void)c;} void jpeg_abort_decompress(struct jpeg_decompress_struct*c){(void)c;}
