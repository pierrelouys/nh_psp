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


static void draw_reader(const uint32_t *pix,int iw,int ih,int page,int total,int zoom,int panx,int pany,int full,int diagnostics,int fast_pan,int tate_mode){
    int view_w=tate_mode?SCREEN_H:SCREEN_W;
    int view_h=tate_mode?SCREEN_W:SCREEN_H;
    int dw=iw,dh=ih;
    ui_clear(0xFF000000);
    if(zoom==0){
        if((long)dw*view_h>(long)dh*view_w){dw=view_w;dh=(int)((long)ih*dw/iw);}
        else if(dh>view_h){dh=view_h;dw=(int)((long)iw*dh/ih);}
    }else{static const int pct[]={50,65,80,100};int p=pct[zoom-1];dw=(int)((long)iw*p/100);dh=(int)((long)ih*p/100);}
    if(dw<1)dw=1;
    if(dh<1)dh=1;
    {
        int crop_w=(dw>view_w)?(int)((long)iw*view_w/dw):iw;
        int crop_h=(dh>view_h)?(int)((long)ih*view_h/dh):ih;
        int cx=(iw-crop_w)/2,cy=(ih-crop_h)/2;
        int crop_x=(dw>view_w)?cx+panx:0,crop_y=(dh>view_h)?cy+pany:0;
        int dx=(dw<view_w)?(view_w-dw)/2:0,dy=(dh<view_h)?(view_h-dh)/2:0;
        if(crop_x<0)crop_x=0;if(crop_y<0)crop_y=0;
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
    /* The status chrome stays in landscape mode; Tate mode reserves the
     * rotated viewport for the manga page itself. Button behavior is unchanged. */
    if(!tate_mode){
        char b[96];
        int pill_x=6;
        snprintf(b,sizeof(b),"%d/%d %s",page+1,total,full?"FULL":"THUMB");
        font_draw_box(pill_x,4,font_width(1,b),1,b,UI_COLOR_ALT,0);
        pill_x+=font_width(1,b)+8;
        if(zoom>0){
            snprintf(b,sizeof(b),"%d%%",(int[]){50,65,80,100}[zoom-1]);
            font_draw_box(pill_x,4,font_width(1,b),1,b,UI_COLOR_FG,0);
        }
        if(diagnostics){
            char d[112];
            uint32_t free_bytes = 0;
            int text_w,panel_w,panel_x=6,panel_y=SCREEN_H-14;
            if (ui_free_memory_get(&free_bytes))
                snprintf(d,sizeof(d),"FREE %.2f MiB   DL %.1f KB/s",
                         (double)free_bytes/(1024.0*1024.0),http_current_download_kbps());
            else
                snprintf(d,sizeof(d),"FREE --   DL %.1f KB/s",http_current_download_kbps());
            text_w=font_width(1,d);
            if(text_w>SCREEN_W-28)text_w=SCREEN_W-28;
            panel_w=text_w+16;
            ui_fill_rect_alpha(0,panel_y-3,SCREEN_W,18,0xA8000000);
            font_draw_box(panel_x,panel_y,panel_w,1,d,UI_COLOR_ALT,0);
        }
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

    int ok=image_load_memory(data,len,pix,w,h,0,0);
    while(!ok && image_error_is_oom() &&
          page_cache_reclaim_for_oom(info,page,"full-decode-oom-reclaim",active_thumb)){
        /* Keep compressed bytes resident; do not redownload for each retry. */
        ok=image_load_memory(data,len,pix,w,h,0,0);
    }
    if(ok){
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

static int gallery_detail_run(int id,GalleryInfo *out_info){
    GalleryInfo info;ui_message("NHPSP","Loading gallery...");if(!nh_fetch_gallery(id,&info)){char msg[320];snprintf(msg,sizeof(msg),"Could not load gallery %d.\n%s\n\nDetails: errors.log",id,nh_last_error());ui_message("Gallery error",msg);ui_wait_exit();return 0;}
    unsigned char *cover_data=NULL;size_t cover_len=0;uint32_t *cover=NULL;int cw=0,ch=0;
    ui_message("NHPSP","Loading cover...");
    if(nh_download_cover_memory(&info,&cover_data,&cover_len)){image_load_memory(cover_data,cover_len,&cover,&cw,&ch,260,230);free(cover_data);}
    ui_wait_buttons_released();
    for(;;){
        draw_gallery_detail(id,&info,cover,cw,ch);uint32_t pressed=0,held=0;int ax=0,ay=0;ui_read_input(&pressed,&held,&ax,&ay);(void)held;(void)ax;(void)ay;
        if(pressed&PSP_CTRL_TRIANGLE){image_free(cover);return 0;}
        if(pressed&PSP_CTRL_CROSS){image_free(cover);if(out_info)*out_info=info;return 1;}
        if(pressed&PSP_CTRL_SQUARE)fav_toggle_confirm(id);
    }
}

int reader_run(const Gallery *g){
    if(!g)return 0;
    GalleryInfo info;
    if(!gallery_detail_run(g->id,&info))return 0;
    int page=0,zoom=0,panx=0,pany=0,full=0,diagnostics=0,pan_active=0;
    int tate_mode=settings_tate_mode();ui_wait_buttons_released();
    for(;;){
        uint32_t *pix=NULL;int iw=0,ih=0;
        ui_message(info.title[0]?info.title:"Gallery","Loading thumbnail...");
        if(!load_decoded_page_thumb(&info,page,&pix,&iw,&ih)){
            char msg[300];snprintf(msg,sizeof(msg),"Page %d/%d thumbnail failed.\n%s\n\nDetails: errors.log",page+1,info.num_pages,nh_last_error());ui_message("Image error",msg);ui_wait_exit();page_cache_clear();return 0;
        }
        for(;;){
            draw_reader(pix,iw,ih,page,info.num_pages,zoom,panx,pany,full,diagnostics,pan_active,tate_mode);
            uint32_t pressed=0,held=0;int ax=0,ay=0;ui_read_input(&pressed,&held,&ax,&ay);
            if(pressed&PSP_CTRL_TRIANGLE){if(full)image_free(pix);page_cache_clear();return 0;}
            if(pressed&PSP_CTRL_SELECT){diagnostics=!diagnostics;continue;}
            if(pressed&PSP_CTRL_LTRIGGER){if(page>0){if(full)image_free(pix);page--;zoom=0;panx=pany=0;full=0;pan_active=0;break;}}
            if(pressed&PSP_CTRL_RTRIGGER){if(page+1<info.num_pages){if(full)image_free(pix);page++;zoom=0;panx=pany=0;full=0;pan_active=0;break;}}
            if(pressed&PSP_CTRL_SQUARE){
                if(!full){
                    nh_log_page_step(&info,page,"full-ui-request","Square pressed; beginning full-size load");
                    page_cache_detach(info.media_id,page); /* keep displayed thumbnail alive while freeing its cache slot */
                    uint32_t *fullpix=NULL;int fw=0,fh=0;ui_message(info.title[0]?info.title:"Gallery","Loading full image...");
                    if(load_decoded_page_full(&info,page,&fullpix,&fw,&fh,&pix)){
                        if(fw>iw || fh>ih){
                            /* Keep the preview in the LRU cache when it survived
                             * the full-size allocation. If OOM recovery had to
                             * release it, pix is NULL and there is nothing to keep. */
                            if(pix)page_cache_put(info.media_id,page,pix,iw,ih);
                            pix=fullpix; iw=fw; ih=fh; full=1; zoom=4; panx=pany=0; pan_active=0;
                            {char d[128];snprintf(d,sizeof(d),"full image installed width=%d height=%d",fw,fh);nh_log_page_step(&info,page,"full-ui-success",d);}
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
                            ui_message("Full image", "Full-size image was decoded but was not larger than the thumbnail.\n\nSee errors.log for the full trace.");
                            ui_wait_buttons_released();
                        }
                    } else {
                        if(!pix && !load_decoded_page_thumb(&info,page,&pix,&iw,&ih)){
                            ui_message("Image memory error","Full-size decode exhausted available memory, and the preview could not be restored.\n\nClose other apps or return to the gallery list.");
                            ui_wait_exit();page_cache_clear();return 0;
                        }
                        page_cache_put(info.media_id,page,pix,iw,ih);
                        nh_log_page_step(&info,page,"full-ui-failure","full-size open pipeline failed after cache reclaim; preview restored when possible");
                        ui_message("Full image", "Full-size image could not be displayed.\n\nThe oldest cached pages and active preview were released to retry. See errors.log for the complete trace.");
                        ui_wait_buttons_released();
                    }
                }
            }
            if(pressed&PSP_CTRL_CROSS){if(zoom<4)zoom++;panx=pany=0;pan_active=0;}
            if(pressed&PSP_CTRL_CIRCLE){if(zoom>0)zoom--;panx=pany=0;pan_active=0;}
            if(zoom>0){
                static const int pct[]={50,65,80,100};
                int view_w=tate_mode?SCREEN_H:SCREEN_W,view_h=tate_mode?SCREEN_W:SCREEN_H;
                int dw=(int)((long)iw*pct[zoom-1]/100),dh=(int)((long)ih*pct[zoom-1]/100);int vx=0,vy=0;
                int key_speed_x=dw>view_w?((dw/90)>8?(dw/90):8):0,key_speed_y=dh>view_h?((dh/90)>8?(dh/90):8):0;
                int pan_left=tate_mode?PSP_CTRL_DOWN:PSP_CTRL_LEFT;
                int pan_right=tate_mode?PSP_CTRL_UP:PSP_CTRL_RIGHT;
                int pan_up=tate_mode?PSP_CTRL_LEFT:PSP_CTRL_UP;
                int pan_down=tate_mode?PSP_CTRL_RIGHT:PSP_CTRL_DOWN;
                if(held&pan_left)vx-=key_speed_x;
                if(held&pan_right)vx+=key_speed_x;
                if(held&pan_up)vy-=key_speed_y;
                if(held&pan_down)vy+=key_speed_y;
                int pan_ax=tate_mode?-ay:ax,pan_ay=tate_mode?ax:ay;
                int axabs=pan_ax<0?-pan_ax:pan_ax,ayabs=pan_ay<0?-pan_ay:pan_ay;
                if(axabs>10&&dw>view_w){int n=axabs-10,q=(n*n)/((118*118)/100),speed=key_speed_x+(dw/70)*q/100;if(speed<key_speed_x)speed=key_speed_x;if(speed>80)speed=80;vx+=pan_ax>0?speed:-speed;}
                if(ayabs>10&&dh>view_h){int n=ayabs-10,q=(n*n)/((118*118)/100),speed=key_speed_y+(dh/70)*q/100;if(speed<key_speed_y)speed=key_speed_y;if(speed>80)speed=80;vy+=pan_ay>0?speed:-speed;}
                panx+=vx;pany+=vy;int cw=dw>view_w?(int)((long)iw*view_w/dw):iw,ch=dh>view_h?(int)((long)ih*view_h/dh):ih,maxx=(iw-cw)/2,maxy=(ih-ch)/2;if(panx>maxx)panx=maxx;if(panx<-maxx)panx=-maxx;if(pany>maxy)pany=maxy;if(pany<-maxy)pany=-maxy;
                pan_active=(vx!=0||vy!=0);
            }else pan_active=0;
            sceKernelDelayThread(16000);
        }
    }
}
