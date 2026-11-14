#include "app.h"
#include "font.h"
#include <psputility_osk.h>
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
    if(!settings_show_free_memory())return;
    if(g_free_memory_probe_paused){
        snprintf(label,sizeof(label),"MEM BUSY");
    }else if(g_free_memory_valid){
        unsigned int whole=g_free_memory_bytes/FREE_MEM_MIB;
        unsigned int hundredths=((g_free_memory_bytes%FREE_MEM_MIB)*100U)/FREE_MEM_MIB;
        snprintf(label,sizeof(label),"MEM %u.%02u MiB",whole,hundredths);
    }else snprintf(label,sizeof(label),"MEM --");
    if(settings_tate_mode()){
        int height=font_line_height(1);
        ui_fill_rect_alpha(SCREEN_W-18,0,18,160,0x88000000);
        font_draw_rotated(SCREEN_W-height,4,1,label,UI_COLOR_ALT);
        return;
    }
    width=font_width(1,label);x=SCREEN_W-6-width;if(x<2)x=2;
    ui_fill_rect_alpha(x-3,0,width+6,16,0x88000000);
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
 * clockwise into the PSP's physical 480x272 framebuffer. The fast-pan path
 * traverses physical rows (contiguous destination writes), not logical rows
 * (which would stride through framebuffer memory one pixel at a time). Source
 * coordinate maps are precomputed once per frame to keep the PSP hot loop
 * limited to sampling and writing pixels. Settled frames use the EDRAM cache. */
void ui_draw_bitmap_crop_tate(const uint32_t *pixels,int pw,int ph,int sx,int sy,
                              int sw,int sh,int x,int y,int w,int h,int fast){
    uint32_t *fb=framebuffer();
    uint32_t *cache=NULL;
    int cacheable=0,cache_hit=0;
    UiBitmapCacheKey *key=&g_bitmap_key_large;
    /* Tate's logical width is SCREEN_H (272) and logical height is SCREEN_W
     * (480), so these maps cover every possible output coordinate. */
    uint16_t x0s[SCREEN_H],x1s[SCREEN_H],wxs[SCREEN_H];
    uint16_t y0s[SCREEN_W],y1s[SCREEN_W],wys[SCREEN_W];

    if(!fb||!pixels||pw<=0||ph<=0||sw<=0||sh<=0||w<=0||h<=0)return;
    if(sx<0||sy<0||sx+sw>pw||sy+sh>ph)return;
    if(x<0||y<0||x+w>SCREEN_H||y+h>SCREEN_W)return;

    if(!fast && g_bitmap_cache_large){
        cacheable=1;
        cache=g_bitmap_cache_large;
        cache_hit=key->valid&&key->rotated&&key->source==pixels&&
                  key->pw==pw&&key->ph==ph&&key->sx==sx&&key->sy==sy&&
                  key->sw==sw&&key->sh==sh&&key->x==x&&key->y==y&&
                  key->w==w&&key->h==h;
        if(cache_hit){
            for(int row=0;row<SCREEN_H;row++)
                memcpy(fb+(size_t)row*FB_W,
                       cache+(size_t)row*SCREEN_W,
                       (size_t)SCREEN_W*sizeof(uint32_t));
            key->age=++g_bitmap_cache_clock;
            return;
        }
        for(size_t i=0;i<(size_t)SCREEN_W*SCREEN_H;i++)
            cache[i]=0xFF000000U;
    }

    /* Map logical X to source X. In the physical framebuffer this becomes
     * the output row, so each mapped source column is reused for one row. */
    for(int dx=0;dx<w;dx++){
        if(fast){
            unsigned int ix=((unsigned int)(2*dx+1)*(unsigned int)sw)/
                            (unsigned int)(2*w);
            if(ix>=(unsigned int)sw)ix=(unsigned int)sw-1U;
            x0s[dx]=(uint16_t)ix;
        }else{
            int64_t fx=(((int64_t)(2*dx+1)*sw*32768)/(int64_t)w)-32768;
            int x0,x1;
            unsigned int wx;
            if(fx<0)fx=0;
            if(fx>((int64_t)(sw-1)<<16))fx=(int64_t)(sw-1)<<16;
            x0=(int)(fx>>16);
            x1=x0+1<sw?x0+1:x0;
            wx=(unsigned int)(((uint32_t)(fx&65535)+128U)>>8);
            if(wx>256U)wx=256U;
            x0s[dx]=(uint16_t)x0;
            x1s[dx]=(uint16_t)x1;
            wxs[dx]=(uint16_t)wx;
        }
    }

    /* Map logical Y to source Y. Reversing this map while writing each
     * physical row makes destination X increase contiguously after rotation. */
    for(int dy=0;dy<h;dy++){
        if(fast){
            unsigned int iy=((unsigned int)(2*dy+1)*(unsigned int)sh)/
                            (unsigned int)(2*h);
            if(iy>=(unsigned int)sh)iy=(unsigned int)sh-1U;
            y0s[dy]=(uint16_t)iy;
        }else{
            int64_t fy=(((int64_t)(2*dy+1)*sh*32768)/(int64_t)h)-32768;
            int y0,y1;
            unsigned int wy;
            if(fy<0)fy=0;
            if(fy>((int64_t)(sh-1)<<16))fy=(int64_t)(sh-1)<<16;
            y0=(int)(fy>>16);
            y1=y0+1<sh?y0+1:y0;
            wy=(unsigned int)(((uint32_t)(fy&65535)+128U)>>8);
            if(wy>256U)wy=256U;
            y0s[dy]=(uint16_t)y0;
            y1s[dy]=(uint16_t)y1;
            wys[dy]=(uint16_t)wy;
        }
    }

    /* Logical X maps to physical Y; logical Y maps to reversed physical X.
     * Work in small output tiles: within each tile framebuffer/cache writes
     * are contiguous, while source rows remain close enough to reuse cache
     * lines across neighboring output rows. This keeps the rotation from
     * turning either side of the copy into a full-frame strided access.
     */
    for(int dx_block=0;dx_block<w;dx_block+=16){
        int dx_end=dx_block+16;
        if(dx_end>w)dx_end=w;
        for(int dy_block=0;dy_block<h;dy_block+=16){
            int dy_end=dy_block+16;
            if(dy_end>h)dy_end=h;
            for(int dx=dx_block;dx<dx_end;dx++){
                int phys_y=x+dx;
                unsigned int x0=x0s[dx],x1=fast?x0:x1s[dx];
                unsigned int wx=fast?0U:wxs[dx];
                for(int dy=dy_end-1;dy>=dy_block;dy--){
                    int phys_x=SCREEN_W-1-(y+dy);
                    uint32_t out;
                    if(fast){
                        out=pixels[(size_t)(sy+(int)y0s[dy])*(size_t)pw+
                                   (size_t)(sx+(int)x0)];
                    }else{
                        unsigned int y0=y0s[dy],y1=y1s[dy],wy=wys[dy];
                        uint32_t p00=pixels[(size_t)(sy+(int)y0)*(size_t)pw+
                                            (size_t)(sx+(int)x0)];
                        uint32_t p10=pixels[(size_t)(sy+(int)y0)*(size_t)pw+
                                            (size_t)(sx+(int)x1)];
                        uint32_t p01=pixels[(size_t)(sy+(int)y1)*(size_t)pw+
                                            (size_t)(sx+(int)x0)];
                        uint32_t p11=pixels[(size_t)(sy+(int)y1)*(size_t)pw+
                                            (size_t)(sx+(int)x1)];
                        unsigned int aa=ui_bilerp8(p00>>24,p10>>24,p01>>24,p11>>24,wx,wy);
                        unsigned int rr=ui_bilerp8(p00&255U,p10&255U,p01&255U,p11&255U,wx,wy);
                        unsigned int gg=ui_bilerp8((p00>>8)&255U,(p10>>8)&255U,
                                                   (p01>>8)&255U,(p11>>8)&255U,wx,wy);
                        unsigned int bb=ui_bilerp8((p00>>16)&255U,(p10>>16)&255U,
                                                   (p01>>16)&255U,(p11>>16)&255U,wx,wy);
                        out=(aa<<24)|(bb<<16)|(gg<<8)|rr;
                    }
                    if(cacheable)
                        cache[(size_t)phys_y*SCREEN_W+(size_t)phys_x]=out;
                    else
                        fb[(size_t)phys_y*FB_W+(size_t)phys_x]=out;
                }
            }
        }
    }

    if(cacheable){
        key->source=pixels;key->pw=pw;key->ph=ph;
        key->sx=sx;key->sy=sy;key->sw=sw;key->sh=sh;
        key->x=x;key->y=y;key->w=w;key->h=h;
        key->age=++g_bitmap_cache_clock;key->valid=1;key->rotated=1;
        for(int row=0;row<SCREEN_H;row++)
            memcpy(fb+(size_t)row*FB_W,
                   cache+(size_t)row*SCREEN_W,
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

/* Small modal shown only for network request failures. Keep retry and reconnect
 * distinct: a live AP association does not guarantee the TCP route survived. */
int ui_network_error_choice(const char *message){
    static const char *items[]={"Retry request","Back","Reconnect Wi-Fi"};
    int selected=0;
    ui_wait_buttons_released();
    for(;;){
        ui_clear(UI_COLOR_BG);
        font_draw(10,8,1,"NETWORK REQUEST FAILED",UI_COLOR_ALT);
        ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
        font_draw_box_wrap(20,34,440,1,message?message:"The request timed out.",UI_COLOR_FG,0,3);
        ui_fill_rect_alpha(118,142,244,104,0xE8000000);
        ui_fill_rect(118,142,244,1,UI_COLOR_LINE);
        for(int i=0;i<3;i++){
            int y=158+i*25;
            if(i==selected) ui_fill_rect_alpha(128,y-3,224,20,0xD0506070);
            font_draw(142,y,1,i==selected?">":" ",i==selected?UI_COLOR_ACCENT:UI_COLOR_SUB);
            font_draw(160,y,1,items[i],i==selected?UI_COLOR_ACCENT:UI_COLOR_FG);
        }
        font_draw(128,226,1,"UP/DOWN SELECT   X CONFIRM",UI_COLOR_SUB);
        ui_present();
        int p=ui_poll(); if(!p)continue;
        if(p&PSP_CTRL_TRIANGLE){sceKernelDelayThread(120000);return 0;}
        if(p&PSP_CTRL_UP){if(--selected<0)selected=2;}
        else if(p&PSP_CTRL_DOWN){if(++selected>2)selected=0;}
        else if(p&PSP_CTRL_CROSS){sceKernelDelayThread(120000);return selected==0?1:selected==2?2:0;}
    }
}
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
static int ui_text_input_current(const char *title,char *buf,size_t cap){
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


static void text_to_ucs2(const char *src,unsigned short *dst,int cap){
    int n=0;const unsigned char *p=(const unsigned char*)(src?src:"");
    while(*p&&n<cap-1){unsigned int cp;if(*p<0x80){cp=*p++;}else if((*p&0xE0)==0xC0&&p[1]){cp=((unsigned int)(p[0]&0x1F)<<6)|(p[1]&0x3F);p+=2;}else if((*p&0xF0)==0xE0&&p[1]&&p[2]){cp=((unsigned int)(p[0]&0x0F)<<12)|((unsigned int)(p[1]&0x3F)<<6)|(p[2]&0x3F);p+=3;}else{p++;continue;}if(cp>0xFFFF)cp='?';dst[n++]=(unsigned short)cp;}
    dst[n]=0;
}
static void ucs2_to_text(const unsigned short *src,char *dst,size_t cap){
    size_t n=0;if(!cap)return;dst[0]=0;
    while(*src&&n+4<cap){unsigned int c=*src++;if(c<0x80){dst[n++]=(char)c;}else if(c<0x800){dst[n++]=(char)(0xC0|(c>>6));dst[n++]=(char)(0x80|(c&63));}else{dst[n++]=(char)(0xE0|(c>>12));dst[n++]=(char)(0x80|((c>>6)&63));dst[n++]=(char)(0x80|(c&63));}}
    dst[n]=0;
}

/* The rest of the UI is drawn by the CPU straight into the EDRAM framebuffers,
 * so the GU is initialised but never configured. Sony's dialogs render through
 * the GE into the GU's draw buffer: with no draw buffer, display list or
 * per-frame GU swap they run (input and sounds work) but nothing reaches the
 * screen. For the lifetime of the dialog, point the GU at the same two
 * framebuffers, put a depth buffer behind them, and run one GU frame per
 * update, as the SDK's OSK sample does. The depth buffer overlays the bitmap
 * cache, which is dropped afterwards. */
typedef struct { unsigned int *list; void *raw; } OskGu;

static int osk_gu_begin(OskGu *g){
    uint8_t *edram=(uint8_t*)sceGeEdramGetAddr();
    size_t fb=fb_bytes(),depth_end=fb*2U+(size_t)FB_W*SCREEN_H*2U;
    void *raw;
    if(!edram||!g_draw_fb||!g_display_fb||(size_t)sceGeEdramGetSize()<depth_end)return 0;
    raw=malloc(16384+16);            /* display list, only freed with the dialog */
    if(!raw)return 0;
    g->list=(unsigned int*)(((uintptr_t)raw+15U)&~(uintptr_t)15U);
    g->raw=raw;
    sceGuStart(GU_DIRECT,g->list);
    sceGuDrawBuffer(GU_PSM_8888,(void*)(size_t)((uint8_t*)g_draw_fb-edram),FB_W);
    sceGuDispBuffer(SCREEN_W,SCREEN_H,(void*)(size_t)((uint8_t*)g_display_fb-edram),FB_W);
    sceGuDepthBuffer((void*)(size_t)(fb*2U),FB_W);
    sceGuOffset(2048-(SCREEN_W/2),2048-(SCREEN_H/2));
    sceGuViewport(2048,2048,SCREEN_W,SCREEN_H);
    sceGuDepthRange(0xc350,0x2710);
    sceGuScissor(0,0,SCREEN_W,SCREEN_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDepthFunc(GU_GEQUAL);
    sceGuEnable(GU_DEPTH_TEST);
    sceGuFrontFace(GU_CW);
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_CULL_FACE);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuFinish();sceGuSync(0,0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    return 1;
}
/* One GU frame: clear, then let the dialog draw over it, then swap. */
static void osk_gu_frame(OskGu *g,int visible){
    sceGuStart(GU_DIRECT,g->list);
    sceGuClearColor(0xFF121212);
    sceGuClearDepth(0);
    sceGuClear(GU_COLOR_BUFFER_BIT|GU_DEPTH_BUFFER_BIT);
    sceGuFinish();sceGuSync(0,0);
    if(visible)sceUtilityOskUpdate(1);
    sceDisplayWaitVblankStart();
    sceGuSwapBuffers();
}
static void osk_gu_end(OskGu *g){
    sceGuSync(0,0);
    free(g->raw);g->raw=NULL;g->list=NULL;
    /* Hand the screen back to the CPU renderer: show a known buffer and drop
     * the bitmap cache, whose EDRAM the depth buffer overwrote. */
    sceDisplaySetFrameBuf(g_display_fb,FB_W,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_NEXTFRAME);
    ui_bitmap_scale_cache_invalidate();
}

/* Sony's firmware keyboard. Utility rendering owns the display while active. */
static int ui_text_input_sony(const char *title,char *buf,size_t cap){
    unsigned short desc[32],intext[128],outtext[128];
    SceUtilityOskData data;SceUtilityOskParams params;
    int finished=0;OskGu gu;
    if(!buf||cap<2)return 0;
    memset(&data,0,sizeof(data));memset(&params,0,sizeof(params));
    text_to_ucs2(title?title:"Search",desc,32);
    text_to_ucs2(buf,intext,128);memset(outtext,0,sizeof(outtext));
    data.language=PSP_UTILITY_OSK_LANGUAGE_ENGLISH;
    data.inputtype=PSP_UTILITY_OSK_INPUTTYPE_LATIN_DIGIT|
                   PSP_UTILITY_OSK_INPUTTYPE_LATIN_SYMBOL|
                   PSP_UTILITY_OSK_INPUTTYPE_LATIN_LOWERCASE|
                   PSP_UTILITY_OSK_INPUTTYPE_LATIN_UPPERCASE|
                   PSP_UTILITY_OSK_INPUTTYPE_URL;
    data.lines=1;data.unk_24=0;data.desc=desc;data.intext=intext;
    data.outtextlength=128;data.outtext=outtext;
    data.outtextlimit=(int)(cap-1);if(data.outtextlimit>96)data.outtextlimit=96;
    params.base.size=sizeof(params);
    params.base.language=PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
    params.base.buttonSwap=PSP_UTILITY_ACCEPT_CROSS;
    params.base.graphicsThread=17;params.base.accessThread=19;
    params.base.fontThread=18;params.base.soundThread=16;
    params.datacount=1;params.data=&data;params.state=PSP_UTILITY_OSK_DIALOG_NONE;
    if(!osk_gu_begin(&gu))return 0;
    if(sceUtilityOskInitStart(&params)<0){osk_gu_end(&gu);return 0;}
    {
        int shutdown_started=0,drain_frames=0;
        while(!finished&&g_running){
            int state=sceUtilityOskGetStatus();
            if(state==PSP_UTILITY_DIALOG_QUIT&&!shutdown_started){
                if(sceUtilityOskShutdownStart()<0)break;
                shutdown_started=1;
            }else if(state==PSP_UTILITY_DIALOG_NONE)finished=1;
            /* FINISHED is an intermediate terminal status; SDK utility
             * dialogs settle to NONE after shutdown has completed. */
            osk_gu_frame(&gu,state==PSP_UTILITY_DIALOG_VISIBLE);
        }
        /* ShutdownStart is valid only after QUIT. Do not call it again after
         * FINISHED; simply wait for the documented NONE state. */
        if(!finished&&g_running){
            int state=sceUtilityOskGetStatus();
            if(state==PSP_UTILITY_DIALOG_QUIT&&!shutdown_started){
                if(sceUtilityOskShutdownStart()>=0)shutdown_started=1;
            }
        }
        while(sceUtilityOskGetStatus()!=PSP_UTILITY_DIALOG_NONE && drain_frames++<300){
            osk_gu_frame(&gu,sceUtilityOskGetStatus()==PSP_UTILITY_DIALOG_VISIBLE);
        }
    }
    osk_gu_end(&gu);
    ui_wait_buttons_released();
    if(finished&&data.result==PSP_UTILITY_OSK_RESULT_CHANGED){ucs2_to_text(outtext,buf,cap);return buf[0]!=0;}
    return 0;
}

/* Danzeff-style input model (analog-selected 3x3 cells, four face-button
 * characters, L for numbers, R for shift), adapted to the built-in font.
 * No Danzeff PNG assets are loaded or allocated; only this tiny char table is
 * resident. The original DanzeffOSLib interaction model is by Danzel. */
static const unsigned char danzeff_chars[4][3][3][4]={
    {{{',','a','b','c'},{'.','d','e','f'},{'!','g','h','i'}},
     {{'-','j','k','l'},{'\b','m',' ','n'},{'?','o','p','q'}},
     {{'(','r','s','t'},{':','u','v','w'},{')','x','y','z'}}},
    {{{'^','A','B','C'},{'@','D','E','F'},{'*','G','H','I'}},
     {{'_','J','K','L'},{'\b','M',' ','N'},{'"','O','P','Q'}},
     {{'=','R','S','T'},{';','U','V','W'},{'/','X','Y','Z'}}},
    {{{0,0,0,'1'},{0,0,0,'2'},{0,0,0,'3'}},
     {{0,0,0,'4'},{'\b',0,' ','5'},{0,0,0,'6'}},
     {{0,0,0,'7'},{0,0,0,'8'},{0,0,'0','9'}}},
    {{{'\'', '(','.',')'},{'"','<','\'','>'},{'-','[','_',']'}},
     {{'!','{','?','}'},{'\b',0,' ',0},{'+','\\','=','/'}},
     {{':','@',';','#'},{'~','$','`','%'},{'*','^','|','&'}}}
};
/* Draw the four characters in the physical PSP face-button arrangement:
 * Triangle above, Cross below, Square to the left, Circle to the right.
 * Printable characters use the 1.5x font so they are easy to read; a tiny
 * normal-size label is used only for non-printing actions such as delete/space. */
enum{DZ_CELL_W=136,DZ_CELL_H=40,DZ_CELL_STEP_Y=44,DZ_TOP=96};
static void danzeff_draw_keychar(int bx,int by,int w,int h,unsigned char ch,
                                int position,uint32_t color){
    char label[4];
    int tw,gh,x,y,big=0;
    if(!ch)strcpy(label,"-");
    else if(ch=='\b')strcpy(label,"DEL");
    else if(ch==' ')strcpy(label,"SP");
    else{label[0]=(char)ch;label[1]=0;big=1;}
    tw=big?font_width_big(label):font_width(1,label);
    gh=big?font_height_big():11;
    if(position==0){                 /* Triangle: top */
        x=bx+(w-tw)/2;y=by+2;
    }else if(position==1){           /* Square: left */
        x=bx+2+(24-tw)/2;y=by+(h-gh)/2;
    }else if(position==2){           /* Cross: bottom */
        x=bx+(w-tw)/2;y=by+h-gh-2;
    }else{                           /* Circle: right */
        x=bx+w-26+(24-tw)/2;y=by+(h-gh)/2;
    }
    if(big)font_draw_big(x,y,label,color);else font_draw(x,y,1,label,color);
}

static int ui_text_input_danzeff(const char *title,char *buf,size_t cap){
    int sx=1,sy=1,mode=0,previous=0;size_t len,cursor;
    if(!buf || cap<2)return 0;
    len=strlen(buf);
    if(len>=cap){len=cap-1;buf[len]=0;}
    cursor=len;
    ui_wait_buttons_released();
    while(g_running){
        SceCtrlData pad;memset(&pad,0,sizeof(pad));sceCtrlReadBufferPositive(&pad,1);
        int buttons=pad.Buttons,pressed=buttons&~previous;previous=buttons;
        int nx=pad.Lx<85?0:pad.Lx>170?2:1,ny=pad.Ly<85?0:pad.Ly>170?2:1;
        sx=nx;sy=ny;
        int shift=(buttons&PSP_CTRL_RTRIGGER)!=0;
        if(pressed&PSP_CTRL_SELECT){ui_wait_buttons_released();return 0;}
        if(pressed&PSP_CTRL_LTRIGGER)mode^=1;
        if(pressed&PSP_CTRL_LEFT){if(cursor>0)cursor--;}
        else if(pressed&PSP_CTRL_RIGHT){if(cursor<len)cursor++;}
        else if(pressed&PSP_CTRL_UP){
            if(cursor>0){memmove(buf+cursor-1,buf+cursor,len-cursor+1);cursor--;len--;}
        }
        else if(pressed&PSP_CTRL_DOWN){ui_wait_buttons_released();return len>0;}
        else if(pressed&PSP_CTRL_START){ui_wait_buttons_released();return len>0;}
        else if(pressed&(PSP_CTRL_TRIANGLE|PSP_CTRL_SQUARE|PSP_CTRL_CROSS|PSP_CTRL_CIRCLE)){
            int choice=(pressed&PSP_CTRL_TRIANGLE)?0:(pressed&PSP_CTRL_SQUARE)?1:(pressed&PSP_CTRL_CROSS)?2:3;
            unsigned char ch=danzeff_chars[mode*2+(shift?1:0)][sy][sx][choice];
            if(ch=='\b'){
                if(cursor>0){memmove(buf+cursor-1,buf+cursor,len-cursor+1);cursor--;len--;}
            }else if(ch && len+1<cap){
                memmove(buf+cursor+1,buf+cursor,len-cursor+1);
                buf[cursor++]=(char)ch;len++;
            }
        }
        ui_clear(UI_COLOR_BG);
        font_draw(10,8,1,title?title:"SEARCH",UI_COLOR_ALT);
        ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
        ui_fill_rect_alpha(12,30,456,34,0xA8000000);
        {
            char edit[128],shown[128];
            size_t left=cursor,right=len-cursor;
            if(left+right+2>sizeof(edit))right=sizeof(edit)-left-2;
            memcpy(edit,buf,left);edit[left]='|';
            memcpy(edit+left+1,buf+cursor,right);edit[left+right+1]=0;
            fit_ellipsis(shown,sizeof(shown),edit,424,1);
            font_draw_box(20,42,424,1,shown,UI_COLOR_FG,0);
        }
        {
            const char *mode_label = mode ? (shift ? "DANZEFF / EXTRA SYMBOLS" : "DANZEFF / NUMBERS")
                                          : (shift ? "DANZEFF / UPPERCASE" : "DANZEFF / LETTERS");
            font_draw(20,74,1,mode_label,UI_COLOR_ALT);
        }
        for(int y=0;y<3;y++)for(int x=0;x<3;x++){
            int bx=27+x*143,by=DZ_TOP+y*DZ_CELL_STEP_Y,active=(x==sx&&y==sy);
            ui_fill_rect_alpha(bx,by,DZ_CELL_W,DZ_CELL_H,active?0xD0445668:0x90000000);
            ui_outline_rect(bx,by,DZ_CELL_W,DZ_CELL_H,active?UI_COLOR_ACCENT:UI_COLOR_LINE);
            const unsigned char *keys=danzeff_chars[mode*2+(shift?1:0)][y][x];
            uint32_t key_color=active?UI_COLOR_ACCENT:UI_COLOR_FG;
            danzeff_draw_keychar(bx,by,DZ_CELL_W,DZ_CELL_H,keys[0],0,key_color); /* Triangle */
            danzeff_draw_keychar(bx,by,DZ_CELL_W,DZ_CELL_H,keys[1],1,key_color); /* Square */
            danzeff_draw_keychar(bx,by,DZ_CELL_W,DZ_CELL_H,keys[2],2,key_color); /* Cross */
            danzeff_draw_keychar(bx,by,DZ_CELL_W,DZ_CELL_H,keys[3],3,key_color); /* Circle */
        }
        ui_fill_rect(0,FOOT_Y,480,FOOT_H,UI_COLOR_BG);
        ui_fill_rect(0,FOOT_Y,480,1,UI_COLOR_LINE);
        font_draw_box(10,247,460,1,"ANALOG: cell   LEFT/RIGHT: cursor   FACE BUTTONS: type",UI_COLOR_SUB,0);
        font_draw_box(10,259,460,1,"L: numbers   R: shift   UP: delete   DOWN/START: search   SELECT: cancel",UI_COLOR_SUB,0);
        ui_present();sceKernelDelayThread(16000);
    }
    return 0;
}

int ui_text_input(const char *title,char *buf,size_t cap){
    if(title && !strcmp(title,"SEARCH")){
        int mode=settings_search_input();
        if(mode==1)return ui_text_input_sony(title,buf,cap);
        if(mode==2)return ui_text_input_danzeff(title,buf,cap);
    }
    return ui_text_input_current(title,buf,cap);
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


/* page is zero-based so API page 1 is rendered without a misleading PAGE 2 badge. */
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
