#include "app.h"
#include "font.h"
#include "naga10_data.h"

#define FONT_QUEUE_MAX 96
#define FONT_TEXT_MAX 192
typedef struct { int x,y,w,scale,scroll_px,wrap,gap_px,rotated,big; uint32_t color; char text[FONT_TEXT_MAX]; } FontCmd;
static FontCmd g_queue[FONT_QUEUE_MAX];
static int g_queue_count, g_font_ready;
static unsigned int g_gu_list[32768] __attribute__((aligned(64)));
static unsigned int utf8_next(const char **ps){const unsigned char*s=(const unsigned char*)*ps;unsigned int cp;if(!*s)return 0;if(s[0]<0x80){*ps=(const char*)(s+1);return s[0];}if((s[0]&0xE0)==0xC0&&s[1]){cp=((unsigned int)(s[0]&31)<<6)|(s[1]&63);*ps=(const char*)(s+2);return cp;}if((s[0]&0xF0)==0xE0&&s[1]&&s[2]){cp=((unsigned int)(s[0]&15)<<12)|((unsigned int)(s[1]&63)<<6)|(s[2]&63);*ps=(const char*)(s+3);return cp;}if((s[0]&0xF8)==0xF0&&s[1]&&s[2]&&s[3]){cp=((unsigned int)(s[0]&7)<<18)|((unsigned int)(s[1]&63)<<12)|((unsigned int)(s[2]&63)<<6)|(s[3]&63);*ps=(const char*)(s+4);return cp;}*ps=(const char*)(s+1);return '?';}
static const Naga10Map *naga10_find(unsigned int cp){unsigned int lo=0,hi=naga10_unicode_map_count;while(lo<hi){unsigned int m=lo+(hi-lo)/2U,k=naga10_unicode_map[m].codepoint;if(k<cp)lo=m+1U;else hi=m;}return lo<naga10_unicode_map_count&&naga10_unicode_map[lo].codepoint==cp?&naga10_unicode_map[lo]:NULL;}
static int glyph_width(unsigned int cp){const Naga10Map*m;if(cp>=0x20&&cp<=0x7e)return 5;m=naga10_find(cp);return m?(int)m->width:5;}
static int text_width(int scale,const char*s){int w=0;while(s&&*s){unsigned int cp=utf8_next(&s);w+=(glyph_width(cp)+1)*scale;}return w;}
int font_init(void){g_queue_count=0;g_font_ready=1;return 1;}
void font_shutdown(void){g_queue_count=0;g_font_ready=0;}
void font_draw_box(int x,int y,int w,int scale,const char*s,uint32_t color,int scroll){FontCmd*c;if(!s||!*s||!g_font_ready||w<=0||g_queue_count>=FONT_QUEUE_MAX)return;c=&g_queue[g_queue_count++];c->x=x;c->y=y;c->w=w;c->scale=scale<1?1:scale;c->scroll_px=scroll<0?0:scroll;c->wrap=0;c->gap_px=0;c->rotated=0;c->big=0;c->color=color;strncpy(c->text,s,FONT_TEXT_MAX-1);c->text[FONT_TEXT_MAX-1]=0;}
void font_draw(int x,int y,int scale,const char*s,uint32_t color){font_draw_box(x,y,SCREEN_W-x,scale,s,color,0);}
void font_draw_rotated(int x,int y,int scale,const char*s,uint32_t color){
    FontCmd*c;
    if(!s||!*s||!g_font_ready||g_queue_count>=FONT_QUEUE_MAX)return;
    c=&g_queue[g_queue_count++];
    c->x=x;c->y=y;c->scale=scale<1?1:scale;c->w=text_width(c->scale,s);
    c->scroll_px=0;c->wrap=0;c->gap_px=0;c->rotated=1;c->big=0;c->color=color;
    strncpy(c->text,s,FONT_TEXT_MAX-1);c->text[FONT_TEXT_MAX-1]=0;
}
void font_draw_box_wrap(int x,int y,int w,int scale,const char*s,uint32_t color,int scroll,int gap){FontCmd*c;if(!s||!*s||!g_font_ready||w<=0||g_queue_count>=FONT_QUEUE_MAX)return;c=&g_queue[g_queue_count++];c->x=x;c->y=y;c->w=w;c->scale=scale<1?1:scale;c->scroll_px=scroll<0?0:scroll;c->wrap=1;c->gap_px=gap<4?4:gap;c->rotated=0;c->big=0;c->color=color;strncpy(c->text,s,FONT_TEXT_MAX-1);c->text[FONT_TEXT_MAX-1]=0;}
int font_width(int scale,const char*s){if(scale<1)scale=1;return text_width(scale,s);}
int font_line_height(int scale){return (scale<1?1:scale)*12;}
int font_ascent(int scale){return (scale<1?1:scale)*9;}
static void draw_glyph(uint32_t*fb,int stride,int x,int y,int clip0,int clip1,int scale,uint32_t color,unsigned int glyph,int full){int sw=full?10:5,dw=sw+1,dh=11;if(glyph>=(unsigned int)(full?NAGA10_FULL_GLYPHS:NAGA10_HALF_GLYPHS))glyph=0;for(int yy=0;yy<dh;yy++){int gy=yy*10/dh;unsigned int bits=full?(unsigned int)zenkaku_font10[glyph*10U+(unsigned int)gy]:(unsigned int)hankaku_font10[glyph*10U+(unsigned int)gy];for(int xx=0;xx<dw;xx++){int gx=xx*sw/dw;if(!(bits&(1U<<gx)))continue;for(int sy=0;sy<scale;sy++){int py=y+yy*scale+sy;if(py<0||py>=SCREEN_H)continue;uint32_t*row=fb+py*stride;for(int sx=0;sx<scale;sx++){int px=x+xx*scale+sx;if(px>=clip0&&px<clip1&&px>=0&&px<SCREEN_W)row[px]=color;}}}}}
static void draw_pass(const FontCmd*c,uint32_t*fb,int stride,int x){const char*p=c->text;while(*p){unsigned int cp=utf8_next(&p);const Naga10Map*m=NULL;int full=0,sw=5;unsigned int glyph;if(cp>=0x20&&cp<=0x7e)glyph=cp-0x20;else if((m=naga10_find(cp))!=NULL){glyph=m->glyph;sw=m->width;full=sw==10;}else glyph='?'-0x20;draw_glyph(fb,stride,x,c->y,c->x,c->x+c->w,c->scale,c->color,glyph,full);x+=(sw+1)*c->scale;if(x>=c->x+c->w)break;}}

/* 1.5x text: each 6x11 cell (5 px glyph + 1 px gap) becomes 9x16. */
#define BIG_CW 9
#define BIG_CH 16
int font_width_big(const char*s){int n=0;while(s&&*s){n+=BIG_CW;s++;}return n;}
int font_height_big(void){return BIG_CH;}
void font_draw_big(int x,int y,const char*s,uint32_t color){
    FontCmd*c;
    if(!s||!*s||!g_font_ready||g_queue_count>=FONT_QUEUE_MAX)return;
    c=&g_queue[g_queue_count++];
    c->x=x;c->y=y;c->scale=1;c->w=font_width_big(s);c->scroll_px=0;c->wrap=0;c->gap_px=0;
    c->rotated=0;c->big=1;c->color=color;
    strncpy(c->text,s,FONT_TEXT_MAX-1);c->text[FONT_TEXT_MAX-1]=0;
}
static void draw_pass_big(const FontCmd*c,uint32_t*fb,int stride){
    int x=c->x;
    for(const char*p=c->text;*p;p++){
        unsigned int cp=(unsigned char)*p,glyph=(cp>=0x20&&cp<=0x7e)?cp-0x20:'?'-0x20;
        for(int oy=0;oy<BIG_CH;oy++){
            int py=c->y+oy,gy=(oy*11/BIG_CH)*10/11;
            unsigned int bits=hankaku_font10[glyph*10U+(unsigned int)gy];
            if(py<0||py>=SCREEN_H)continue;
            for(int ox=0;ox<BIG_CW;ox++){
                int px=x+ox,gx=(ox*6/BIG_CW)*5/6;
                if(px<0||px>=SCREEN_W||!(bits&(1U<<gx)))continue;
                fb[py*stride+px]=c->color;
            }
        }
        x+=BIG_CW;
    }
}
/* Draw text rotated 90 degrees clockwise. x/y identify the top-left of the
 * rotated bounding box; the text advances down the physical screen. */
static void draw_glyph_rotated(uint32_t*fb,int stride,int x,int y,int scale,
                                uint32_t color,unsigned int glyph,int full,int cursor){
    int sw=full?10:5,dw=sw+1,dh=11;
    if(glyph>=(unsigned int)(full?NAGA10_FULL_GLYPHS:NAGA10_HALF_GLYPHS))glyph=0;
    for(int yy=0;yy<dh;yy++){
        int gy=yy*10/dh;
        unsigned int bits=full?(unsigned int)zenkaku_font10[glyph*10U+(unsigned int)gy]
                              :(unsigned int)hankaku_font10[glyph*10U+(unsigned int)gy];
        for(int xx=0;xx<dw;xx++){
            int gx=xx*sw/dw;
            if(!(bits&(1U<<gx)))continue;
            for(int sy=0;sy<scale;sy++)for(int sx=0;sx<scale;sx++){
                int local_y=yy*scale+sy;
                int local_x=cursor+xx*scale+sx;
                int px=x+(dh*scale-1-local_y),py=y+local_x;
                if(px>=0&&px<SCREEN_W&&py>=0&&py<SCREEN_H)
                    fb[py*stride+px]=color;
            }
        }
    }
}
static void draw_pass_rotated(const FontCmd*c,uint32_t*fb,int stride){
    const char*p=c->text;int cursor=0;
    while(*p){
        unsigned int cp=utf8_next(&p);const Naga10Map*m=NULL;int full=0,sw=5;unsigned int glyph;
        if(cp>=0x20&&cp<=0x7e)glyph=cp-0x20;
        else if((m=naga10_find(cp))!=NULL){glyph=m->glyph;sw=m->width;full=sw==10;}
        else glyph='?'-0x20;
        draw_glyph_rotated(fb,stride,c->x,c->y,c->scale,c->color,glyph,full,cursor);
        cursor+=(sw+1)*c->scale;
        if(cursor>=c->w)break;
    }
}
void font_flush(uint32_t*fb,int stride){if(!g_font_ready||!fb){g_queue_count=0;return;}for(int i=0;i<g_queue_count;i++){FontCmd*c=&g_queue[i];int total=text_width(c->scale,c->text);if(c->big){draw_pass_big(c,fb,stride);}else if(c->rotated){draw_pass_rotated(c,fb,stride);}else if(c->wrap&&total>c->w){int cyc=total+c->gap_px,off=cyc?c->scroll_px%cyc:0;draw_pass(c,fb,stride,c->x-off);draw_pass(c,fb,stride,c->x+cyc-off);}else draw_pass(c,fb,stride,c->x-c->scroll_px);}g_queue_count=0;}
