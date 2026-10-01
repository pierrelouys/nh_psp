#include "app.h"
#include "font.h"

static uint32_t *g_draw_fb,*g_display_fb;
static uint32_t g_last_buttons;
static size_t fb_bytes(void){return(size_t)FB_W*(size_t)SCREEN_H*sizeof(uint32_t);}
static uint32_t *framebuffer(void){return g_draw_fb;}
static unsigned int now_ms(void){return (unsigned int)(sceKernelGetSystemTimeLow()/1000u);}

typedef struct {
    int arena; int ordblks; int smblks; int hblks; int hblkhd;
    int usmblks; int fsmblks; int uordblks; int fordblks; int keepcost;
} NhMallInfo;
extern NhMallInfo mallinfo(void) __attribute__((weak));

static void ui_heap_stats(size_t *used_bytes, size_t *free_bytes, int *from_malloc) {
    if (used_bytes) *used_bytes = 0;
    if (free_bytes) *free_bytes = 0;
    if (from_malloc) *from_malloc = 0;
    if (mallinfo) {
        NhMallInfo mi = mallinfo();
        if (used_bytes) *used_bytes = mi.uordblks > 0 ? (size_t)mi.uordblks : 0;
        if (free_bytes) *free_bytes = mi.fordblks > 0 ? (size_t)mi.fordblks : 0;
        if (from_malloc) *from_malloc = 1;
        return;
    }
    /* Fallback is explicitly labeled user-partition free memory.
       sceKernelTotalFreeMemSize() reports the kernel partition and is not an
       appropriate measure of this process's malloc heap. */
    if (free_bytes) *free_bytes = (size_t)pspSdkTotalFreeUserMemSize();
}

static void ui_draw_status_bar(void) {
    size_t used=0,free_mem=0; int heap_stats=0;
    ui_heap_stats(&used,&free_mem,&heap_stats);
    char d[128];
    if (heap_stats) {
        snprintf(d,sizeof(d),"MEM U %.1f MB  F %.1f MB   DL %5.1f KB/s",
                 (double)used/(1024.0*1024.0),
                 (double)free_mem/(1024.0*1024.0),
                 http_current_download_kbps());
    } else {
        snprintf(d,sizeof(d),"MEM USER-FREE %.1f MB   DL %5.1f KB/s",
                 (double)free_mem/(1024.0*1024.0),
                 http_current_download_kbps());
    }
    ui_fill_rect(0,250,480,22,0xE8000000);
    font_draw(5,253,1,d,0xFFFFFFFF);
}

int ui_init(void){
    sceDisplaySetMode(0,SCREEN_W,SCREEN_H);sceGuInit();
    uint8_t *edram=(uint8_t*)sceGeEdramGetAddr();if(!edram)return 0;
    g_display_fb=(uint32_t*)edram;g_draw_fb=(uint32_t*)(edram+fb_bytes());
    memset(g_display_fb,0,fb_bytes());memset(g_draw_fb,0,fb_bytes());sceKernelDcacheWritebackAll();
    if(!font_init())return 0;
    sceDisplaySetFrameBuf(g_display_fb,FB_W,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_NEXTFRAME);sceDisplayWaitVblankStart();
    ui_clear(0xFF0E0F12);ui_present();return 1;
}
void ui_status_tick(void){
    if(!g_draw_fb||!g_display_fb)return;
    /* During a blocking curl transfer the current UI frame is already on
       g_display_fb. Update only the status strip in-place so we do not swap in
       an old back-buffer image while the network is running. */
    uint32_t *saved_draw=g_draw_fb;
    g_draw_fb=g_display_fb;
    ui_draw_status_bar();
    font_flush(g_draw_fb,FB_W);
    sceKernelDcacheWritebackAll();
    g_draw_fb=saved_draw;
}
void ui_shutdown(void){sceDisplaySetFrameBuf(NULL,0,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_IMMEDIATE);font_shutdown();sceGuTerm();g_draw_fb=g_display_fb=NULL;}
void ui_clear(uint32_t color){uint32_t *fb=framebuffer();if(!fb)return;for(int y=0;y<SCREEN_H;y++)for(int x=0;x<SCREEN_W;x++)fb[y*FB_W+x]=color;}
void ui_fill_rect(int x,int y,int w,int h,uint32_t color){uint32_t *fb=framebuffer();if(!fb||w<=0||h<=0)return;if(x<0){w+=x;x=0;}if(y<0){h+=y;y=0;}if(x+w>SCREEN_W)w=SCREEN_W-x;if(y+h>SCREEN_H)h=SCREEN_H-y;if(w<=0||h<=0)return;for(int yy=0;yy<h;yy++){uint32_t *row=fb+(y+yy)*FB_W+x;for(int xx=0;xx<w;xx++)row[xx]=color;}}
void ui_draw_bitmap(const uint32_t *pixels,int pw,int ph,int x,int y,int w,int h){uint32_t *fb=framebuffer();if(!fb||!pixels||pw<=0||ph<=0||w<=0||h<=0)return;for(int dy=0;dy<h;dy++){int sy=(int)((long long)dy*ph/h),yy=y+dy;if(yy<0||yy>=SCREEN_H)continue;for(int dx=0;dx<w;dx++){int sx=(int)((long long)dx*pw/w),xx=x+dx;if(xx<0||xx>=SCREEN_W)continue;fb[yy*FB_W+xx]=pixels[sy*pw+sx];}}}
void ui_draw_bitmap_crop(const uint32_t *pixels,int pw,int ph,int sx,int sy,int sw,int sh,int x,int y,int w,int h){uint32_t *fb=framebuffer();if(!fb||!pixels||sw<=0||sh<=0||w<=0||h<=0)return;for(int dy=0;dy<h;dy++){int srcy=sy+(int)((long long)dy*sh/h),yy=y+dy;if(srcy<0||srcy>=ph||yy<0||yy>=SCREEN_H)continue;for(int dx=0;dx<w;dx++){int srcx=sx+(int)((long long)dx*sw/w),xx=x+dx;if(srcx<0||srcx>=pw||xx<0||xx>=SCREEN_W)continue;fb[yy*FB_W+xx]=pixels[srcy*pw+srcx];}}}
void ui_present(void){if(!g_draw_fb||!g_display_fb)return;ui_draw_status_bar();font_flush(g_draw_fb,FB_W);sceKernelDcacheWritebackAll();sceDisplayWaitVblankStart();sceDisplaySetFrameBuf(g_draw_fb,FB_W,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_NEXTFRAME);uint32_t *old=g_display_fb;g_display_fb=g_draw_fb;g_draw_fb=old;}

static int utf8_prev(const char *s,int end){int i=end-1;if(i<0)return 0;while(i>0&&((unsigned char)s[i]&0xC0)==0x80)i--;return i;}
static void fit_ellipsis(char *out,size_t cap,const char *s,int maxw,int scale){
    if(!s){out[0]=0;return;}snprintf(out,cap,"%s",s);if(font_width(scale,out)<=maxw)return;
    const char *dots="...";int n=(int)strlen(out);
    while(n>0){n=utf8_prev(out,n);out[n]=0;char tmp[192];snprintf(tmp,sizeof(tmp),"%s%s",out,dots);if(font_width(scale,tmp)<=maxw){snprintf(out,cap,"%s",tmp);return;}}
    out[0]=0;
}
static int scroll_px_for(const char *s,int maxw,int scale){
    int total=font_width(scale,s);if(total<=maxw)return 0;
    int gap=32,cycle=total+gap;unsigned int t=now_ms();
    if(t<900u)return 0;
    return (int)(((t-900u)/90u)%cycle);
}
static void draw_title_cell(int x,int y,int w,int scale,const char *title,int selected){
    if(selected && font_width(scale,title)>w){font_draw_box_wrap(x,y,w,scale,title,0xFFFFFFFF,scroll_px_for(title,w,scale),28);}
    else{char b[192];fit_ellipsis(b,sizeof(b),title,w,scale);font_draw_box(x,y,w,scale,b,0xFFFFFFFF,0);}
}

void ui_message(const char *title,const char *message){ui_clear(0xFF0F1014);font_draw_box(12,8,456,2,title,0xFFFFFFFF,0);int y=38;char line[96];const char *p=message?message:"";while(*p&&y<234){int n=0;while(p[n]&&p[n]!='\n'&&n<(int)sizeof(line)-1)n++;memcpy(line,p,(size_t)n);line[n]=0;char b[96];fit_ellipsis(b,sizeof(b),line,456,1);font_draw(12,y,1,b,0xFFFFFFFF);y+=15;p+=n;if(*p=='\n')p++;}ui_present();}
void ui_wait_buttons_released(void){SceCtrlData pad;for(;;){sceCtrlReadBufferPositive(&pad,1);if(pad.Buttons==0)break;sceKernelDelayThread(30000);}g_last_buttons=0;sceKernelDelayThread(120000);}
int ui_error_choice(const char *message){ui_message("NHPSP",message);ui_wait_buttons_released();for(;;){SceCtrlData pad;sceCtrlReadBufferPositive(&pad,1);uint32_t b=pad.Buttons,pressed=b&~g_last_buttons;g_last_buttons=b;if(pressed&PSP_CTRL_CROSS){sceKernelDelayThread(120000);return PSP_CTRL_CROSS;}if(pressed&PSP_CTRL_TRIANGLE){sceKernelDelayThread(120000);return PSP_CTRL_TRIANGLE;}sceKernelDelayThread(30000);}}
static int keypad_digit(int k){static const int d[12]={1,2,3,4,5,6,7,8,9,-1,0,-1};return d[k];}
int ui_gallery_number(int initial){char num[12];snprintf(num,sizeof(num),"%d",initial>0?initial:0);int len=initial>0?(int)strlen(num):0,sel=0;ui_wait_buttons_released();for(;;){ui_clear(0xFF101217);font_draw(12,10,2,"OPEN GALLERY",0xFFFFFFFF);font_draw(14,38,1,"Gallery number",0xFFBBBBBB);ui_fill_rect(12,54,456,30,0xFF24262C);font_draw_box(20,64,430,2,num[0]?num:"_",0xFFFFFFFF,0);for(int k=0;k<12;k++){int col=k%3,row=k/3,x=112+col*86,y=96+row*36;if(k==sel)ui_fill_rect(x-4,y-3,70,30,0xFF4682D2);char b[4];int d=keypad_digit(k);if(d<0)snprintf(b,sizeof(b),k==9?"<":"OK");else snprintf(b,sizeof(b),"%d",d);font_draw(x+26-(int)strlen(b)*4,y+6,1,b,0xFFFFFFFF);}font_draw(12,228,1,"X Open   ○ Del   △ Cancel",0xFF999999);ui_present();int p=ui_poll();if(!p)continue;if(p&PSP_CTRL_TRIANGLE)return -1;if(p&PSP_CTRL_UP){sel-=3;if(sel<0)sel+=12;}else if(p&PSP_CTRL_DOWN){sel+=3;if(sel>=12)sel-=12;}else if(p&PSP_CTRL_LEFT){sel--;if(sel<0)sel=11;}else if(p&PSP_CTRL_RIGHT){sel++;if(sel>=12)sel=0;}else if(p&PSP_CTRL_CIRCLE){if(len>0)num[--len]=0;}else if(p&PSP_CTRL_CROSS){int d=keypad_digit(sel);if(d<0&&sel==11){if(len>0)return atoi(num);}else if(d>=0&&len<6){if(len==0&&d==0)continue;num[len++]=(char)('0'+d);num[len]=0;}else if(d<0&&sel==9&&len>0)num[--len]=0;}}}

void ui_home(const Gallery *g,int count,int selected,int page){
    ui_clear(0xFF0D0E12);font_draw(8,4,1,"NHPSP",0xFFFFFFFF);char pbuf[32];snprintf(pbuf,sizeof(pbuf),"%d",page);font_draw(452,4,1,pbuf,0xFFBBBBBB);
    for(int i=0;i<count;i++){int col=i&1,row=i>>1,x=col?244:6,y=22+row*54,w=226,h=50;if(i==selected)ui_fill_rect(x-2,y-2,w+4,h+4,0xFF4682D2);ui_fill_rect(x,y,w,h,0xFF24262C);if(g[i].thumb_pixels){int tw=34,th=46;if(g[i].thumb_w>0&&g[i].thumb_h>0){if((long)g[i].thumb_w*46>(long)g[i].thumb_h*34)th=(int)((long)g[i].thumb_h*34/g[i].thumb_w);else tw=(int)((long)g[i].thumb_w*46/g[i].thumb_h);}ui_draw_bitmap(g[i].thumb_pixels,g[i].thumb_w,g[i].thumb_h,x+3+(34-tw)/2,y+2+(46-th)/2,tw,th);}else font_draw(x+7,y+17,1,"—",0xFF888888);draw_title_cell(x+42,y+6,178,1,g[i].title,i==selected);char idbuf[40];snprintf(idbuf,sizeof(idbuf),"%d",g[i].id);font_draw(x+42,y+32,1,idbuf,0xFFAAAAAA);}
    font_draw(8,228,1,"X Open   □ Jump   △ Back",0xFF999999);ui_present();
}
int ui_poll(void){SceCtrlData pad;sceCtrlReadBufferPositive(&pad,1);uint32_t now=pad.Buttons,pressed=now&~g_last_buttons;g_last_buttons=now;if(pressed)sceKernelDelayThread(120000);else sceKernelDelayThread(30000);return(int)pressed;}
void ui_read_input(uint32_t *pressed,uint32_t *held,int *analog_x,int *analog_y){SceCtrlData pad;sceCtrlReadBufferPositive(&pad,1);uint32_t now=pad.Buttons;if(pressed)*pressed=now&~g_last_buttons;if(held)*held=now;if(analog_x)*analog_x=(int)pad.Lx-128;if(analog_y)*analog_y=(int)pad.Ly-128;g_last_buttons=now;}
void ui_wait_exit(void){ui_wait_buttons_released();for(;;){SceCtrlData pad;sceCtrlReadBufferPositive(&pad,1);if(pad.Buttons&PSP_CTRL_TRIANGLE){sceKernelDelayThread(120000);return;}sceKernelDelayThread(30000);}}
