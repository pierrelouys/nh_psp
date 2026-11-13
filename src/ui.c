#include "app.h"
#include "font.h"
#include <stdlib.h>

static uint32_t *g_draw_fb,*g_display_fb;
static uint32_t g_last_buttons;
static char g_msg_title[64],g_msg_body[256];
static int g_msg_screen;   /* 1 while the last thing drawn was a ui_message screen */
static size_t fb_bytes(void){return(size_t)FB_W*(size_t)SCREEN_H*sizeof(uint32_t);}
static uint32_t *framebuffer(void){return g_draw_fb;}
static unsigned int now_ms(void){return (unsigned int)(sceKernelGetSystemTimeLow()/1000u);}

/* Free-memory measurement: keep the allocation algorithm from the supplied
 * sample, including its dedicated 16 KiB user thread. The UI thread waits for
 * that worker at controlled idle/input boundaries, so application code does
 * not allocate while the probe temporarily occupies almost all free heap. */
#define FREE_MEM_MIB (1024U * 1024U)
#define FREE_MEM_POINTER_BATCH 10U
#define FREE_MEM_REFRESH_MS 10000U
static volatile uint32_t g_free_memory_worker_result;
static volatile int g_free_memory_worker_done;
static uint32_t g_free_memory_bytes;
static unsigned int g_free_memory_sample_ms;
static unsigned int g_free_memory_last_attempt_ms;
static int g_free_memory_valid;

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
    g_free_memory_worker_result=0;
    g_free_memory_worker_done=0;
    worker=sceKernelCreateThread("NHPSP FreeMem",free_memory_worker,32,0x4000,PSP_THREAD_ATTR_USER,NULL);
    if(worker<0)return;
    start_result=sceKernelStartThread(worker,0,NULL);
    if(start_result<0){sceKernelDeleteThread(worker);return;}

    /* Waiting here is intentional: the sample's worker performs a near-total
     * heap probe. Pausing app allocations until it returns prevents the probe
     * from racing the decoder/network/UI and avoids allocation failures. The
     * already-presented frame remains visible while the worker runs. */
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

static void draw_free_memory_overlay(void){
    char label[32];
    int width,x;
    if(!settings_show_free_memory())return;
    if(g_free_memory_valid){
        unsigned int whole=g_free_memory_bytes/FREE_MEM_MIB;
        unsigned int hundredths=((g_free_memory_bytes%FREE_MEM_MIB)*100U)/FREE_MEM_MIB;
        snprintf(label,sizeof(label),"FREE %u.%02u MiB",whole,hundredths);
    }else snprintf(label,sizeof(label),"FREE --");
    width=font_width(1,label);
    x=SCREEN_W-8-width;
    if(x<4)x=4;
    /* Alpha text only: no panel, clear, backing allocation, or layout shift. */
    font_draw_box(x,2,SCREEN_W-x-4,1,label,0xC8FFFFFF,0);
}

int ui_free_memory_get(uint32_t *bytes){
    if(!bytes || !g_free_memory_valid || !settings_show_free_memory())return 0;
    *bytes=g_free_memory_bytes;
    return 1;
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
void ui_shutdown(void){sceDisplaySetFrameBuf(NULL,0,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_IMMEDIATE);font_shutdown();sceGuTerm();g_draw_fb=g_display_fb=NULL;}
void ui_clear(uint32_t color){g_msg_screen=0;uint32_t *fb=framebuffer();if(!fb)return;for(int y=0;y<SCREEN_H;y++)for(int x=0;x<SCREEN_W;x++)fb[y*FB_W+x]=color;}
void ui_fill_rect(int x,int y,int w,int h,uint32_t color){uint32_t *fb=framebuffer();if(!fb||w<=0||h<=0)return;if(x<0){w+=x;x=0;}if(y<0){h+=y;y=0;}if(x+w>SCREEN_W)w=SCREEN_W-x;if(y+h>SCREEN_H)h=SCREEN_H-y;if(w<=0||h<=0)return;for(int yy=0;yy<h;yy++){uint32_t *row=fb+(y+yy)*FB_W+x;for(int xx=0;xx<w;xx++)row[xx]=color;}}
void ui_draw_bitmap(const uint32_t *pixels,int pw,int ph,int x,int y,int w,int h){uint32_t *fb=framebuffer();if(!fb||!pixels||pw<=0||ph<=0||w<=0||h<=0)return;for(int dy=0;dy<h;dy++){int sy=(int)((long long)dy*ph/h),yy=y+dy;if(yy<0||yy>=SCREEN_H)continue;for(int dx=0;dx<w;dx++){int sx=(int)((long long)dx*pw/w),xx=x+dx;if(xx<0||xx>=SCREEN_W)continue;fb[yy*FB_W+xx]=pixels[sy*pw+sx];}}}
void ui_draw_bitmap_crop(const uint32_t *pixels,int pw,int ph,int sx,int sy,int sw,int sh,int x,int y,int w,int h){uint32_t *fb=framebuffer();if(!fb||!pixels||sw<=0||sh<=0||w<=0||h<=0)return;for(int dy=0;dy<h;dy++){int srcy=sy+(int)((long long)dy*sh/h),yy=y+dy;if(srcy<0||srcy>=ph||yy<0||yy>=SCREEN_H)continue;for(int dx=0;dx<w;dx++){int srcx=sx+(int)((long long)dx*sw/w),xx=x+dx;if(srcx<0||srcx>=pw||xx<0||xx>=SCREEN_W)continue;fb[yy*FB_W+xx]=pixels[srcy*pw+srcx];}}}
void ui_present(void){if(!g_draw_fb||!g_display_fb)return;draw_free_memory_overlay();font_flush(g_draw_fb,FB_W);sceKernelDcacheWritebackAll();
    /* NEXTFRAME only takes effect at the following vblank. Wait for it *after*
     * queuing the swap, so the caller never starts drawing into the buffer
     * that is still on screen (that was the flicker on tight redraw loops). */
    sceDisplaySetFrameBuf(g_draw_fb,FB_W,PSP_DISPLAY_PIXEL_FORMAT_8888,PSP_DISPLAY_SETBUF_NEXTFRAME);
    uint32_t *old=g_display_fb;g_display_fb=g_draw_fb;g_draw_fb=old;
    sceDisplayWaitVblankStart();}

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
    ui_fill_rect(0,FOOT_Y,480,FOOT_H,0xFF17191E);
    font_draw(10,FOOT_TY,1,text,0xFF999999);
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
    if(selected && font_width(scale,title)>w){ui_draw_marquee(x,y,w,scale,title,0xFFFFFFFF);}
    else{char b[192];fit_ellipsis(b,sizeof(b),title,w,scale);font_draw_box(x,y,w,scale,b,0xFFFFFFFF,0);}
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
    for(int i=0;i<4;i++){int h=4+i*3;ui_fill_rect(x+i*6,y+12-h,4,h,i<lit?0xFF5CD68A:0xFF3A3D45);}
}
enum{PANEL_H=80,PANEL_Y=264-PANEL_H};
static void draw_info_panel(const LoadInfo *li){
    char speed[24],size[56],el[16],sig[20];
    fmt_loadinfo(li,speed,sizeof(speed),size,sizeof(size),el,sizeof(el),sig,sizeof(sig));
    int y0=PANEL_Y;
    ui_fill_rect(12,y0,456,PANEL_H,0xFF17191E);
    font_draw_box(20,y0+5,440,1,(li->activity&&*li->activity)?li->activity:"Working",0xFFFFFFFF,0);
    ui_fill_rect(20,y0+25,440,8,0xFF2B2E36);
    if(li->total>0&&li->bytes>=0){
        int w=(int)((long long)li->bytes*440/li->total);if(w>440)w=440;
        ui_fill_rect(20,y0+25,w,8,0xFF4682D2);
    }else{   /* size unknown: sliding segment so it never looks frozen */
        int seg=80,pos=(int)((now_ms()/6u)%(unsigned)(440+seg))-seg;
        int x0=pos<0?0:pos,x1=pos+seg>440?440:pos+seg;
        if(x1>x0)ui_fill_rect(20+x0,y0+25,x1-x0,8,0xFF4682D2);
    }
    font_draw(20,y0+38,1,speed,0xFFDDDDDD);
    font_draw(140,y0+38,1,size,0xFFDDDDDD);
    font_draw(410,y0+38,1,el,0xFFAAAAAA);
    int pct=net_signal_percent();
    draw_signal_bars(20,y0+58,pct);
    font_draw(50,y0+56,1,sig,0xFFAAAAAA);
}
static void draw_scroll_bar(const LoadInfo *li){
    char speed[24],size[56],el[16],sig[20],bar[120];
    fmt_loadinfo(li,speed,sizeof(speed),size,sizeof(size),el,sizeof(el),sig,sizeof(sig));
    snprintf(bar,sizeof(bar),"%.50s | %s | %s | %s | %s",(li->activity&&*li->activity)?li->activity:"Working",speed,size,el,sig);
    /* Marquee: repeat the status until it is wider than the screen, then scroll it. */
    char buf[192];size_t n=0;buf[0]=0;
    char piece[130];snprintf(piece,sizeof(piece),"%.100s   |   ",bar);size_t pl=strlen(piece);
    do{if(n+pl>=sizeof(buf))break;memcpy(buf+n,piece,pl);n+=pl;buf[n]=0;}while(font_width(1,buf)<520);
    ui_fill_rect(0,FOOT_Y,480,FOOT_H,0xFF17191E);
    font_draw_box_wrap(0,FOOT_TY,480,1,buf,0xFFB8D4FF,(int)((now_ms()*50u)/1000u),4);
}
static void draw_message(const char *title,const char *message,const LoadInfo *li){
    ui_clear(0xFF0F1014);font_draw_box(12,10,456,2,title,0xFFFFFFFF,0);
    int y=42;char line[96];const char *p=message?message:"";
    while(*p&&y<FOOT_Y-4){int n=0;while(p[n]&&p[n]!='\n'&&n<(int)sizeof(line)-1)n++;memcpy(line,p,(size_t)n);line[n]=0;char b[96];fit_ellipsis(b,sizeof(b),line,456,1);font_draw(12,y,1,b,0xFFFFFFFF);y+=18;p+=n;if(*p=='\n')p++;}
    if(li){
        if(y<=PANEL_Y-4)draw_info_panel(li);   /* room: show the full panel */
        else draw_scroll_bar(li);              /* tight: fall back to the marquee */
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
        ui_clear(0xFF0D0E12);
        font_draw(12,10,2,"NHPSP",0xFFFFFFFF);
        for(int i=0;i<N;i++){
            int y=52+i*31;
            ui_fill_rect(18,y,444,27,i==selected?0xFF4682D2:0xFF24262C);
            font_draw(30,y+5,1,items[i],0xFFFFFFFF);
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
    enum{COLS=10,CW=44,CH=30,GX=20,GY=72,STEP=33};
    size_t len=strlen(buf);
    int row=1,col=0;
    ui_wait_buttons_released();
    for(;;){
        ui_clear(0xFF101217);
        font_draw(12,6,2,title,0xFFFFFFFF);
        ui_fill_rect(12,38,456,28,0xFF24262C);
        char shown[160];
        const char *t=buf;
        while(font_width(1,t)>420&&*t)t++;     /* show the tail if it overflows */
        snprintf(shown,sizeof(shown),"%s_",t);
        font_draw(20,44,1,shown,0xFFFFFFFF);
        for(int r=0;r<4;r++)for(int c=0;c<COLS;c++){
            int x=GX+c*CW,y=GY+r*STEP;
            ui_fill_rect(x,y,CW-4,CH,(r==row&&c==col)?0xFF4682D2:0xFF24262C);
            char b[2]={rows[r][c],0};
            font_draw(x+16,y+8,1,b,0xFFFFFFFF);
        }
        for(int c=0;c<4;c++){
            int x=GX+c*110,y=GY+4*STEP;
            ui_fill_rect(x,y,106,CH,(row==4&&c==col)?0xFF4682D2:0xFF24262C);
            font_draw(x+53-font_width(1,bottom[c])/2,y+8,1,bottom[c],0xFFFFFFFF);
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
    enum{ROW_H=29,TOP=42,VISIBLE=7};
    int sel=(start>=0&&start<count)?start:0,first=0;
    ui_wait_buttons_released();
    for(;;){
        if(sel<first)first=sel;
        if(sel>=first+VISIBLE)first=sel-VISIBLE+1;
        ui_clear(0xFF0D0E12);
        font_draw(12,8,2,title,0xFFFFFFFF);
        for(int i=0;i<VISIBLE&&first+i<count;i++){
            int idx=first+i,y=TOP+i*ROW_H;
            ui_fill_rect(12,y,456,ROW_H-4,idx==sel?0xFF4682D2:0xFF24262C);
            char b[96];fit_ellipsis(b,sizeof(b),labels[idx],432,1);
            font_draw(22,y+6,1,b,0xFFFFFFFF);
        }
        if(first>0)font_draw(460,TOP-14,1,"^",0xFFBBBBBB);
        if(first+VISIBLE<count)font_draw(460,TOP+VISIBLE*ROW_H-8,1,"v",0xFFBBBBBB);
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
    ui_clear(0xFF0D0E12);
    font_draw(8,5,1,title?title:"GALLERIES",0xFFFFFFFF);
    if(page>0){char pbuf[40];snprintf(pbuf,sizeof(pbuf),"%d",page);font_draw(446,5,1,pbuf,0xFFBBBBBB);}

    const int card_w=232,card_h=104, gap_x=8, gap_y=6, top=26;
    for(int i=0;i<count;i++){
        int col=i&1,row=i>>1;
        int x=8+col*(card_w+gap_x),y=top+row*(card_h+gap_y);
        if(i==selected)ui_fill_rect(x-2,y-2,card_w+4,card_h+4,0xFF4682D2);
        ui_fill_rect(x,y,card_w,card_h,0xFF24262C);

        if(g[i].thumb_pixels){
            int tw=62,th=90;
            if(g[i].thumb_w>0&&g[i].thumb_h>0){
                if((long)g[i].thumb_w*90>(long)g[i].thumb_h*62)
                    th=(int)((long)g[i].thumb_h*62/g[i].thumb_w);
                else
                    tw=(int)((long)g[i].thumb_w*90/g[i].thumb_h);
            }
            ui_draw_bitmap(g[i].thumb_pixels,g[i].thumb_w,g[i].thumb_h,
                           x+4+(62-tw)/2,y+5+(90-th)/2,tw,th);
        }else{
            font_draw(x+19,y+43,2,"—",0xFF888888);
        }

        draw_title_cell(x+72,y+10,150,1,g[i].title,i==selected);
        char idbuf[40];snprintf(idbuf,sizeof(idbuf),"%d",g[i].id);
        font_draw(x+72,y+80,1,idbuf,0xFFAAAAAA);
        if(fav_has(g[i].id))font_draw(x+190,y+80,1,"FAV",0xFF37C8FF);
    }

    draw_footer(page>0?SYM_CROSS " Open   L/R Page   " SYM_SQUARE " Favorite   " SYM_TRIANGLE " Back":SYM_CROSS " Open   " SYM_SQUARE " Favorite   " SYM_TRIANGLE " Back");
    ui_present();
}

int ui_poll(void){
    SceCtrlData pad;
    sceCtrlReadBufferPositive(&pad,1);
    if(pad.Buttons==0)free_memory_refresh_if_due(0);
    sceCtrlReadBufferPositive(&pad,1);
    uint32_t now=pad.Buttons,pressed=now&~g_last_buttons;g_last_buttons=now;
    if(pressed)sceKernelDelayThread(120000);else sceKernelDelayThread(30000);
    return(int)pressed;
}
void ui_read_input(uint32_t *pressed,uint32_t *held,int *analog_x,int *analog_y){
    SceCtrlData pad;
    sceCtrlReadBufferPositive(&pad,1);
    if(pad.Buttons==0)free_memory_refresh_if_due(0);
    sceCtrlReadBufferPositive(&pad,1);
    uint32_t now=pad.Buttons;
    if(pressed)*pressed=now&~g_last_buttons;if(held)*held=now;
    if(analog_x)*analog_x=(int)pad.Lx-128;if(analog_y)*analog_y=(int)pad.Ly-128;
    g_last_buttons=now;
}
void ui_wait_exit(void){ui_wait_buttons_released();for(;;){SceCtrlData pad;sceCtrlReadBufferPositive(&pad,1);if(pad.Buttons&PSP_CTRL_TRIANGLE){sceKernelDelayThread(120000);return;}sceKernelDelayThread(30000);}}

/* Startup connection screen: live Wi-Fi signal while the PSP joins the network. */
void ui_connect_status(const char *name,const char *status,int pct,long secs){
    ui_clear(0xFF0F1014);
    font_draw_box(12,10,456,2,"NHPSP",0xFFFFFFFF,0);
    font_draw(12,52,1,"Connecting to",0xFFAAAAAA);
    char b[96];fit_ellipsis(b,sizeof(b),name?name:"",456,1);
    font_draw(12,72,1,b,0xFFFFFFFF);
    font_draw(12,96,1,status?status:"",0xFFDDDDDD);
    int lit=pct<=0?0:pct>=75?4:pct>=50?3:pct>=25?2:1;
    for(int i=0;i<4;i++){int h=10+i*10;ui_fill_rect(20+i*22,172-h,16,h,i<lit?0xFF5CD68A:0xFF3A3D45);}
    char sig[40];
    if(pct>=0)snprintf(sig,sizeof(sig),"Signal strength %d%%",pct);else snprintf(sig,sizeof(sig),"Signal strength --");
    font_draw(120,128,1,sig,0xFFFFFFFF);
    ui_fill_rect(120,152,300,8,0xFF2B2E36);
    if(pct>0)ui_fill_rect(120,152,pct>100?300:pct*3,8,0xFF5CD68A);
    snprintf(b,sizeof(b),"%lds",secs);
    font_draw(120,176,1,b,0xFFAAAAAA);
    g_msg_screen=0;
    ui_present();
}
