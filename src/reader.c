#include "app.h"
#include "font.h"


#define PAGE_CACHE_SLOTS 6
#define PAGE_CACHE_LIMIT (2U*1024U*1024U)
typedef struct { int gallery,page; uint32_t *pixels; int w,h; size_t bytes; unsigned long age; } PageCacheEntry;
static PageCacheEntry g_page_cache[PAGE_CACHE_SLOTS];
static unsigned long g_page_cache_clock;
static size_t g_page_cache_bytes;
/* Detach the page being shown without freeing it; the reader still owns it. */
static void page_cache_detach(int gallery,int page){int i;for(i=0;i<PAGE_CACHE_SLOTS;i++)if(g_page_cache[i].pixels&&g_page_cache[i].gallery==gallery&&g_page_cache[i].page==page){if(g_page_cache_bytes>=g_page_cache[i].bytes)g_page_cache_bytes-=g_page_cache[i].bytes;else g_page_cache_bytes=0;memset(&g_page_cache[i],0,sizeof(g_page_cache[i]));return;}}
/* Evict exactly one least-recently-used cached page. Returns 1 if memory was
 * actually released, allowing all reclaim loops to terminate safely. */
static int page_cache_evict_one(void){int i,best=-1;size_t bytes;for(i=0;i<PAGE_CACHE_SLOTS;i++)if(g_page_cache[i].pixels&&(best<0||g_page_cache[i].age<g_page_cache[best].age))best=i;if(best<0){g_page_cache_bytes=0;return 0;}bytes=g_page_cache[best].bytes;image_free(g_page_cache[best].pixels);if(g_page_cache_bytes>=bytes)g_page_cache_bytes-=bytes;else g_page_cache_bytes=0;memset(&g_page_cache[best],0,sizeof(g_page_cache[best]));return 1;}
static void page_cache_clear(void){while(page_cache_evict_one()){} }
static size_t page_cache_bytes_used(void){return g_page_cache_bytes;}
static int page_cache_get(int gallery,int page,uint32_t **pix,int*w,int*h){int i;for(i=0;i<PAGE_CACHE_SLOTS;i++)if(g_page_cache[i].pixels&&g_page_cache[i].gallery==gallery&&g_page_cache[i].page==page){g_page_cache[i].age=++g_page_cache_clock;*pix=g_page_cache[i].pixels;*w=g_page_cache[i].w;*h=g_page_cache[i].h;return 1;}return 0;}
static void page_cache_put(int gallery,int page,uint32_t *pix,int w,int h){
    size_t bytes;
    int i,slot=-1;
    if(!pix||w<=0||h<=0)return;
    bytes=(size_t)w*(size_t)h*4U;
    if(bytes>PAGE_CACHE_LIMIT)return;

    /* The reader can offer the same active preview more than once (for
     * example, after restoring it when a full-size decode fails). A cached
     * pointer must have exactly one owning entry, otherwise LRU eviction can
     * free the same allocation twice. */
    for(i=0;i<PAGE_CACHE_SLOTS;i++){
        if(g_page_cache[i].pixels==pix){
            size_t old_bytes=g_page_cache[i].bytes;
            if(bytes>=old_bytes)g_page_cache_bytes+=bytes-old_bytes;
            else if(g_page_cache_bytes>=old_bytes-bytes)g_page_cache_bytes-=old_bytes-bytes;
            else g_page_cache_bytes=0;
            g_page_cache[i].gallery=gallery;
            g_page_cache[i].page=page;
            g_page_cache[i].w=w;
            g_page_cache[i].h=h;
            g_page_cache[i].bytes=bytes;
            g_page_cache[i].age=++g_page_cache_clock;
            return;
        }
    }

    while(g_page_cache_bytes+bytes>PAGE_CACHE_LIMIT)
        if(!page_cache_evict_one())break;
    for(i=0;i<PAGE_CACHE_SLOTS;i++)if(!g_page_cache[i].pixels){slot=i;break;}
    if(slot<0){
        if(!page_cache_evict_one())return;
        for(i=0;i<PAGE_CACHE_SLOTS;i++)if(!g_page_cache[i].pixels){slot=i;break;}
    }
    if(slot>=0){
        g_page_cache[slot].gallery=gallery;
        g_page_cache[slot].page=page;
        g_page_cache[slot].pixels=pix;
        g_page_cache[slot].w=w;
        g_page_cache[slot].h=h;
        g_page_cache[slot].bytes=bytes;
        g_page_cache[slot].age=++g_page_cache_clock;
        g_page_cache_bytes+=bytes;
    }
}
static int text_error_is_oom(const char*e){return e&&(strstr(e,"allocation failed")||strstr(e,"Not enough memory")||strstr(e,"out of memory")||strstr(e,"memory allocation"));}
static int image_error_is_oom(void){return text_error_is_oom(image_last_error());}

static void reader_outline_rect(int x,int y,int w,int h,uint32_t color){
    if(w<=0||h<=0)return;
    ui_fill_rect(x,y,w,1,color);ui_fill_rect(x,y+h-1,w,1,color);
    ui_fill_rect(x,y,1,h,color);ui_fill_rect(x+w-1,y,1,h,color);
}

/* Zoom is expressed against the decoded source pixels: 100% is exactly
 * one source pixel per screen pixel (1:1), independent of viewport size. */
#define READER_MAX_ZOOM_PERCENT 27200

static int reader_fit_zoom_percent(int iw,int ih,int view_w,int view_h){
    long zx,zy,z;
    if(iw<=0||ih<=0||view_w<=0||view_h<=0)return 100;
    zx=(long)view_w*100L/iw;
    zy=(long)view_h*100L/ih;
    z=zx<zy?zx:zy;
    /* Fit is allowed to enlarge small source images as well as reduce large
     * ones. The percentage is always relative to the decoded source pixels;
     * 100% remains native 1:1. */
    if(z<1)z=1;
    if(z>READER_MAX_ZOOM_PERCENT)z=READER_MAX_ZOOM_PERCENT;
    return (int)z;
}

static void reader_toggle_tate_mode(int *tate_mode,int iw,int ih,
                                    int *zoom_pct,int *panx,int *pany,
                                    int *pan_active,int fit_to_screen){
    int view_w,view_h;
    *tate_mode=!*tate_mode;
    settings_set_tate_mode(*tate_mode);
    ui_bitmap_scale_cache_invalidate();
    if(!fit_to_screen)return;
    view_w=*tate_mode?SCREEN_H:SCREEN_W;
    view_h=*tate_mode?SCREEN_W:SCREEN_H;
    *zoom_pct=reader_fit_zoom_percent(iw,ih,view_w,view_h);
    *panx=*pany=0;
    *pan_active=0;
}

static void reader_scaled_dimensions(int iw,int ih,int view_w,int view_h,
                                     int zoom_pct,int *out_w,int *out_h){
    (void)view_w;
    (void)view_h;
    if(iw<=0||ih<=0){*out_w=1;*out_h=1;return;}
    if(zoom_pct<1)zoom_pct=1;
    *out_w=(int)((long)iw*zoom_pct/100);
    *out_h=(int)((long)ih*zoom_pct/100);
    if(*out_w<1)*out_w=1;
    if(*out_h<1)*out_h=1;
}

static int g_reader_panx, g_reader_pany;

static void draw_reader(const uint32_t *pix,int iw,int ih,int page,int total,int zoom_pct,
                        int full,int fast_pan,int tate_mode,int menu_open,int menu_sel){
    int view_w=tate_mode?SCREEN_H:SCREEN_W;
    int view_h=tate_mode?SCREEN_W:SCREEN_H;
    int dw=iw,dh=ih;
    ui_clear(0xFF000000);
    reader_scaled_dimensions(iw,ih,view_w,view_h,zoom_pct,&dw,&dh);
    if(dw<1)dw=1;
    if(dh<1)dh=1;
    {
        int crop_w=(dw>view_w)?(int)((long)iw*view_w/dw):iw;
        int crop_h=(dh>view_h)?(int)((long)ih*view_h/dh):ih;
        int cx=(iw-crop_w)/2,cy=(ih-crop_h)/2;
        int panx=0,pany=0;
        /* The active viewport is centered; pan offsets are applied by the
         * reader after drawing through the separate global viewport state. */
        (void)panx;(void)pany;
        int crop_x=(dw>view_w)?cx+g_reader_panx:0;
        int crop_y=(dh>view_h)?cy+g_reader_pany:0;
        int dx=(dw<view_w)?(view_w-dw)/2:0,dy=(dh<view_h)?(view_h-dh)/2:0;
        if(crop_x<0)crop_x=0;
        if(crop_y<0)crop_y=0;
        if(crop_x+crop_w>iw)crop_x=iw-crop_w;
        if(crop_y+crop_h>ih)crop_y=ih-crop_h;
        if(tate_mode){
            ui_draw_bitmap_crop_tate(pix,iw,ih,crop_x,crop_y,crop_w,crop_h,dx,dy,
                                     dw>view_w?view_w:dw,dh>view_h?view_h:dh,fast_pan);
        }else if(fast_pan){
            ui_draw_bitmap_crop_fast(pix,iw,ih,crop_x,crop_y,crop_w,crop_h,dx,dy,
                                     dw>view_w?view_w:dw,dh>view_h?view_h:dh);
        }else{
            ui_draw_bitmap_crop(pix,iw,ih,crop_x,crop_y,crop_w,crop_h,dx,dy,
                                dw>view_w?view_w:dw,dh>view_h?view_h:dh);
        }
    }
    /* Reader labels use a translucent backing so they remain legible over
     * manga artwork without introducing an opaque toolbar. */
    {
        char b[96];
        snprintf(b,sizeof(b),"%d/%d %s",page+1,total,full?"FULL":"THUMB");
        int textw=font_width(1,b),x=6;
        if(textw>180)textw=180;
        ui_fill_rect_alpha(2,1,textw+10,17,0x98000000);
        font_draw_box(x,4,textw,1,b,UI_COLOR_ALT,0);
        snprintf(b,sizeof(b),"%d%%",zoom_pct);
        textw=font_width(1,b);
        ui_fill_rect_alpha(2,20,textw+10,16,0x98000000);
        font_draw_box(6,22,textw,1,b,UI_COLOR_FG,0);
    }
    if(menu_open){
        int x=42,y=25,w=396,h=190;
        int speed=settings_reader_scroll_speed();
        char b[80];
        ui_fill_rect_alpha(x,y,w,h,0xB8000000);
        ui_fill_rect(x,y,w,1,UI_COLOR_LINE);ui_fill_rect(x,y+h-1,w,1,UI_COLOR_LINE);
        ui_fill_rect(x,y,1,h,UI_COLOR_LINE);ui_fill_rect(x+w-1,y,1,h,UI_COLOR_LINE);
        font_draw(56,34,1,"VIEWER OPTIONS",UI_COLOR_ALT);
        if(menu_sel==0)ui_fill_rect_alpha(50,50,380,20,0xC0506070);
        snprintf(b,sizeof(b),"Tate mode: %s",tate_mode?"ON":"OFF");
        font_draw(60,54,1,b,menu_sel==0?UI_COLOR_ACCENT:UI_COLOR_FG);
        if(menu_sel==1)ui_fill_rect_alpha(50,73,380,33,0xC0506070);
        font_draw(60,78,1,"Scroll speed",menu_sel==1?UI_COLOR_ACCENT:UI_COLOR_FG);
        ui_fill_rect(194,82,150,7,UI_COLOR_LINE);
        ui_fill_rect(194,82,(speed-1)*150/9,7,UI_COLOR_ACCENT);
        reader_outline_rect(194,82,150,7,UI_COLOR_ALT);
        snprintf(b,sizeof(b),"%d/10",speed);font_draw(354,78,1,b,UI_COLOR_FG);
        ui_fill_rect(56,108,368,1,UI_COLOR_LINE);
        font_draw(60,115,1,"CONTROLS",UI_COLOR_ALT);
        font_draw(60,130,1,"D-pad / analog: Pan image",UI_COLOR_FG);
        font_draw(60,144,1,tate_mode?"SQUARE + LEFT/RIGHT: Zoom":"SQUARE + UP/DOWN: Zoom",UI_COLOR_FG);
        font_draw(60,158,1,"CROSS: Load full-size (close menu first)",UI_COLOR_FG);
        font_draw(60,172,1,"TRIANGLE / SELECT: Close menu",UI_COLOR_FG);
    }
    ui_present();
}

static int load_decoded_page_thumb(const GalleryInfo *info,int page,uint32_t **pix,int *w,int *h){
    char d[256];
    if(page_cache_get(info->media_id,page,pix,w,h)){nh_log_page_step(info,page,"thumbnail-cache-hit","reused decoded page from gallery LRU cache");return 1;}
    nh_log_page_step(info,page,"thumbnail-open-start","begin page thumbnail open");
    snprintf(d,sizeof(d),"extension=%s",info->page_exts[page]);
    nh_log_page_step(info,page,"thumbnail-metadata","using API-derived extension");
    nh_log_page_step(info,page,"thumbnail-request","requesting t.nhentai page thumbnail");
    unsigned char *data=NULL;size_t len=0;
    if(!nh_download_page_thumb_memory(info,page,&data,&len)){
        while(g_page_cache_bytes && text_error_is_oom(nh_last_error())){
            nh_log_page_step(info,page,"thumbnail-download-cache-evict","download ran out of RAM; evicting least-recently-used cached page");
            page_cache_evict_one();
            if(nh_download_page_thumb_memory(info,page,&data,&len))break;
        }
        if(!data){nh_log_page_step(info,page,"thumbnail-open-failure","HTTP/download stage failed");return 0;}
    }
    snprintf(d,sizeof(d),"bytes=%lu signature=%s",(unsigned long)len,image_detect_type(data,len));
    nh_log_page_step(info,page,"thumbnail-buffer","downloaded bytes inspected");
    nh_log_page_step(info,page,"thumbnail-decode-start","calling image_load_memory");ui_loading_note("Decoding preview image");
    int ok=image_load_memory(data,len,pix,w,h,480,272);
    while(!ok && image_error_is_oom() && g_page_cache_bytes){
        nh_log_page_step(info,page,"thumbnail-decode-cache-evict","decode ran out of RAM; evicting least-recently-used cached page");
        page_cache_evict_one();
        ok=image_load_memory(data,len,pix,w,h,480,272);
    }
    if(ok){snprintf(d,sizeof(d),"decoder=success width=%d height=%d",*w,*h);nh_log_page_step(info,page,"thumbnail-decode-success",d);}
    else {snprintf(d,sizeof(d),"decoder=failure reason=%s",image_last_error());nh_log_page_step(info,page,"thumbnail-decode-failure",d);nh_log_page_error(info,page,"thumbnail-decode",image_last_error());}
    free(data);if(ok)page_cache_put(info->media_id,page,*pix,*w,*h);nh_log_page_step(info,page,ok?"thumbnail-open-success":"thumbnail-open-failure",ok?"thumbnail ready for display":"thumbnail could not be decoded");return ok;
}
static int page_cache_reclaim_for_oom(const GalleryInfo *info,int page,
                                      const char *stage,uint32_t **active_thumb){
    char detail[160];
    {
        size_t before=page_cache_bytes_used();
        if(page_cache_evict_one()){
            snprintf(detail,sizeof(detail),"evicted oldest cached page; cache %lu -> %lu bytes",
                     (unsigned long)before,(unsigned long)page_cache_bytes_used());
            nh_log_page_step(info,page,stage,detail);
            ui_loading_note("Freeing older cached pages to make room");
            return 1;
        }
    }
    /* The currently displayed preview is intentionally detached from the LRU
     * so it cannot be evicted underneath the renderer. Once every older cache
     * entry is gone, release this last image too and retry the pending request. */
    if(active_thumb && *active_thumb){
        image_free(*active_thumb);
        *active_thumb=NULL;
        nh_log_page_step(info,page,stage,
                         "all older cache entries evicted; released active preview buffer for memory recovery");
        ui_loading_note("Freeing current preview to make room");
        return 1;
    }
    return 0;
}

static int load_decoded_page_full(const GalleryInfo *info,int page,uint32_t **pix,
                                  int *w,int *h,uint32_t **active_thumb){
    char d[256];
    nh_log_page_step(info,page,"full-open-start","begin page full-size image open");
    snprintf(d,sizeof(d),"extension=%s",info->page_exts[page]);
    nh_log_page_step(info,page,"full-metadata","using API-derived extension");
    nh_log_page_step(info,page,"full-request","requesting i.nhentai full-size image");
    unsigned char *data=NULL;size_t len=0;

    if(!nh_download_page_memory(info,page,&data,&len)){
        while(text_error_is_oom(nh_last_error()) &&
              page_cache_reclaim_for_oom(info,page,"full-download-oom-reclaim",active_thumb)){
            if(nh_download_page_memory(info,page,&data,&len))break;
        }
        if(!data){
            nh_log_page_step(info,page,"full-open-failure","HTTP/download stage failed after reclaiming available page memory");
            return 0;
        }
    }
    snprintf(d,sizeof(d),"bytes=%lu signature=%s",(unsigned long)len,image_detect_type(data,len));
    nh_log_page_step(info,page,"full-buffer",d);
    nh_log_page_step(info,page,"full-decode-start","calling image_load_memory");
    ui_loading_note("Decoding full image - can take a few seconds");

    /* Out-of-memory ladder. The compressed bytes stay resident throughout; nothing is redownloaded.
     *  1. evict cached pages (then the active preview) and retry at full size;
     *  2. only when nothing is left to evict, retry the same decoder with a smaller output,
     *     stepping the linear size down by ~0.7 each time to 1/8. */
    static const int scale_permille[]={1000,700,500,350,250,180,125};
    int scale_idx=0;
    int ok=image_load_memory_scaled(data,len,pix,w,h,1000);
    while(!ok && image_error_is_oom() &&
          page_cache_reclaim_for_oom(info,page,"full-decode-oom-reclaim",active_thumb)){
        ok=image_load_memory_scaled(data,len,pix,w,h,1000);
    }
    while(!ok && image_error_is_oom() &&
          scale_idx+1<(int)(sizeof(scale_permille)/sizeof(scale_permille[0]))){
        scale_idx++;
        snprintf(d,sizeof(d),"nothing left to evict; retrying at %d.%d%% linear size (%s)",
                 scale_permille[scale_idx]/10,scale_permille[scale_idx]%10,image_last_error());
        nh_log_page_step(info,page,"full-decode-oom-downscale",d);
        ui_loading_note("Low memory - loading at reduced size");
        ok=image_load_memory_scaled(data,len,pix,w,h,scale_permille[scale_idx]);
    }
    if(ok){
        if(scale_idx>0)
            snprintf(d,sizeof(d),"decoder=success width=%d height=%d (reduced to %d.%d%% linear because of low memory)",
                     *w,*h,scale_permille[scale_idx]/10,scale_permille[scale_idx]%10);
        else
            snprintf(d,sizeof(d),"decoder=success width=%d height=%d",*w,*h);
        nh_log_page_step(info,page,"full-decode-success",d);
    }else{
        snprintf(d,sizeof(d),"decoder=failure reason=%s; remaining cache=%lu bytes",
                 image_last_error(),(unsigned long)page_cache_bytes_used());
        nh_log_page_step(info,page,"full-decode-failure",d);
        nh_log_page_error(info,page,"full-decode",image_last_error());
    }
    free(data);
    nh_log_page_step(info,page,ok?"full-open-success":"full-open-failure",
                     ok?"full image decoded":"full image could not be decoded after evicting cache and active preview as needed");
    return ok;
}

static void draw_gallery_detail(int id,const GalleryInfo *info,const uint32_t *cover,int cw,int ch){
    ui_clear(UI_COLOR_BG);
    font_draw(10,8,1,"GALLERY / DETAILS",UI_COLOR_ALT);
    ui_fill_rect(8,22,464,1,UI_COLOR_LINE);
    if(cover){int w=112,h=168;if((long)cw*h>(long)ch*w)h=(int)((long)ch*w/cw);else w=(int)((long)cw*h/ch);ui_draw_bitmap(cover,cw,ch,12+(112-w)/2,30+(168-h)/2,w,h);}
    else reader_outline_rect(12,30,112,168,UI_COLOR_LINE);
    int tx=140,tw=326;ui_draw_marquee(tx,34,tw,1,info->title,UI_COLOR_FG);
    ui_fill_rect(tx,49,tw,1,UI_COLOR_LINE);
    char b[64];snprintf(b,sizeof(b),"PAGES %d",info->num_pages);font_draw(140,64,1,b,UI_COLOR_FG);snprintf(b,sizeof(b),"GALLERY %d",info->media_id);font_draw(140,82,1,b,UI_COLOR_SUB);
    int fav=fav_has(id);
    if(fav)font_draw(140,102,1,"* FAVORITE",UI_COLOR_ALT);
    font_draw(10,252,1,SYM_CROSS " OPEN",UI_COLOR_FG);
    font_draw(122,252,1,fav?SYM_SQUARE " UNFAVORITE":SYM_SQUARE " FAVORITE",UI_COLOR_FG);
    font_draw(370,252,1,SYM_TRIANGLE " BACK",UI_COLOR_SUB);
    ui_present();
}

static int reader_retry_choice(const char *what,int gallery,int page){
    char msg[320];
    if(page>=0)snprintf(msg,sizeof(msg),"%s\nGallery %d, page %d\n\n%s\n\nDetails: nhpsp.log",what,gallery,page+1,nh_last_error());
    else snprintf(msg,sizeof(msg),"%s\nGallery %d\n\n%s\n\nDetails: nhpsp.log",what,gallery,nh_last_error());
    return net_request_failure_choice(msg);
}

static int gallery_detail_run(const Gallery *gallery,GalleryInfo *out_info){
    GalleryInfo info;
    int id=gallery?gallery->id:0;
    if(!gallery || id<=0)return 0;
    for(;;){
        ui_message("NHPSP","Loading gallery...");
        if(nh_fetch_gallery(id,&info))break;
        int choice=reader_retry_choice("Could not load gallery metadata.",id,-1);
        if(choice==0)return 0;
    }
    unsigned char *cover_data=NULL;size_t cover_len=0;
    uint32_t *owned_cover=NULL;
    const uint32_t *cover=NULL;
    int cw=0,ch=0;
    /* The list and detail screens show the same gallery-cover artwork. Keep
     * using the Gallery-owned decoded bitmap while reader_run is active
     * instead of downloading and decoding cover.<ext> a second time. The
     * caller keeps the Gallery alive until reader_run returns. */
    if(settings_load_thumbnails()){
        if(gallery->thumb_pixels && gallery->thumb_w>0 && gallery->thumb_h>0){
            cover=gallery->thumb_pixels;
            cw=gallery->thumb_w;
            ch=gallery->thumb_h;
            nh_diag("COVER gallery=%d reused decoded list thumbnail %dx%d; skipped cover download/decode",
                    id,cw,ch);
        }else{
            /* A detail cover remains available for entries without a loaded
             * list bitmap (for example, thumbnails disabled or unavailable). */
            for(;;){
                ui_message("NHPSP","Loading cover...");
                if(nh_download_cover_memory(&info,&cover_data,&cover_len)){
                    if(image_load_memory(cover_data,cover_len,&owned_cover,&cw,&ch,260,230))
                        cover=owned_cover;
                    free(cover_data);cover_data=NULL;break;
                }
                int choice=reader_retry_choice("Gallery cover could not be downloaded.",id,-1);
                if(choice==0)break; /* continue to the detail page without its cover */
            }
        }
    }
    ui_wait_buttons_released();
    for(;;){
        draw_gallery_detail(id,&info,cover,cw,ch);uint32_t pressed=0,held=0;int ax=0,ay=0;ui_read_input(&pressed,&held,&ax,&ay);(void)held;(void)ax;(void)ay;
        if(pressed&PSP_CTRL_TRIANGLE){image_free(owned_cover);return 0;}
        if(pressed&PSP_CTRL_CROSS){image_free(owned_cover);if(out_info)*out_info=info;return 1;}
        if(pressed&PSP_CTRL_SQUARE)fav_toggle_confirm(id);
    }
}

int reader_run(const Gallery *g){
    if(!g)return 0;
    GalleryInfo info;
    if(!gallery_detail_run(g,&info))return 0;
    int page=0,zoom_pct=100,panx=0,pany=0,full=0,pan_active=0,menu_open=0,menu_sel=0;
    int fit_to_screen=1;
    int menu_slider_repeat=0;
    int tate_mode=settings_tate_mode();ui_wait_buttons_released();
    for(;;){
        uint32_t *pix=NULL;int iw=0,ih=0;
        for(;;){
            ui_message(info.title[0]?info.title:"Gallery","Loading page preview...");
            if(load_decoded_page_thumb(&info,page,&pix,&iw,&ih)){
                int vw=tate_mode?SCREEN_H:SCREEN_W;
                int vh=tate_mode?SCREEN_W:SCREEN_H;
                zoom_pct=reader_fit_zoom_percent(iw,ih,vw,vh);
                fit_to_screen=1;
                panx=pany=0;pan_active=0;
                break;
            }
            char what[112];snprintf(what,sizeof(what),"Page %d/%d preview could not be loaded.",page+1,info.num_pages);
            int choice=reader_retry_choice(what,g->id,page);
            if(choice==0){page_cache_clear();return 0;}
        }
        for(;;){
            g_reader_panx=panx;g_reader_pany=pany;
            draw_reader(pix,iw,ih,page,info.num_pages,zoom_pct,full,pan_active,tate_mode,menu_open,menu_sel);
            uint32_t pressed=0,held=0;int ax=0,ay=0;ui_read_input(&pressed,&held,&ax,&ay);
            if((pressed&PSP_CTRL_TRIANGLE) && !menu_open){if(full)image_free(pix);page_cache_clear();return 0;}
            if(pressed&PSP_CTRL_SELECT){menu_open=!menu_open;ui_wait_buttons_released();continue;}
            if(menu_open){
                if(menu_slider_repeat>0) --menu_slider_repeat;
                if(pressed&PSP_CTRL_TRIANGLE){menu_open=0;ui_wait_buttons_released();continue;}
                if(pressed&PSP_CTRL_UP){if(menu_sel>0)menu_sel--;}
                else if(pressed&PSP_CTRL_DOWN){if(menu_sel<1)menu_sel++;}
                else if(pressed&PSP_CTRL_LEFT){
                    if(menu_sel==1)settings_set_reader_scroll_speed(settings_reader_scroll_speed()-1);
                    else reader_toggle_tate_mode(&tate_mode,iw,ih,&zoom_pct,&panx,&pany,&pan_active,fit_to_screen);
                }
                else if(pressed&PSP_CTRL_RIGHT){
                    if(menu_sel==1)settings_set_reader_scroll_speed(settings_reader_scroll_speed()+1);
                    else reader_toggle_tate_mode(&tate_mode,iw,ih,&zoom_pct,&panx,&pany,&pan_active,fit_to_screen);
                }
                else if(pressed&PSP_CTRL_CROSS){
                    if(menu_sel==0)reader_toggle_tate_mode(&tate_mode,iw,ih,&zoom_pct,&panx,&pany,&pan_active,fit_to_screen);
                    else settings_set_reader_scroll_speed(settings_reader_scroll_speed()+1);
                }
                else if(menu_sel==1 && (ax>48 || ax<-48) && menu_slider_repeat==0){
                    settings_set_reader_scroll_speed(settings_reader_scroll_speed()+(ax>0?1:-1));
                    menu_slider_repeat=6;
                }
                else if(ax<24 && ax>-24){menu_slider_repeat=0;}
                continue;
            }
            if(pressed&PSP_CTRL_CROSS){
                if(!full){
                    nh_log_page_step(&info,page,"full-ui-request","Cross pressed; beginning full-size load");
                    page_cache_detach(info.media_id,page); /* keep displayed thumbnail alive while freeing its cache slot */
                    uint32_t *fullpix=NULL;int fw=0,fh=0;int full_loaded=0;
                    for(;;){
                        ui_message(info.title[0]?info.title:"Gallery","Loading full image...");
                        if(load_decoded_page_full(&info,page,&fullpix,&fw,&fh,&pix)){full_loaded=1;break;}
                        char what[112];snprintf(what,sizeof(what),"Full-size image %d/%d could not be loaded.",page+1,info.num_pages);
                        int choice=reader_retry_choice(what,g->id,page);
                        if(choice==0)break;
                    }
                    if(full_loaded){
                        if(fw>iw || fh>ih){
                            /* Keep the preview in the LRU cache when it survived
                             * the full-size allocation. If OOM recovery had to
                             * release it, pix is NULL and there is nothing to keep. */
                            if(pix)page_cache_put(info.media_id,page,pix,iw,ih);
                            pix=fullpix; iw=fw; ih=fh; full=1;
                            /* Recalculate the fit percentage using the full-resolution
                             * dimensions. The displayed percentage remains source-relative:
                             * 100% always means native 1:1 pixels. */
                            {int vw=tate_mode?SCREEN_H:SCREEN_W;
                             int vh=tate_mode?SCREEN_W:SCREEN_H;
                             zoom_pct=reader_fit_zoom_percent(fw,fh,vw,vh);}
                            fit_to_screen=1;
                            panx=pany=0;pan_active=0;
                            {char d[192];snprintf(d,sizeof(d),"full image installed width=%d height=%d; zoom reset to %d%% fit (100%% = 1:1)",fw,fh,zoom_pct);nh_log_page_step(&info,page,"full-ui-success",d);}
                        } else {
                            /* A successful full endpoint must still be larger than the thumbnail.
                               Do not silently replace the viewer with the same thumbnail. */
                            image_free(fullpix);
                            if(!pix && !load_decoded_page_thumb(&info,page,&pix,&iw,&ih)){
                                ui_message("Full image","Full-size endpoint was not larger, and the preview could not be restored.");
                                ui_wait_exit();page_cache_clear();return 0;
                            }
                            page_cache_put(info.media_id,page,pix,iw,ih);
                            nh_log_page_step(&info,page,"full-ui-reject","decoded full image was not larger than thumbnail");
                            ui_message("Full image", "Full-size image was decoded but was not larger than the thumbnail.\n\nSee nhpsp.log for the full trace.");
                            ui_wait_buttons_released();
                        }
                    } else {
                        if(!pix && !load_decoded_page_thumb(&info,page,&pix,&iw,&ih)){
                            ui_message("Image memory error","Full-size decode exhausted available memory, and the preview could not be restored.\n\nClose other apps or return to the gallery list.");
                            ui_wait_exit();page_cache_clear();return 0;
                        }
                        page_cache_put(info.media_id,page,pix,iw,ih);
                        nh_log_page_step(&info,page,"full-ui-failure","full-size open pipeline failed after cache reclaim; preview restored when possible");
                        ui_message("Full image", "Full-size image could not be displayed.\n\nThe oldest cached pages and active preview were released to retry. See nhpsp.log for the complete trace.");
                        ui_wait_buttons_released();
                    }
                }
            }
            /* Rotate the zoom axis with Tate mode. The normal viewer uses
             * vertical input; Tate mode maps that logical axis to physical
             * right/left (and analog X). Zoom never clears the current pan. */
            int zoom_dir=0;
            if(held&PSP_CTRL_SQUARE){
                if(tate_mode){
                    if(held&PSP_CTRL_RIGHT)zoom_dir=1;
                    else if(held&PSP_CTRL_LEFT)zoom_dir=-1;
                    else if(ax>24)zoom_dir=1;
                    else if(ax<-24)zoom_dir=-1;
                }else{
                    if(held&PSP_CTRL_UP)zoom_dir=1;
                    else if(held&PSP_CTRL_DOWN)zoom_dir=-1;
                    else if(ay<-24)zoom_dir=1;
                    else if(ay>24)zoom_dir=-1;
                }
            }
            int zoom_active=(zoom_dir!=0);
            if(zoom_active){
                int zoom_speed=settings_reader_scroll_speed();
                int step=3+zoom_speed/3; /* 3-6 percentage points per 16ms */
                zoom_pct+=zoom_dir*step;
                if(zoom_pct<1)zoom_pct=1;
                if(zoom_pct>READER_MAX_ZOOM_PERCENT)zoom_pct=READER_MAX_ZOOM_PERCENT;
                fit_to_screen=0;
            }
            if(zoom_pct>0){
                int view_w=tate_mode?SCREEN_H:SCREEN_W,view_h=tate_mode?SCREEN_W:SCREEN_H;
                int dw=iw,dh=ih,vx=0,vy=0;
                reader_scaled_dimensions(iw,ih,view_w,view_h,zoom_pct,&dw,&dh);
                int scale=settings_reader_scroll_speed();
                int key_speed_x=dw>view_w?((dw/90)>8?(dw/90):8)*scale/5:0;
                int key_speed_y=dh>view_h?((dh/90)>8?(dh/90):8)*scale/5:0;
                if(key_speed_x<1)key_speed_x=1;
                if(key_speed_y<1)key_speed_y=1;
                int pan_left=tate_mode?PSP_CTRL_UP:PSP_CTRL_LEFT;
                int pan_right=tate_mode?PSP_CTRL_DOWN:PSP_CTRL_RIGHT;
                int pan_up=tate_mode?PSP_CTRL_RIGHT:PSP_CTRL_UP;
                int pan_down=tate_mode?PSP_CTRL_LEFT:PSP_CTRL_DOWN;
                if(!(held&PSP_CTRL_SQUARE)){
                    if(held&pan_left)vx-=key_speed_x;
                    if(held&pan_right)vx+=key_speed_x;
                    if(held&pan_up)vy-=key_speed_y;
                    if(held&pan_down)vy+=key_speed_y;
                }
                if(!(held&PSP_CTRL_SQUARE)){
                    int pan_ax=tate_mode?ay:ax,pan_ay=tate_mode?-ax:ay;
                    int axabs=pan_ax<0?-pan_ax:pan_ax,ayabs=pan_ay<0?-pan_ay:pan_ay;
                    if(axabs>10&&dw>view_w){int n=axabs-10,q=(n*n)/((118*118)/100),speed=key_speed_x+(dw/70)*q/100;if(speed<key_speed_x)speed=key_speed_x;if(speed>80)speed=80;vx+=pan_ax>0?speed:-speed;}
                    if(ayabs>10&&dh>view_h){int n=ayabs-10,q=(n*n)/((118*118)/100),speed=key_speed_y+(dh/70)*q/100;if(speed<key_speed_y)speed=key_speed_y;if(speed>80)speed=80;vy+=pan_ay>0?speed:-speed;}
                }
                panx+=vx;pany+=vy;int cw=dw>view_w?(int)((long)iw*view_w/dw):iw,ch=dh>view_h?(int)((long)ih*view_h/dh):ih,maxx=(iw-cw)/2,maxy=(ih-ch)/2;if(panx>maxx)panx=maxx;if(panx<-maxx)panx=-maxx;if(pany>maxy)pany=maxy;if(pany<-maxy)pany=-maxy;
                /* Nearest-sample rendering while the zoom control is held keeps
                 * the continuous zoom responsive. The next settled frame uses
                 * the normal filtered renderer. */
                pan_active=zoom_active||(vx!=0||vy!=0);
            }else pan_active=0;
            if((pressed&PSP_CTRL_LTRIGGER) && page>0 && !(held&PSP_CTRL_RTRIGGER)){if(full)image_free(pix);page--;zoom_pct=100;fit_to_screen=1;panx=pany=0;full=0;pan_active=0;break;}
            if((pressed&PSP_CTRL_RTRIGGER) && page+1<info.num_pages && !(held&(PSP_CTRL_UP|PSP_CTRL_DOWN))){if(full)image_free(pix);page++;zoom_pct=100;fit_to_screen=1;panx=pany=0;full=0;pan_active=0;break;}
            sceKernelDelayThread(16000);
        }
    }
}
