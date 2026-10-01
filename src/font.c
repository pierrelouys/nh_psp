#include "app.h"
#include "font.h"
#include <intraFont.h>
#include <pspgu.h>

#define FONT_QUEUE_MAX 96
#define FONT_TEXT_MAX 192

typedef struct {
    int x, y, w, h, scale, scroll_px, wrap, gap_px;
    uint32_t color;
    char text[FONT_TEXT_MAX];
} FontCmd;

static FontCmd g_queue[FONT_QUEUE_MAX];
static int g_queue_count;
static int g_font_ready;
static intraFont *g_latin;
static intraFont *g_japanese;
static intraFont *g_korean;
static intraFont *g_chinese;
static unsigned int g_gu_list[32768] __attribute__((aligned(64)));

static int is_japanese_cp(unsigned int cp) {
    return (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF) ||
           (cp >= 0xFF66 && cp <= 0xFF9F) || cp==0x25B3 || cp==0x25A1 || cp==0x25CB || cp==0x00D7;
}
static int is_korean_cp(unsigned int cp) {
    return (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3130 && cp <= 0x318F) ||
           (cp >= 0xAC00 && cp <= 0xD7AF);
}
static int is_chinese_cp(unsigned int cp) {
    return cp >= 0x3400 && cp <= 0x9FFF;
}
static unsigned int utf8_next(const char **ps) {
    const unsigned char *s=(const unsigned char*)*ps;
    if(!*s)return 0;
    unsigned int cp;
    if(s[0]<0x80){*ps=(const char*)(s+1);return s[0];}
    if((s[0]&0xE0)==0xC0 && s[1]){cp=((unsigned int)(s[0]&0x1F)<<6)|(s[1]&0x3F);*ps=(const char*)(s+2);return cp;}
    if((s[0]&0xF0)==0xE0 && s[1]&&s[2]){cp=((unsigned int)(s[0]&0x0F)<<12)|((unsigned int)(s[1]&0x3F)<<6)|(s[2]&0x3F);*ps=(const char*)(s+3);return cp;}
    if((s[0]&0xF8)==0xF0 && s[1]&&s[2]&&s[3]){cp=((unsigned int)(s[0]&7)<<18)|((unsigned int)(s[1]&0x3F)<<12)|((unsigned int)(s[2]&0x3F)<<6)|(s[3]&0x3F);*ps=(const char*)(s+4);return cp;}
    *ps=(const char*)(s+1);return '?';
}
static int text_kind(const char *s) {
    int jp=0,ko=0,zh=0;
    while(s && *s) {
        unsigned int cp=utf8_next(&s);
        if(cp<0x80) continue;
        if(is_korean_cp(cp)) ko=1;
        else if(is_japanese_cp(cp)) jp=1;
        else if(is_chinese_cp(cp)) zh=1;
    }
    if(ko) return 2;
    if(jp) return 1;
    if(zh) return 3;
    return 0;
}
static intraFont *load_font(int kind) {
    if(!g_font_ready) return NULL;
    if(kind==0) { if(!g_latin) g_latin=intraFontLoad("flash0:/font/ltn0.pgf", INTRAFONT_CACHE_ASCII|INTRAFONT_STRING_UTF8); return g_latin; }
    if(kind==1) { if(!g_japanese) g_japanese=intraFontLoad("flash0:/font/jpn0.pgf", INTRAFONT_CACHE_MED|INTRAFONT_STRING_UTF8); return g_japanese; }
    if(kind==2) { if(!g_korean) g_korean=intraFontLoad("flash0:/font/kr0.pgf", INTRAFONT_CACHE_ALL|INTRAFONT_STRING_UTF8); return g_korean; }
    if(kind==3) { if(!g_chinese) g_chinese=intraFontLoad("flash0:/font/gb3s1518.bwfon", INTRAFONT_CACHE_MED|INTRAFONT_STRING_UTF8); return g_chinese; }
    return NULL;
}
int font_init(void) {
    g_queue_count=0;
    if(!intraFontInit()) return 0;
    g_font_ready=1;
    if(!load_font(0)){intraFontShutdown();g_font_ready=0;return 0;}
    return 1;
}
void font_shutdown(void) {
    if(g_japanese) intraFontUnload(g_japanese);
    if(g_korean) intraFontUnload(g_korean);
    if(g_chinese) intraFontUnload(g_chinese);
    if(g_latin) intraFontUnload(g_latin);
    g_japanese=g_korean=g_chinese=g_latin=NULL;
    g_queue_count=0;
    if(g_font_ready) intraFontShutdown();
    g_font_ready=0;
}
void font_draw_box(int x,int y,int w,int scale,const char *s,uint32_t color,int scroll_px){
    if(!s||!*s||!g_font_ready||w<=0||g_queue_count>=FONT_QUEUE_MAX)return;
    FontCmd *c=&g_queue[g_queue_count++];
    c->x=x;c->y=y;c->w=w;c->h=0;c->scale=scale<1?1:scale;c->scroll_px=scroll_px<0?0:scroll_px;c->wrap=0;c->gap_px=0;c->color=color;
    strncpy(c->text,s,FONT_TEXT_MAX-1);c->text[FONT_TEXT_MAX-1]=0;
}
void font_draw(int x,int y,int scale,const char *s,uint32_t color){font_draw_box(x,y,SCREEN_W-x,scale,s,color,0);}
void font_draw_box_column(int x,int y,int w,int h,int scale,const char *s,uint32_t color){
    if(!s||!*s||!g_font_ready||w<=0||h<=0||g_queue_count>=FONT_QUEUE_MAX)return;
    FontCmd *c=&g_queue[g_queue_count++];
    c->x=x;c->y=y;c->w=w;c->h=h;c->scale=scale<1?1:scale;c->scroll_px=0;c->wrap=2;c->gap_px=0;c->color=color;
    strncpy(c->text,s,FONT_TEXT_MAX-1);c->text[FONT_TEXT_MAX-1]=0;
}
void font_draw_box_wrap(int x,int y,int w,int scale,const char *s,uint32_t color,int scroll_px,int gap_px){
    if(!s||!*s||!g_font_ready||w<=0||g_queue_count>=FONT_QUEUE_MAX)return;
    FontCmd *c=&g_queue[g_queue_count++];
    c->x=x;c->y=y;c->w=w;c->h=0;c->scale=scale<1?1:scale;c->scroll_px=scroll_px<0?0:scroll_px;c->wrap=1;c->gap_px=gap_px<4?4:gap_px;c->color=color;
    strncpy(c->text,s,FONT_TEXT_MAX-1);c->text[FONT_TEXT_MAX-1]=0;
}
static void font_metrics(intraFont *font, int scale, int *ascent, int *descent, int *line_height) {
    if (scale < 1) scale = 1;
    int a = 0, d = 0;
    if (font) {
        if (font->fileType == FILETYPE_PGF && font->glyph && font->n_chars) {
            for (unsigned int i = 0; i < font->n_chars; ++i) {
                Glyph *g = &font->glyph[i];
                int top = (int)g->top;
                int bottom = top - (int)g->height;
                if (top > a) a = top;
                if (-bottom > d) d = -bottom;
            }
        } else {
            int adv = (int)font->advancey;
            if (adv < 0) adv = -adv;
            adv = (adv + 3) / 4;
            if (adv > 0) a = (adv * 3) / 4;
            if (adv > 0) d = adv - a;
        }
    }
    if (a < 9) a = 9;
    if (d < 3) d = 3;
    a *= scale; d *= scale;
    int lh = a + d + scale * 2;
    if (lh < 14 * scale) lh = 14 * scale;
    if (ascent) *ascent = a;
    if (descent) *descent = d;
    if (line_height) *line_height = lh;
}
int font_line_height(int scale){ intraFont *f=load_font(0); int a,d,h; font_metrics(f,scale,&a,&d,&h); return h; }
int font_ascent(int scale){ intraFont *f=load_font(0); int a,d,h; font_metrics(f,scale,&a,&d,&h); return a; }
int font_width(int scale,const char *s){
    if(!s||!*s||!g_font_ready)return 0;
    intraFont *font=load_font(text_kind(s));
    if(!font)font=g_latin;if(!font)return 0;
    intraFontSetStyle(font,(float)scale,0xFFFFFFFF,0,0.0f,INTRAFONT_ALIGN_LEFT|INTRAFONT_STRING_UTF8);
    return (int)(intraFontMeasureText(font,s)+0.5f);
}
static void draw_cmd_at(const FontCmd *c, intraFont *font, float x){
    int a=0,d=0,lh=0; font_metrics(font,c->scale,&a,&d,&lh);
    intraFontPrint(font,x,(float)(c->y+a),c->text);
}
static void draw_cmd(const FontCmd *c){
    int kind=text_kind(c->text);intraFont *font=load_font(kind);if(!font)font=g_latin;if(!font)return;
    intraFontSetStyle(font,(float)c->scale,c->color,0,0.0f,INTRAFONT_ALIGN_LEFT|INTRAFONT_STRING_UTF8);
    int a=0,d=0,lh=0; font_metrics(font,c->scale,&a,&d,&lh);
    sceGuScissor(c->x, c->y, c->x+c->w, c->y+(c->wrap==2?c->h:lh));
    if(c->wrap==2){
        intraFontPrintColumn(font,(float)c->x,(float)(c->y+a),(float)c->w,c->text);
        return;
    }
    int total=(int)(intraFontMeasureText(font,c->text)+0.5f);
    if(c->wrap && total>c->w){
        int cycle=total+c->gap_px;
        int off=c->scroll_px%cycle;
        draw_cmd_at(c,font,(float)(c->x-off));
        draw_cmd_at(c,font,(float)(c->x+cycle-off));
    }else{
        draw_cmd_at(c,font,(float)(c->x-c->scroll_px));
    }
}
void font_flush(uint32_t *draw_fb,int stride){
    if(!g_font_ready||!draw_fb||g_queue_count<=0){g_queue_count=0;return;}
    sceKernelDcacheWritebackAll();
    sceGuStart(GU_DIRECT,g_gu_list);
    sceGuDrawBuffer(GU_PSM_8888,draw_fb,stride);
    sceGuDisable(GU_DEPTH_TEST);sceGuDisable(GU_CULL_FACE);sceGuEnable(GU_SCISSOR_TEST);
    sceGuEnable(GU_TEXTURE_2D);sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD,GU_SRC_ALPHA,GU_ONE_MINUS_SRC_ALPHA,0,0);
    sceGuTexFunc(GU_TFX_MODULATE,GU_TCC_RGBA);sceGuTexFilter(GU_LINEAR,GU_LINEAR);sceGuColor(0xFFFFFFFF);
    for(int i=0;i<g_queue_count;i++)draw_cmd(&g_queue[i]);
    sceGuScissor(0,0,SCREEN_W,SCREEN_H);
    sceGuFinish();sceGuSync(0,0);g_queue_count=0;
}
