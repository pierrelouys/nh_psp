#include "app.h"
#include "font.h"
#include "memprof.h"
#include <stdlib.h>
#include <pspge.h>

static uint32_t *g_draw_fb,*g_display_fb;
static uint32_t g_last_buttons;
static char g_msg_title[64],g_msg_body[256];
static int g_msg_screen;   /* 1 while the last thing drawn was a ui_message screen */

/* Resample caches live in unused EDRAM after the two framebuffers. Separate
 * small slots keep all gallery thumbnails warm; medium holds a detail cover;
 * large holds the reader viewport. No user heap is consumed. */
#define UI_SMALL_CACHE_SLOTS 6
#define UI_SMALL_CACHE_W 64
#define UI_SMALL_CACHE_H 88
#define UI_MEDIUM_CACHE_W 112
#define UI_MEDIUM_CACHE_H 168
#define UI_LARGE_CACHE_BYTES ((size_t)SCREEN_W*(size_t)SCREEN_H*sizeof(uint32_t))
#define UI_MEDIUM_CACHE_BYTES ((size_t)UI_MEDIUM_CACHE_W*(size_t)UI_MEDIUM_CACHE_H*sizeof(uint32_t))
#define UI_SMALL_CACHE_BYTES ((size_t)UI_SMALL_CACHE_W*(size_t)UI_SMALL_CACHE_H*sizeof(uint32_t))
#define UI_BITMAP_CACHE_BYTES (UI_LARGE_CACHE_BYTES+UI_MEDIUM_CACHE_BYTES+(UI_SMALL_CACHE_SLOTS*UI_SMALL_CACHE_BYTES))
typedef struct {
    const uint32_t *source;
    int pw,ph,sx,sy,sw,sh,x,y,w,h;
    unsigned long age;
    int valid;
    int rotated;
} UiBitmapCacheKey;
static uint32_t *g_bitmap_cache_large,*g_bitmap_cache_medium;
static uint32_t *g_bitmap_cache_small[UI_SMALL_CACHE_SLOTS];
static UiBitmapCacheKey g_bitmap_key_large,g_bitmap_key_medium;
static UiBitmapCacheKey g_bitmap_key_small[UI_SMALL_CACHE_SLOTS];
static unsigned long g_bitmap_cache_clock;
static size_t fb_bytes(void){return(size_t)FB_W*(size_t)SCREEN_H*sizeof(uint32_t);}
static uint32_t *framebuffer(void){return g_draw_fb;}
static unsigned int now_ms(void){return (unsigned int)(sceKernelGetSystemTimeLow()/1000u);}

/* Free-memory measurement: keep the allocation algorithm from the supplied
 * sample, including its dedicated 16 KiB user thread. The UI thread waits for
 * that worker at controlled idle/input boundaries, so application code does
 * not allocate while the probe temporarily occupies almost all free heap. */
#define FREE_MEM_MIB (1024U * 1024U)
#define FREE_MEM_POINTER_BATCH 10U
#define FREE_MEM_REFRESH_MS 1000U
static volatile uint32_t g_free_memory_worker_result;
static volatile int g_free_memory_worker_done;
static uint32_t g_free_memory_bytes;
static unsigned int g_free_memory_sample_ms;
static unsigned int g_free_memory_last_attempt_ms;
static int g_free_memory_valid;
static int g_free_memory_updates_enabled;
static int g_free_memory_probe_paused;

/* Exact largest-block search used in psp_free_memory/main.c. */
static uint32_t free_memory_find_largest_block(void){
    uint32_t accepted=0,step=FREE_MEM_MIB;
    while(step){
        uint32_t candidate=accepted+step;
        void *block=malloc((size_t)candidate);
        if(block){accepted=candidate;free(block);}
        else step>>=1;
    }
    return accepted;
}

/* Exact total-available strategy used in the supplied sample. */
static uint32_t free_memory_measure_total_available(void){
    void **blocks=NULL;
    uint32_t count=0,capacity=0,total=0;
    for(;;){
        if(count==capacity){
            uint32_t next=capacity+FREE_MEM_POINTER_BATCH;
            void **grown=(void**)realloc(blocks,(size_t)next*sizeof(*blocks));
            if(!grown)break;
            total+=(next-capacity)*(uint32_t)sizeof(*blocks);
            blocks=grown;
            capacity=next;
        }
        {
            uint32_t largest=free_memory_find_largest_block();
            void *block;
            if(!largest)break;
            block=malloc((size_t)largest);
            if(!block)break;
            blocks[count++]=block;
            total+=largest;
        }
    }
    while(count)free(blocks[--count]);
    free(blocks);
    return total;
}

static int free_memory_worker(SceSize args,void *argp){
    (void)args;(void)argp;
    g_free_memory_worker_result=free_memory_measure_total_available();
    g_free_memory_worker_done=1;
    return 0;
}

static void free_memory_refresh_if_due(int force){
    unsigned int now;
    SceUID worker;
    int start_result;
    if(!g_free_memory_updates_enabled || g_free_memory_probe_paused)return;
    if(!settings_show_free_memory()){
        g_free_memory_valid=0;
        g_free_memory_last_attempt_ms=0;
        return;
    }
    now=now_ms();
    if(!force){
        if(g_free_memory_last_attempt_ms &&
           (unsigned int)(now-g_free_memory_last_attempt_ms)<FREE_MEM_REFRESH_MS)return;
        if(g_free_memory_valid &&
           (unsigned int)(now-g_free_memory_sample_ms)<FREE_MEM_REFRESH_MS)return;
    }
    g_free_memory_last_attempt_ms=now;
    /* Never keep displaying an old value after a failed sampling attempt. */
    g_free_memory_valid=0;
    g_free_memory_worker_result=0;
    g_free_memory_worker_done=0;
    worker=sceKernelCreateThread("NHPSP FreeMem",free_memory_worker,32,0x4000,PSP_THREAD_ATTR_USER,NULL);
    if(worker<0)return;
    start_result=sceKernelStartThread(worker,0,NULL);
    if(start_result<0){sceKernelDeleteThread(worker);return;}

    /* Waiting here is intentional: the sample's worker performs a near-total
     * heap probe. This runs only at UI/input boundaries, after the displayed
     * frame is on screen. Independent app workers that allocate concurrently
     * (the parallel thumbnail batch) explicitly suspend sampling until joined. */
    while(!g_free_memory_worker_done)sceKernelDelayThread(1000);
    sceKernelWaitThreadEnd(worker,NULL);
    sceKernelDeleteThread(worker);
    if(g_free_memory_worker_result){
        g_free_memory_bytes=g_free_memory_worker_result;
        g_free_memory_sample_ms=now_ms();
        g_free_memory_valid=1;
    }
}

void ui_free_memory_refresh(void){free_memory_refresh_if_due(1);}
void ui_free_memory_probe_pause(void){g_free_memory_probe_paused=1;}
void ui_free_memory_probe_resume(void){if(g_free_memory_probe_paused){g_free_memory_probe_paused=0;g_free_memory_valid=0;g_free_memory_last_attempt_ms=0;}}

static void draw_free_memory_overlay(void){
    char label[32];
    int width,x;
    if(settings_tate_mode() || !settings_show_free_memory())return;
    if(g_free_memory_probe_paused){
        snprintf(label,sizeof(label),"FREE BUSY");
    }else if(g_free_memory_valid){
        unsigned int whole=g_free_memory_bytes/FREE_MEM_MIB;
        unsigned int hundredths=((g_free_memory_bytes%FREE_MEM_MIB)*100U)/FREE_MEM_MIB;
        snprintf(label,sizeof(label),"FREE %u.%02u MiB",whole,hundredths);
    }else snprintf(label,sizeof(label),"FREE --");
    width=font_width(1,label);x=SCREEN_W-6-width;if(x<2)x=2;
    font_draw_box(x,2,width,1,label,UI_COLOR_ALT,0);
}

int ui_free_memory_get(uint32_t *bytes){
    free_memory_refresh_if_due(0);
    if(!bytes || !g_free_memory_valid || g_free_memory_probe_paused || !settings_show_free_memory())return 0;
    *bytes=g_free_memory_bytes;
    return 1;
}

int ui_init(void){
    memprof_mark("ui-init-enter");
    sceDisplaySetMode(0,SCREEN_W,SCREEN_H);sceGuInit();
    uint8_t *edram=(uint8_t*)sceGeEdramGetAddr();if(!edram)return 0;
    g_display_fb=(uint32_t*)edram;g_draw_fb=(uint32_t*)(edram+fb_bytes());
    memset(g_display_fb,0,fb_bytes());memset(g_draw_fb,0,fb_bytes());sceKernelDcacheWritebackAll();
    if((size_t)sceGeEdramGetSize() >= fb_bytes()*2U + UI_BITMAP_CACHE_BYTES){
        uint8_t *cache=edram+fb_bytes()*2U;
        g_bitmap_cache_large=(uint32_t*)cache;
        g_bitmap_cache_medium=(uint32_t*)(cache+UI_LARGE_CACHE_BYTES);
        cache+=UI_LARGE_CACHE_BYTES+UI_MEDIUM_CACHE_BYTES;
        for(int i=0;i<UI_SMALL_CACHE_SLOTS;i++){
            g_bitmap_cache_small[i]=(uint32_t*)cache;
            cache+=UI_SMALL_CACHE_BYTES;
        }
    }else{
        g_bitmap_cache_large=g_bitmap_cache_medium=NULL;
        for(int i=0;i<UI_SMALL_CACHE_SLOTS;i++)g_bitmap_cache_small[i]=NULL;
    }
    ui_bitmap_scale_cache_invalidate();
    memprof_mark("ui-framebuffers-ready");
    if(!font_init())return 0;
    sceDisplaySetFrameBuf(g_display_fb,FB_W,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_NEXTFRAME);sceDisplayWaitVblankStart();
    ui_clear(0xFF0E0F12);ui_present();g_free_memory_updates_enabled=1;memprof_mark("first-frame-presented");return 1;
}
void ui_shutdown(void){sceDisplaySetFrameBuf(NULL,0,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_IMMEDIATE);font_shutdown();sceGuTerm();g_draw_fb=g_display_fb=NULL;g_bitmap_cache_large=g_bitmap_cache_medium=NULL;for(int i=0;i<UI_SMALL_CACHE_SLOTS;i++)g_bitmap_cache_small[i]=NULL;ui_bitmap_scale_cache_invalidate();}

void ui_bitmap_scale_cache_invalidate(void){
    memset(&g_bitmap_key_large,0,sizeof(g_bitmap_key_large));
    memset(&g_bitmap_key_medium,0,sizeof(g_bitmap_key_medium));
    memset(g_bitmap_key_small,0,sizeof(g_bitmap_key_small));
}
static int ui_bitmap_key_matches(const UiBitmapCacheKey *k,const uint32_t *pixels,
                                 int pw,int ph,int sx,int sy,int sw,int sh,
                                 int x,int y,int w,int h){
    return k->valid && !k->rotated && k->source==pixels && k->pw==pw && k->ph==ph &&
           k->sx==sx && k->sy==sy && k->sw==sw && k->sh==sh &&
           k->x==x && k->y==y && k->w==w && k->h==h;
}
static UiBitmapCacheKey *ui_bitmap_cache_slot(const uint32_t *pixels,int pw,int ph,
                                               int sx,int sy,int sw,int sh,
                                               int x,int y,int w,int h,
                                               uint32_t **buffer,int *hit){
    UiBitmapCacheKey *key=NULL;
    *buffer=NULL;*hit=0;
    if(w<=UI_SMALL_CACHE_W && h<=UI_SMALL_CACHE_H && g_bitmap_cache_small[0]){
        int choice=0;
        for(int i=0;i<UI_SMALL_CACHE_SLOTS;i++){
            UiBitmapCacheKey *k=&g_bitmap_key_small[i];
            if(ui_bitmap_key_matches(k,pixels,pw,ph,sx,sy,sw,sh,x,y,w,h)){choice=i;*hit=1;key=k;break;}
            if(!key || (!k->valid && g_bitmap_key_small[choice].valid) ||
               (k->valid==g_bitmap_key_small[choice].valid && k->age<g_bitmap_key_small[choice].age)){
                choice=i;key=k;
            }
        }
        *buffer=g_bitmap_cache_small[choice];
        key=&g_bitmap_key_small[choice];
    }else if(w<=UI_MEDIUM_CACHE_W && h<=UI_MEDIUM_CACHE_H && g_bitmap_cache_medium){
        key=&g_bitmap_key_medium;*buffer=g_bitmap_cache_medium;
        *hit=ui_bitmap_key_matches(key,pixels,pw,ph,sx,sy,sw,sh,x,y,w,h);
    }else if(w<=SCREEN_W && h<=SCREEN_H && g_bitmap_cache_large){
        key=&g_bitmap_key_large;*buffer=g_bitmap_cache_large;
        *hit=ui_bitmap_key_matches(key,pixels,pw,ph,sx,sy,sw,sh,x,y,w,h);
    }
    if(key && *hit)key->age=++g_bitmap_cache_clock;
    return key;
}
static void ui_bitmap_cache_store_key(UiBitmapCacheKey *key,const uint32_t *pixels,
                                      int pw,int ph,int sx,int sy,int sw,int sh,
                                      int x,int y,int w,int h){
    key->source=pixels;key->pw=pw;key->ph=ph;
    key->sx=sx;key->sy=sy;key->sw=sw;key->sh=sh;
    key->x=x;key->y=y;key->w=w;key->h=h;
    key->age=++g_bitmap_cache_clock;key->valid=1;key->rotated=0;
}
static void ui_bitmap_cache_copy_to_framebuffer(const uint32_t *cache,int w,int h,int x,int y){
    uint32_t *fb=framebuffer();
    int dx0=x<0?-x:0,dy0=y<0?-y:0,dx1=w,dy1=h;
    if(x+dx1>SCREEN_W)dx1=SCREEN_W-x;
    if(y+dy1>SCREEN_H)dy1=SCREEN_H-y;
    if(dx0<0)dx0=0;
    if(dy0<0)dy0=0;
    if(dx1>w)dx1=w;
    if(dy1>h)dy1=h;
    if(!fb||dx1<=dx0||dy1<=dy0)return;
    for(int row=dy0;row<dy1;row++)
        memcpy(fb+(y+row)*FB_W+x+dx0,
               cache+(size_t)row*(size_t)w+(size_t)dx0,
               (size_t)(dx1-dx0)*sizeof(uint32_t));
}
void ui_clear(uint32_t color){g_msg_screen=0;uint32_t *fb=framebuffer();if(!fb)return;for(int y=0;y<SCREEN_H;y++)for(int x=0;x<SCREEN_W;x++)fb[y*FB_W+x]=color;}
void ui_fill_rect(int x,int y,int w,int h,uint32_t color){uint32_t *fb=framebuffer();if(!fb||w<=0||h<=0)return;if(x<0){w+=x;x=0;}if(y<0){h+=y;y=0;}if(x+w>SCREEN_W)w=SCREEN_W-x;if(y+h>SCREEN_H)h=SCREEN_H-y;if(w<=0||h<=0)return;for(int yy=0;yy<h;yy++){uint32_t *row=fb+(y+yy)*FB_W+x;for(int xx=0;xx<w;xx++)row[xx]=color;}}
static void ui_outline_rect(int x,int y,int w,int h,uint32_t color){
    if(w<=0||h<=0)return;
    ui_fill_rect(x,y,w,1,color);ui_fill_rect(x,y+h-1,w,1,color);
    ui_fill_rect(x,y,1,h,color);ui_fill_rect(x+w-1,y,1,h,color);
}
/* Blend a solid ARGB shade into the existing framebuffer. ui_fill_rect()
 * intentionally remains an opaque fast path for ordinary UI surfaces. */
void ui_fill_rect_alpha(int x,int y,int w,int h,uint32_t color){
    uint32_t *fb=framebuffer();
    unsigned int a=(color>>24)&0xFFU,ia=255U-a;
    unsigned int sr=(color>>16)&0xFFU,sg=(color>>8)&0xFFU,sb=color&0xFFU;
    if(!fb||w<=0||h<=0||a==0)return;
    if(x<0){w+=x;x=0;}if(y<0){h+=y;y=0;}
    if(x+w>SCREEN_W)w=SCREEN_W-x;if(y+h>SCREEN_H)h=SCREEN_H-y;
    if(w<=0||h<=0)return;
    if(a==255U){ui_fill_rect(x,y,w,h,color|0xFF000000U);return;}
    for(int yy=0;yy<h;yy++){
        uint32_t *row=fb+(y+yy)*FB_W+x;
        for(int xx=0;xx<w;xx++){
            uint32_t d=row[xx];
            unsigned int dr=(d>>16)&0xFFU,dg=(d>>8)&0xFFU,db=d&0xFFU;
            unsigned int r=(sr*a+dr*ia+127U)/255U;
            unsigned int g=(sg*a+dg*ia+127U)/255U;
            unsigned int b=(sb*a+db*ia+127U)/255U;
            row[xx]=0xFF000000U|(r<<16)|(g<<8)|b;
        }
    }
}
/* Fast 8-bit fixed-point interpolation for opaque manga pages. This avoids
 * the PSP CPU's relatively expensive 64-bit multiplies in the hot pan path. */
static unsigned int ui_lerp8(unsigned int a,unsigned int b,unsigned int t){
    return (a*(256U-t)+b*t+128U)>>8;
}
static unsigned int ui_bilerp8(unsigned int a,unsigned int b,unsigned int c,unsigned int d,
                               unsigned int wx,unsigned int wy){
    unsigned int top=ui_lerp8(a,b,wx);
    unsigned int bottom=ui_lerp8(c,d,wx);
    return ui_lerp8(top,bottom,wy);
}

/* Tate reader viewport: logical portrait coordinates (272x480) are rotated
 * clockwise into the PSP's physical 480x272 framebuffer. Settled frames are
 * cached in the existing full-screen EDRAM bitmap slot; active panning uses
 * the fast integer sampler and deliberately bypasses that cache. */
void ui_draw_bitmap_crop_tate(const uint32_t *pixels,int pw,int ph,int sx,int sy,
                              int sw,int sh,int x,int y,int w,int h,int fast){
    uint32_t *fb=framebuffer();
    uint32_t *cache=NULL;
    int cache_hit=0,cacheable=0;
    UiBitmapCacheKey *key=&g_bitmap_key_large;
    int view_w=SCREEN_H,view_h=SCREEN_W;
    if(!fb||!pixels||pw<=0||ph<=0||sw<=0||sh<=0||w<=0||h<=0)return;
    if(sx<0||sy<0||sx+sw>pw||sy+sh>ph)return;
    if(x<0||y<0||x+w>view_w||y+h>view_h)return;
    if(!fast && g_bitmap_cache_large){
        cacheable=1;cache=g_bitmap_cache_large;
        cache_hit=key->valid&&key->rotated&&key->source==pixels&&key->pw==pw&&key->ph==ph&&
                  key->sx==sx&&key->sy==sy&&key->sw==sw&&key->sh==sh&&
                  key->x==x&&key->y==y&&key->w==w&&key->h==h;
        if(cache_hit){
            for(int row=0;row<SCREEN_H;row++)
                memcpy(fb+(size_t)row*FB_W,cache+(size_t)row*SCREEN_W,
                       (size_t)SCREEN_W*sizeof(uint32_t));
            key->age=++g_bitmap_cache_clock;
            return;
        }
        for(size_t i=0;i<(size_t)SCREEN_W*SCREEN_H;i++)cache[i]=0xFF000000U;
    }
    for(int dy=0;dy<h;dy++){
        int logical_y=y+dy;
        int phys_x=SCREEN_W-1-logical_y;
        int sy0,sy1;
        unsigned int wy=0;
        int64_t fy;
        if(fast){
            unsigned int iy=((unsigned int)(2*dy+1)*(unsigned int)sh)/(unsigned int)(2*h);
            if(iy>=(unsigned int)sh)iy=(unsigned int)sh-1U;
            sy0=sy+(int)iy;sy1=sy0;
        }else{
            fy=(((int64_t)(2*dy+1)*sh*32768)/(int64_t)h)-32768;
            if(fy<0)fy=0;
            if(fy>((int64_t)(sh-1)<<16))fy=(int64_t)(sh-1)<<16;
            sy0=sy+(int)(fy>>16);sy1=sy0+1<sy+sh?sy0+1:sy0;
            wy=(unsigned int)(((uint32_t)(fy&65535)+128U)>>8);if(wy>256U)wy=256U;
        }
        for(int dx=0;dx<w;dx++){
            int logical_x=x+dx;
            int phys_y=logical_x;
            int phys_x_now=phys_x;
            uint32_t out;
            if(fast){
                unsigned int ix=((unsigned int)(2*dx+1)*(unsigned int)sw)/(unsigned int)(2*w);
                if(ix>=(unsigned int)sw)ix=(unsigned int)sw-1U;
                out=pixels[(size_t)sy0*(size_t)pw+(size_t)(sx+(int)ix)];
            }else{
                int64_t fx=(((int64_t)(2*dx+1)*sw*32768)/(int64_t)w)-32768;
                int sx0,sx1;
                unsigned int wx,aa,rr,gg,bb;
                uint32_t p00,p10,p01,p11;
                if(fx<0)fx=0;
                if(fx>((int64_t)(sw-1)<<16))fx=(int64_t)(sw-1)<<16;
                sx0=sx+(int)(fx>>16);sx1=sx0+1<sx+sw?sx0+1:sx0;
                wx=(unsigned int)(((uint32_t)(fx&65535)+128U)>>8);if(wx>256U)wx=256U;
                p00=pixels[(size_t)sy0*(size_t)pw+(size_t)sx0];
                p10=pixels[(size_t)sy0*(size_t)pw+(size_t)sx1];
                p01=pixels[(size_t)sy1*(size_t)pw+(size_t)sx0];
                p11=pixels[(size_t)sy1*(size_t)pw+(size_t)sx1];
                aa=ui_bilerp8(p00>>24,p10>>24,p01>>24,p11>>24,wx,wy);
                rr=ui_bilerp8(p00&255U,p10&255U,p01&255U,p11&255U,wx,wy);
                gg=ui_bilerp8((p00>>8)&255U,(p10>>8)&255U,(p01>>8)&255U,(p11>>8)&255U,wx,wy);
                bb=ui_bilerp8((p00>>16)&255U,(p10>>16)&255U,(p01>>16)&255U,(p11>>16)&255U,wx,wy);
                out=(aa<<24)|(bb<<16)|(gg<<8)|rr;
            }
            if(cacheable)cache[(size_t)phys_y*SCREEN_W+(size_t)phys_x_now]=out;
            else fb[(size_t)phys_y*FB_W+(size_t)phys_x_now]=out;
        }
    }
    if(cacheable){
        key->source=pixels;key->pw=pw;key->ph=ph;key->sx=sx;key->sy=sy;
        key->sw=sw;key->sh=sh;key->x=x;key->y=y;key->w=w;key->h=h;
        key->age=++g_bitmap_cache_clock;key->valid=1;key->rotated=1;
        for(int row=0;row<SCREEN_H;row++)
            memcpy(fb+(size_t)row*FB_W,cache+(size_t)row*SCREEN_W,
                   (size_t)SCREEN_W*sizeof(uint32_t));
    }
}

void ui_draw_bitmap(const uint32_t *pixels,int pw,int ph,int x,int y,int w,int h){
    ui_draw_bitmap_crop(pixels,pw,ph,0,0,pw,ph,x,y,w,h);
}

/* Fast transient path for active reader panning. It performs one source read
 * and one destination write per output pixel, using integer mapping only.
 * When the user stops moving, the caller returns to ui_draw_bitmap_crop(),
 * which produces and caches the higher-quality bilinear frame. */
void ui_draw_bitmap_crop_fast(const uint32_t *pixels,int pw,int ph,int sx,int sy,
                              int sw,int sh,int x,int y,int w,int h){
    uint32_t *fb=framebuffer();
    unsigned short xmap[SCREEN_W];
    int dx0,dx1,dy0,dy1;
    if(!fb||!pixels||pw<=0||ph<=0||sw<=0||sh<=0||w<=0||h<=0)return;
    if(sx<0||sy<0||sx+sw>pw||sy+sh>ph)return;
    dx0=x<0?-x:0;dx1=w;
    dy0=y<0?-y:0;dy1=h;
    if(x+dx1>SCREEN_W)dx1=SCREEN_W-x;
    if(y+dy1>SCREEN_H)dy1=SCREEN_H-y;
    if(dx0<0)dx0=0;
    if(dy0<0)dy0=0;
    if(dx1>w)dx1=w;
    if(dy1>h)dy1=h;
    if(dx1<=dx0||dy1<=dy0)return;
    if(w<=SCREEN_W){
        int dx;
        for(dx=dx0;dx<dx1;dx++){
            unsigned int source_x=((unsigned int)(2*dx+1)*(unsigned int)sw)/(unsigned int)(2*w);
            if(source_x>=(unsigned int)sw)source_x=(unsigned int)sw-1U;
            xmap[dx]=(unsigned short)source_x;
        }
    }
    for(int dy=dy0;dy<dy1;dy++){
        unsigned int source_y=((unsigned int)(2*dy+1)*(unsigned int)sh)/(unsigned int)(2*h);
        const uint32_t *src;
        uint32_t *dst;
        if(source_y>=(unsigned int)sh)source_y=(unsigned int)sh-1U;
        src=pixels+(size_t)(sy+(int)source_y)*(size_t)pw;
        dst=fb+(size_t)(y+dy)*(size_t)FB_W;
        if(w<=SCREEN_W){
            for(int dx=dx0;dx<dx1;dx++)dst[x+dx]=src[sx+(int)xmap[dx]];
        }else{
            for(int dx=dx0;dx<dx1;dx++){
                unsigned int source_x=((unsigned int)(2*dx+1)*(unsigned int)sw)/(unsigned int)(2*w);
                if(source_x>=(unsigned int)sw)source_x=(unsigned int)sw-1U;
                dst[x+dx]=src[sx+(int)source_x];
            }
        }
    }
}

/* Pixel-center bilinear reconstruction. Unlike the previous nearest-pixel
 * lookup this avoids jagged, uneven thumbnails when the UI fits a decoded
 * image into a smaller card or screen region. RGB is interpolated in
 * premultiplied-alpha space to avoid colored fringes around transparent PNGs. */
void ui_draw_bitmap_crop(const uint32_t *pixels,int pw,int ph,int sx,int sy,int sw,int sh,int x,int y,int w,int h){
    uint32_t *fb=framebuffer();
    int cacheable,cache_hit=0;
    uint32_t *target,*cache_buffer=NULL;
    UiBitmapCacheKey *cache_key=NULL;
    int target_stride;
    uint16_t x0s[SCREEN_W],x1s[SCREEN_W],wxs[SCREEN_W];
    if(!fb||!pixels||pw<=0||ph<=0||sw<=0||sh<=0||w<=0||h<=0)return;
    if(sx<0||sy<0||sx+sw>pw||sy+sh>ph)return;
    if(sw==w&&sh==h){
        int dx0=x<0?-x:0,dx1=w;
        if(x+dx1>SCREEN_W)dx1=SCREEN_W-x;
        if(dx0<0)dx0=0;
        if(dx1>w)dx1=w;
        if(dx1<=dx0)return;
        for(int dy=0;dy<h;dy++){
            int yy=y+dy;
            if(yy<0||yy>=SCREEN_H)continue;
            memcpy(fb+yy*FB_W+x+dx0,
                   pixels+(size_t)(sy+dy)*(size_t)pw+(size_t)(sx+dx0),
                   (size_t)(dx1-dx0)*sizeof(uint32_t));
        }
        return;
    }

    cacheable=(w<=SCREEN_W && h<=SCREEN_H && x>=0 && y>=0 &&
               x+w<=SCREEN_W && y+h<=SCREEN_H);
    if(cacheable){
        cache_key=ui_bitmap_cache_slot(pixels,pw,ph,sx,sy,sw,sh,x,y,w,h,
                                       &cache_buffer,&cache_hit);
        if(!cache_key)cacheable=0;
    }
    if(cacheable && cache_hit){
        ui_bitmap_cache_copy_to_framebuffer(cache_buffer,w,h,x,y);
        return;
    }
    target=cacheable?cache_buffer:fb;
    target_stride=cacheable?w:FB_W;

    /* Horizontal source coordinates are invariant for every output row. */
    if(w<=SCREEN_W){
        for(int dx=0;dx<w;dx++){
            int64_t fx=(((int64_t)(2*dx+1)*sw*32768)/(int64_t)w)-32768;
            int x0,x1;
            unsigned int wx;
            if(fx<0)fx=0;
            if(fx>((int64_t)(sw-1)<<16))fx=(int64_t)(sw-1)<<16;
            x0=(int)(fx>>16);x1=x0+1<sw?x0+1:x0;
            wx=(unsigned int)(((uint32_t)(fx&65535)+128U)>>8);
            if(wx>256U)wx=256U;
            x0s[dx]=(uint16_t)x0;x1s[dx]=(uint16_t)x1;wxs[dx]=(uint16_t)wx;
        }
    }

    for(int dy=0;dy<h;dy++){
        int yy=y+dy;
        int64_t fy=(((int64_t)(2*dy+1)*sh*32768)/(int64_t)h)-32768;
        int y0,y1;
        unsigned int wy8;
        if(!cacheable && (yy<0||yy>=SCREEN_H))continue;
        if(fy<0)fy=0;
        if(fy>((int64_t)(sh-1)<<16))fy=(int64_t)(sh-1)<<16;
        y0=(int)(fy>>16);y1=y0+1<sh?y0+1:y0;
        wy8=(unsigned int)(((uint32_t)(fy&65535)+128U)>>8);
        if(wy8>256U)wy8=256U;

        for(int dx=0;dx<w;dx++){
            int xx=x+dx;
            int x0,x1;
            unsigned int wx8;
            uint32_t p00,p10,p01,p11;
            unsigned int a00,a10,a01,a11,alpha,r,g,b;
            size_t out_index;
            if(!cacheable && (xx<0||xx>=SCREEN_W))continue;
            if(w<=SCREEN_W){
                x0=(int)x0s[dx];x1=(int)x1s[dx];wx8=wxs[dx];
            }else{
                int64_t fx=(((int64_t)(2*dx+1)*sw*32768)/(int64_t)w)-32768;
                if(fx<0)fx=0;
                if(fx>((int64_t)(sw-1)<<16))fx=(int64_t)(sw-1)<<16;
                x0=(int)(fx>>16);x1=x0+1<sw?x0+1:x0;
                wx8=(unsigned int)(((uint32_t)(fx&65535)+128U)>>8);
                if(wx8>256U)wx8=256U;
            }
            p00=pixels[(size_t)(sy+y0)*(size_t)pw+(size_t)(sx+x0)];
            p10=pixels[(size_t)(sy+y0)*(size_t)pw+(size_t)(sx+x1)];
            p01=pixels[(size_t)(sy+y1)*(size_t)pw+(size_t)(sx+x0)];
            p11=pixels[(size_t)(sy+y1)*(size_t)pw+(size_t)(sx+x1)];
            a00=(p00>>24)&255U;a10=(p10>>24)&255U;
            a01=(p01>>24)&255U;a11=(p11>>24)&255U;
            if(a00==255U&&a10==255U&&a01==255U&&a11==255U){
                alpha=255U;
                r=ui_bilerp8(p00&255U,p10&255U,p01&255U,p11&255U,wx8,wy8);
                g=ui_bilerp8((p00>>8)&255U,(p10>>8)&255U,(p01>>8)&255U,(p11>>8)&255U,wx8,wy8);
                b=ui_bilerp8((p00>>16)&255U,(p10>>16)&255U,(p01>>16)&255U,(p11>>16)&255U,wx8,wy8);
            }else{
                /* Preserve premultiplied-alpha filtering for transparent
                 * PNG/WebP pixels, using the same fast 8-bit interpolation. */
                alpha=ui_bilerp8(a00,a10,a01,a11,wx8,wy8);
                if(alpha){
                    unsigned int pr00=((p00&255U)*a00+127U)/255U;
                    unsigned int pr10=((p10&255U)*a10+127U)/255U;
                    unsigned int pr01=((p01&255U)*a01+127U)/255U;
                    unsigned int pr11=((p11&255U)*a11+127U)/255U;
                    unsigned int pg00=(((p00>>8)&255U)*a00+127U)/255U;
                    unsigned int pg10=(((p10>>8)&255U)*a10+127U)/255U;
                    unsigned int pg01=(((p01>>8)&255U)*a01+127U)/255U;
                    unsigned int pg11=(((p11>>8)&255U)*a11+127U)/255U;
                    unsigned int pb00=(((p00>>16)&255U)*a00+127U)/255U;
                    unsigned int pb10=(((p10>>16)&255U)*a10+127U)/255U;
                    unsigned int pb01=(((p01>>16)&255U)*a01+127U)/255U;
                    unsigned int pb11=(((p11>>16)&255U)*a11+127U)/255U;
                    unsigned int pr=ui_bilerp8(pr00,pr10,pr01,pr11,wx8,wy8);
                    unsigned int pg=ui_bilerp8(pg00,pg10,pg01,pg11,wx8,wy8);
                    unsigned int pb=ui_bilerp8(pb00,pb10,pb01,pb11,wx8,wy8);
                    r=(pr*255U+alpha/2U)/alpha;
                    g=(pg*255U+alpha/2U)/alpha;
                    b=(pb*255U+alpha/2U)/alpha;
                    if(r>255U)r=255U;
                    if(g>255U)g=255U;
                    if(b>255U)b=255U;
                }else r=g=b=0;
            }
            out_index=cacheable?(size_t)dy*(size_t)target_stride+(size_t)dx:
                      (size_t)yy*(size_t)target_stride+(size_t)xx;
            target[out_index]=((uint32_t)alpha<<24)|((uint32_t)b<<16)|((uint32_t)g<<8)|(uint32_t)r;
        }
    }
    if(cacheable){
        ui_bitmap_cache_store_key(cache_key,pixels,pw,ph,sx,sy,sw,sh,x,y,w,h);
        ui_bitmap_cache_copy_to_framebuffer(cache_buffer,w,h,x,y);
    }
}

void ui_present(void){if(!g_draw_fb||!g_display_fb)return;draw_free_memory_overlay();font_flush(g_draw_fb,FB_W);sceKernelDcacheWritebackAll();
    /* NEXTFRAME only takes effect at the following vblank. Wait for it *after*
     * queuing the swap, so the caller never starts drawing into the buffer
     * that is still on screen (that was the flicker on tight redraw loops). */
    sceDisplaySetFrameBuf(g_draw_fb,FB_W,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_NEXTFRAME);
    uint32_t *old=g_display_fb;g_display_fb=g_draw_fb;g_draw_fb=old;
    sceDisplayWaitVblankStart();
    /* Sample only after the frame is on screen. The first ui_init frame is
     * intentionally excluded; updates are enabled after ui_init completes. */
    free_memory_refresh_if_due(0);
}

static int utf8_prev(const char *s,int end){int i=end-1;if(i<0)return 0;while(i>0&&((unsigned char)s[i]&0xC0)==0x80)i--;return i;}
static void fit_ellipsis(char *out,size_t cap,const char *s,int maxw,int scale){
    if(!s){out[0]=0;return;}snprintf(out,cap,"%s",s);if(font_width(scale,out)<=maxw)return;
    const char *dots="...";int n=(int)strlen(out);
    while(n>0){n=utf8_prev(out,n);out[n]=0;char tmp[192];snprintf(tmp,sizeof(tmp),"%s%s",out,dots);if(font_width(scale,tmp)<=maxw){snprintf(out,cap,"%s",tmp);return;}}
    out[0]=0;
}
/* Footer bar: 26 px tall, text sits ~4 px clear of the bottom edge. */
enum{FOOT_Y=246,FOOT_H=26,FOOT_TY=249};
static void draw_footer(const char *text){
    ui_fill_rect(0,FOOT_Y,480,FOOT_H,UI_COLOR_BG);
    ui_fill_rect(0,FOOT_Y,480,1,UI_COLOR_LINE);
    font_draw(10,FOOT_TY,1,text,UI_COLOR_SUB);
}
static int utf8_next_idx(const char *s,int i){i++;while(s[i]&&((unsigned char)s[i]&0xC0)==0x80)i++;return i;}
/* Scrolling text that can never leave its box. Rather than trusting the GPU
 * scissor, only whole glyphs that fit inside [x, x+w) are ever submitted. */
void ui_draw_marquee(int x,int y,int w,int scale,const char *s,uint32_t color){
    if(!s||!*s)return;
    if(font_width(scale,s)<=w){font_draw_box(x,y,w,scale,s,color,0);return;}
    char dbl[400],tmp[400];
    snprintf(dbl,sizeof(dbl),"%.160s    %.160s",s,s);
    snprintf(tmp,sizeof(tmp),"%.160s    ",s);
    int cycle=font_width(scale,tmp);if(cycle<1)cycle=1;
    unsigned int t=now_ms();
    int off=t<900u?0:(int)(((t-900u)/30u)%(unsigned)cycle);
    int i=0,pw=0;
    while(dbl[i]){
        memcpy(tmp,dbl,(size_t)i);tmp[i]=0;pw=font_width(scale,tmp);
        if(pw>=off)break;
        i=utf8_next_idx(dbl,i);
    }
    int x0=x+(pw>off?pw-off:0),avail=w-(x0-x),j=i;
    while(dbl[j]){
        int nj=utf8_next_idx(dbl,j);
        memcpy(tmp,dbl+i,(size_t)(nj-i));tmp[nj-i]=0;
        if(font_width(scale,tmp)>avail)break;
        j=nj;
    }
    if(j>i){memcpy(tmp,dbl+i,(size_t)(j-i));tmp[j-i]=0;font_draw_box(x0,y,avail,scale,tmp,color,0);}
}
static void draw_title_cell(int x,int y,int w,int scale,const char *title,int selected){
    uint32_t color=selected?UI_COLOR_ACCENT:UI_COLOR_FG;
    if(selected && font_width(scale,title)>w){ui_draw_marquee(x,y,w,scale,title,color);}
    else{char b[192];fit_ellipsis(b,sizeof(b),title,w,scale);font_draw_box(x,y,w,scale,b,color,0);}
}

static void fmt_bytes(char *o,size_t n,long b){
    if(b<0)snprintf(o,n,"--");
    else if(b<1024)snprintf(o,n,"%ld B",b);
    else if(b<1048576L)snprintf(o,n,"%ld KB",b/1024);
    else snprintf(o,n,"%.2f MB",(double)b/1048576.0);
}
static void fmt_loadinfo(const LoadInfo *li,char *speed,size_t sn,char *size,size_t zn,char *el,size_t en,char *sig,size_t gn){
    if(li->kbps>=0)snprintf(speed,sn,"%d KB/s",li->kbps);else snprintf(speed,sn,"--");
    char a[24],b[24];fmt_bytes(a,sizeof(a),li->bytes);
    if(li->total>0){fmt_bytes(b,sizeof(b),li->total);snprintf(size,zn,"%s / %s",a,b);}else snprintf(size,zn,"%s",a);
    if(li->secs>=0)snprintf(el,en,"%lds",li->secs);else snprintf(el,en,"--");
    int pct=net_signal_percent();
    if(pct>=0)snprintf(sig,gn,"Wi-Fi %d%%",pct);else snprintf(sig,gn,"Wi-Fi --");
}
static void draw_signal_bars(int x,int y,int pct){
    int lit=pct<=0?0:pct>=75?4:pct>=50?3:pct>=25?2:1;
    for(int i=0;i<4;i++){int h=4+i*3;ui_fill_rect(x+i*6,y+12-h,4,h,i<lit?UI_COLOR_ALT:UI_COLOR_LINE);}
}
enum{PANEL_H=80,PANEL_Y=264-PANEL_H};
static void draw_info_panel(const LoadInfo *li){
    char speed[24],size[56],el[16],sig[20];
    fmt_loadinfo(li,speed,sizeof(speed),size,sizeof(size),el,sizeof(el),sig,sizeof(sig));
    int y0=PANEL_Y;
    ui_fill_rect(12,y0,456,1,UI_COLOR_LINE);
    font_draw_box(16,y0+5,448,1,(li->activity&&*li->activity)?li->activity:"Working",UI_COLOR_FG,0);
    ui_fill_rect(16,y0+22,448,2,UI_COLOR_BAR);
    if(li->total>0&&li->bytes>=0){
        int w=(int)((long long)li->bytes*448/li->total);if(w>448)w=448;
        ui_fill_rect(16,y0+22,w,2,UI_COLOR_ACCENT);
    }else{
        int seg=72,pos=(int)((now_ms()/6u)%(unsigned)(448+seg))-seg;
        int x0=pos<0?0:pos,x1=pos+seg>448?448:pos+seg;
        if(x1>x0)ui_fill_rect(16+x0,y0+22,x1-x0,2,UI_COLOR_ACCENT);
    }
    font_draw(16,y0+34,1,speed,UI_COLOR_SUB);
    font_draw(116,y0+34,1,size,UI_COLOR_FG);
    font_draw(410,y0+34,1,el,UI_COLOR_SUB);
    int pct=net_signal_percent();
    draw_signal_bars(16,y0+58,pct);
    font_draw(46,y0+52,1,sig,UI_COLOR_SUB);
}
static void draw_scroll_bar(const LoadInfo *li){
    char speed[24],size[56],el[16],sig[20],bar[120];
    fmt_loadinfo(li,speed,sizeof(speed),size,sizeof(size),el,sizeof(el),sig,sizeof(sig));
    snprintf(bar,sizeof(bar),"%.50s | %s | %s | %s | %s",(li->activity&&*li->activity)?li->activity:"Working",speed,size,el,sig);
    /* Marquee: repeat the status until it is wider than the screen, then scroll it. */
    char buf[192];size_t n=0;buf[0]=0;
    char piece[130];snprintf(piece,sizeof(piece),"%.100s   |   ",bar);size_t pl=strlen(piece);
    do{if(n+pl>=sizeof(buf))break;memcpy(buf+n,piece,pl);n+=pl;buf[n]=0;}while(font_width(1,buf)<520);
    ui_fill_rect(0,FOOT_Y,480,FOOT_H,UI_COLOR_BG);
    ui_fill_rect(0,FOOT_Y,480,1,UI_COLOR_LINE);
    font_draw_box_wrap(0,FOOT_TY,480,1,buf,UI_COLOR_SUB,(int)((now_ms()*50u)/1000u),4);
}
static void draw_message(const char *title,const char *message,const LoadInfo *li){
    ui_clear(UI_COLOR_BG);
    font_draw_box(10,8,460,1,title,UI_COLOR_ALT,0);
    ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
    int y=32;char line[96];const char *p=message?message:"";
    while(*p&&y<FOOT_Y-4){
        int n=0;while(p[n]&&p[n]!='\n'&&n<(int)sizeof(line)-1)n++;
        memcpy(line,p,(size_t)n);line[n]=0;
        char b[96];fit_ellipsis(b,sizeof(b),line,456,1);
        font_draw(12,y,1,b,UI_COLOR_FG);y+=14;p+=n;if(*p=='\n')p++;
    }
    if(li){
        if(y<=PANEL_Y-4)draw_info_panel(li);
        else draw_scroll_bar(li);
    }
    g_msg_screen=1;
}
void ui_message(const char *title,const char *message){
    {char one[120];snprintf(one,sizeof(one),"%s",message?message:"");for(char *q=one;*q;q++)if(*q=='\n')*q=' ';nh_diag("UI screen \"%s\": %s",title?title:"",one);}
    snprintf(g_msg_title,sizeof(g_msg_title),"%s",title?title:"");
    snprintf(g_msg_body,sizeof(g_msg_body),"%s",message?message:"");
    draw_message(g_msg_title,g_msg_body,NULL);ui_present();
}
void ui_loading_tick(const LoadInfo *li){
    if(!g_msg_screen||!li)return;
    draw_message(g_msg_title,g_msg_body,li);ui_present();
}
void ui_loading_note(const char *text){
    LoadInfo li={text,-1,-1,-1,-1};
    ui_loading_tick(&li);
}
void ui_wait_buttons_released(void){SceCtrlData pad;for(;;){sceCtrlReadBufferPositive(&pad,1);if(pad.Buttons==0)break;sceKernelDelayThread(30000);}g_last_buttons=0;sceKernelDelayThread(120000);}
int ui_error_choice(const char *message){ui_message("NHPSP",message);ui_wait_buttons_released();for(;;){SceCtrlData pad;sceCtrlReadBufferPositive(&pad,1);uint32_t b=pad.Buttons,pressed=b&~g_last_buttons;g_last_buttons=b;if(pressed&PSP_CTRL_CROSS){sceKernelDelayThread(120000);return PSP_CTRL_CROSS;}if(pressed&PSP_CTRL_TRIANGLE){sceKernelDelayThread(120000);return PSP_CTRL_TRIANGLE;}sceKernelDelayThread(30000);}}
int ui_main_menu(void){
    static const char *items[] = {"POPULAR GALLERIES","LATEST GALLERIES","SEARCH","FAVORITES","SETTINGS","EXIT"};
    enum{N=6};
    int selected=0;
    ui_wait_buttons_released();
    for(;;){
        ui_clear(UI_COLOR_BG);
        font_draw(10,8,1,"NHPSP / MAIN MENU",UI_COLOR_ALT);
        ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
        for(int i=0;i<N;i++){
            int y=42+i*27;
            if(i==selected)font_draw(12,y,1,">",UI_COLOR_ACCENT);
            font_draw(28,y,1,items[i],i==selected?UI_COLOR_ACCENT:UI_COLOR_FG);
        }
        draw_footer(SYM_CROSS " Select   Up/Down Move");
        ui_present();
        int p=ui_poll();
        if(!p)continue;
        if(p&PSP_CTRL_UP){if(--selected<0)selected=N-1;}
        else if(p&PSP_CTRL_DOWN){if(++selected>=N)selected=0;}
        else if(p&PSP_CTRL_CROSS)return selected;
    }
}

/* Software keyboard: no GU, no extra libraries, no allocations. */
int ui_text_input(const char *title,char *buf,size_t cap){
    static const char rows[4][11]={"1234567890","qwertyuiop","asdfghjkl-","zxcvbnm.:\""};
    static const char *bottom[4]={"SPACE","DEL","CLEAR","OK"};
    enum{COLS=10,CW=44,CH=23,GX=20,GY=66,STEP=27};
    size_t len=strlen(buf);
    int row=1,col=0;
    ui_wait_buttons_released();
    for(;;){
        ui_clear(UI_COLOR_BG);
        font_draw(10,8,1,title,UI_COLOR_ALT);
        ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
        ui_outline_rect(12,30,456,22,UI_COLOR_LINE);
        char shown[160];
        const char *t=buf;
        while(font_width(1,t)>420&&*t)t++;
        snprintf(shown,sizeof(shown),"%s_",t);
        font_draw(20,36,1,shown,UI_COLOR_FG);
        for(int r=0;r<4;r++)for(int c=0;c<COLS;c++){
            int x=GX+c*CW,y=GY+r*STEP;
            int active=(r==row&&c==col);
            ui_outline_rect(x,y,CW-4,CH,active?UI_COLOR_ACCENT:UI_COLOR_LINE);
            char b[2]={rows[r][c],0};
            font_draw(x+18,y+6,1,b,active?UI_COLOR_ACCENT:UI_COLOR_FG);
        }
        for(int c=0;c<4;c++){
            int x=GX+c*110,y=GY+4*STEP,active=(row==4&&c==col);
            ui_outline_rect(x,y,106,CH,active?UI_COLOR_ACCENT:UI_COLOR_LINE);
            font_draw(x+53-font_width(1,bottom[c])/2,y+6,1,bottom[c],active?UI_COLOR_ACCENT:UI_COLOR_FG);
        }
        draw_footer(SYM_CROSS " Type  " SYM_SQUARE " Space  " SYM_CIRCLE " Del  START Go  " SYM_TRIANGLE " Cancel");
        ui_present();
        int p=ui_poll();
        if(!p)continue;
        if(p&PSP_CTRL_TRIANGLE)return 0;
        if(p&PSP_CTRL_START){if(len>0)return 1;}
        else if(p&PSP_CTRL_SQUARE){if(len+1<cap){buf[len++]=' ';buf[len]=0;}}
        else if(p&PSP_CTRL_CIRCLE){if(len>0)buf[--len]=0;}
        else if(p&PSP_CTRL_UP){
            if(row==4)col=col*COLS/4+1;
            row=row==0?4:row-1;
            if(row==4)col=col*4/COLS;
        }
        else if(p&PSP_CTRL_DOWN){
            if(row==3)col=col*4/COLS;
            else if(row==4)col=col*COLS/4+1;
            row=row==4?0:row+1;
        }
        else if(p&PSP_CTRL_LEFT){int m=row==4?4:COLS;if(--col<0)col=m-1;}
        else if(p&PSP_CTRL_RIGHT){int m=row==4?4:COLS;if(++col>=m)col=0;}
        else if(p&PSP_CTRL_CROSS){
            if(row<4){if(len+1<cap){buf[len++]=rows[row][col];buf[len]=0;}}
            else if(col==0){if(len+1<cap){buf[len++]=' ';buf[len]=0;}}
            else if(col==1){if(len>0)buf[--len]=0;}
            else if(col==2){buf[0]=0;len=0;}
            else if(len>0)return 1;
        }
    }
}

int ui_pick_list(const char *title,const char *hint,const char *const *labels,int count){return ui_pick_list_at(title,hint,labels,count,0);}
int ui_pick_list_at(const char *title,const char *hint,const char *const *labels,int count,int start){
    enum{ROW_H=14,TOP=32,VISIBLE=14};
    int sel=(start>=0&&start<count)?start:0,first=0;
    ui_wait_buttons_released();
    for(;;){
        if(sel<first)first=sel;
        if(sel>=first+VISIBLE)first=sel-VISIBLE+1;
        ui_clear(UI_COLOR_BG);
        font_draw(10,8,1,title,UI_COLOR_ALT);
        ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
        for(int i=0;i<VISIBLE&&first+i<count;i++){
            int idx=first+i,y=TOP+i*ROW_H;
            if(idx==sel)font_draw(12,y+2,1,">",UI_COLOR_ACCENT);
            char b[96];fit_ellipsis(b,sizeof(b),labels[idx],432,1);
            font_draw(28,y+2,1,b,idx==sel?UI_COLOR_ACCENT:UI_COLOR_FG);
            if(i<VISIBLE-1&&first+i+1<count)ui_fill_rect(28,y+ROW_H-1,440,1,UI_COLOR_LINE);
        }
        if(first>0)font_draw(460,TOP-12,1,"^",UI_COLOR_SUB);
        if(first+VISIBLE<count)font_draw(460,TOP+VISIBLE*ROW_H-8,1,"v",UI_COLOR_SUB);
        draw_footer(hint?hint:SYM_CROSS " Select   Up/Down Move   " SYM_TRIANGLE " Cancel");
        ui_present();
        int p=ui_poll();
        if(!p)continue;
        if(p&PSP_CTRL_TRIANGLE)return -1;
        if(p&PSP_CTRL_UP){if(--sel<0)sel=count-1;}
        else if(p&PSP_CTRL_DOWN){if(++sel>=count)sel=0;}
        else if(p&PSP_CTRL_CROSS)return sel;
    }
}


void ui_home(const Gallery *g,int count,int selected,int page,const char *title){
    ui_clear(UI_COLOR_BG);
    font_draw(8,7,1,title?title:"GALLERIES",UI_COLOR_ALT);
    if(page>0){char pbuf[40];snprintf(pbuf,sizeof(pbuf),"PAGE %d",page+1);font_draw(402,7,1,pbuf,UI_COLOR_SUB);}
    ui_fill_rect(8,22,464,1,UI_COLOR_LINE);

    const int cell_w=232,cell_h=103,gap_x=8,top=30;
    for(int i=0;i<count;i++){
        int col=i&1,row=i>>1;
        int x=8+col*(cell_w+gap_x),y=top+row*cell_h;
        if(i==selected){ui_fill_rect(x,y,2,92,UI_COLOR_ACCENT);}
        else{ui_fill_rect(x,y+91,cell_w-4,1,UI_COLOR_LINE);}
        if(g[i].thumb_pixels){
            int tw=58,th=82;
            if(g[i].thumb_w>0&&g[i].thumb_h>0){
                if((long)g[i].thumb_w*82>(long)g[i].thumb_h*58)
                    th=(int)((long)g[i].thumb_h*58/g[i].thumb_w);
                else
                    tw=(int)((long)g[i].thumb_w*82/g[i].thumb_h);
            }
            ui_outline_rect(x+4,y+4,60,84,UI_COLOR_LINE);
            ui_draw_bitmap(g[i].thumb_pixels,g[i].thumb_w,g[i].thumb_h,
                           x+5+(58-tw)/2,y+5+(82-th)/2,tw,th);
        }else{
            ui_outline_rect(x+4,y+4,60,84,UI_COLOR_LINE);
            font_draw(x+29,y+40,1,"--",UI_COLOR_MUTED);
        }
        draw_title_cell(x+72,y+10,cell_w-80,1,g[i].title,i==selected);
        char idbuf[40];snprintf(idbuf,sizeof(idbuf),"ID %d",g[i].id);
        font_draw(x+72,y+31,1,idbuf,UI_COLOR_SUB);
        if(fav_has(g[i].id))font_draw(x+72,y+49,1,"* FAVORITE",UI_COLOR_ALT);
    }

    draw_footer(page>0?SYM_CROSS " Open   L/R Page   " SYM_SQUARE " Favorite   " SYM_TRIANGLE " Back":SYM_CROSS " Open   " SYM_SQUARE " Favorite   " SYM_TRIANGLE " Back");
    ui_present();
}

int ui_poll(void){
    SceCtrlData pad;
    sceCtrlReadBufferPositive(&pad,1);
    free_memory_refresh_if_due(0);
    sceCtrlReadBufferPositive(&pad,1);
    uint32_t now=pad.Buttons,pressed=now&~g_last_buttons;g_last_buttons=now;
    if(pressed)sceKernelDelayThread(120000);else sceKernelDelayThread(30000);
    return(int)pressed;
}
void ui_read_input(uint32_t *pressed,uint32_t *held,int *analog_x,int *analog_y){
    SceCtrlData pad;
    sceCtrlReadBufferPositive(&pad,1);
    free_memory_refresh_if_due(0);
    sceCtrlReadBufferPositive(&pad,1);
    uint32_t now=pad.Buttons;
    if(pressed)*pressed=now&~g_last_buttons;if(held)*held=now;
    if(analog_x)*analog_x=(int)pad.Lx-128;if(analog_y)*analog_y=(int)pad.Ly-128;
    g_last_buttons=now;
}
void ui_wait_exit(void){ui_wait_buttons_released();for(;;){SceCtrlData pad;sceCtrlReadBufferPositive(&pad,1);free_memory_refresh_if_due(0);if(pad.Buttons&PSP_CTRL_TRIANGLE){sceKernelDelayThread(120000);return;}sceKernelDelayThread(30000);}}

/* Startup connection screen: live Wi-Fi signal while the PSP joins the network. */
void ui_connect_status(const char *name,const char *status,int pct,long secs){
    ui_clear(UI_COLOR_BG);
    font_draw(10,8,1,"NHPSP / NETWORK",UI_COLOR_ALT);
    ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
    font_draw(12,42,1,"Connecting to",UI_COLOR_SUB);
    char b[96];fit_ellipsis(b,sizeof(b),name?name:"",456,1);
    font_draw(12,60,1,b,UI_COLOR_FG);
    font_draw(12,82,1,status?status:"",UI_COLOR_FG);
    int lit=pct<=0?0:pct>=75?4:pct>=50?3:pct>=25?2:1;
    for(int i=0;i<4;i++){int h=7+i*7;ui_fill_rect(16+i*12,154-h,7,h,i<lit?UI_COLOR_ALT:UI_COLOR_LINE);}
    char sig[40];
    if(pct>=0)snprintf(sig,sizeof(sig),"SIGNAL %d%%",pct);else snprintf(sig,sizeof(sig),"SIGNAL --");
    font_draw(82,138,1,sig,UI_COLOR_SUB);
    ui_fill_rect(82,160,300,2,UI_COLOR_BAR);
    if(pct>0)ui_fill_rect(82,160,pct>100?300:pct*3,2,UI_COLOR_ACCENT);
    snprintf(b,sizeof(b),"%lds",secs);
    font_draw(82,176,1,b,UI_COLOR_SUB);
    g_msg_screen=0;
    ui_present();
}
