#include "app.h"
#include "font.h"
#include <malloc.h>

static unsigned int reader_now_ms(void){return (unsigned int)(sceKernelGetSystemTimeLow()/1000u);}
static int scroll_offset(const char *s,int w,int scale){
    int total=font_width(scale,s); if(total<=w)return 0;
    int gap=28,cycle=total+gap; unsigned int t=reader_now_ms();
    if(t<700u)return 0;
    return (int)(((t-700u)/90u)%cycle);
}

static void draw_reader(const uint32_t *pix,int iw,int ih,int page,int total,int zoom,int panx,int pany,int full,int diagnostics){
    ui_clear(0xFF000000);
    int dw=iw,dh=ih;
    if(zoom==0){
        if((long)dw*SCREEN_H>(long)dh*SCREEN_W){dw=SCREEN_W;dh=(int)((long)ih*dw/iw);}
        else if(dh>SCREEN_H){dh=SCREEN_H;dw=(int)((long)iw*dh/ih);}
    }else{static const int pct[]={50,65,80,100};int p=pct[zoom-1];dw=(int)((long)iw*p/100);dh=(int)((long)ih*p/100);}
    if(dw<1)dw=1;if(dh<1)dh=1;
    int crop_w=(dw>SCREEN_W)?(int)((long)iw*SCREEN_W/dw):iw;
    int crop_h=(dh>SCREEN_H)?(int)((long)ih*SCREEN_H/dh):ih;
    int cx=(iw-crop_w)/2,cy=(ih-crop_h)/2;
    int crop_x=(dw>SCREEN_W)?cx+panx:0,crop_y=(dh>SCREEN_H)?cy+pany:0;
    if(crop_x<0)crop_x=0;if(crop_y<0)crop_y=0;if(crop_x+crop_w>iw)crop_x=iw-crop_w;if(crop_y+crop_h>ih)crop_y=ih-crop_h;
    int dx=(dw<SCREEN_W)?(SCREEN_W-dw)/2:0,dy=(dh<SCREEN_H)?(SCREEN_H-dh)/2:0;
    ui_draw_bitmap_crop(pix,iw,ih,crop_x,crop_y,crop_w,crop_h,dx,dy,dw>SCREEN_W?SCREEN_W:dw,dh>SCREEN_H?SCREEN_H:dh);

    ui_fill_rect(0,0,210,20,0xCC000000);char b[96];snprintf(b,sizeof(b),"%d/%d %s",page+1,total,full?"FULL":"THUMB");font_draw(6,3,1,b,0xFFFFFFFF);
    if(zoom>0){snprintf(b,sizeof(b),"%d%%",(int[]){50,65,80,100}[zoom-1]);ui_fill_rect(150,0,55,20,0xCC000000);font_draw(156,3,1,b,0xFFFFFFFF);}
    if(diagnostics){
        ui_fill_rect(0,250,480,22,0xE0000000);
        char d[112];
        struct mallinfo mi=mallinfo();
        size_t heap_total=(mi.arena>0)?(size_t)mi.arena:0;
        size_t heap_used=(mi.uordblks>0)?(size_t)mi.uordblks:0;
        size_t heap_free=(mi.fordblks>0)?(size_t)mi.fordblks:0;
        snprintf(d,sizeof(d),"HEAP %.1f/%.1f MB F %.1f   DL %.1f KB/s",
                 (double)heap_used/(1024.0*1024.0),
                 (double)heap_total/(1024.0*1024.0),
                 (double)heap_free/(1024.0*1024.0),
                 http_current_download_kbps());
        font_draw(5,253,1,d,0xFFFFFFFF);
    }
    ui_present();
}

static int load_decoded_page_thumb(const GalleryInfo *info,int page,uint32_t **pix,int *w,int *h){
    char d[256];
    nh_log_page_step(info,page,"thumbnail-open-start","begin page thumbnail open");
    snprintf(d,sizeof(d),"extension=%s",info->page_exts[page]);
    nh_log_page_step(info,page,"thumbnail-metadata","using API-derived extension");
    nh_log_page_step(info,page,"thumbnail-request","requesting t.nhentai page thumbnail");
    unsigned char *data=NULL;size_t len=0;
    if(!nh_download_page_thumb_memory(info,page,&data,&len)){nh_log_page_step(info,page,"thumbnail-open-failure","HTTP/download stage failed");return 0;}
    snprintf(d,sizeof(d),"bytes=%lu signature=%s",(unsigned long)len,image_detect_type(data,len));
    nh_log_page_step(info,page,"thumbnail-buffer","downloaded bytes inspected");
    nh_log_page_step(info,page,"thumbnail-decode-start","calling image_load_memory");ui_loading_note("Decoding preview image");
    int ok=image_load_memory(data,len,pix,w,h,0,0);
    if(ok){snprintf(d,sizeof(d),"decoder=success width=%d height=%d",*w,*h);nh_log_page_step(info,page,"thumbnail-decode-success",d);}
    else {snprintf(d,sizeof(d),"decoder=failure reason=%s",image_last_error());nh_log_page_step(info,page,"thumbnail-decode-failure",d);nh_log_page_error(info,page,"thumbnail-decode",image_last_error());}
    free(data);nh_log_page_step(info,page,ok?"thumbnail-open-success":"thumbnail-open-failure",ok?"thumbnail ready for display":"thumbnail could not be decoded");return ok;
}
static int load_decoded_page_full(const GalleryInfo *info,int page,uint32_t **pix,int *w,int *h){
    char d[256];
    nh_log_page_step(info,page,"full-open-start","begin full-size image open");
    snprintf(d,sizeof(d),"extension=%s",info->page_exts[page]);
    nh_log_page_step(info,page,"full-metadata","using API-derived extension");
    nh_log_page_step(info,page,"full-request","requesting i.nhentai full-size image");
    unsigned char *data=NULL;size_t len=0;
    if(!nh_download_page_memory(info,page,&data,&len)){nh_log_page_step(info,page,"full-open-failure","HTTP/download stage failed");return 0;}
    snprintf(d,sizeof(d),"bytes=%lu signature=%s",(unsigned long)len,image_detect_type(data,len));
    nh_log_page_step(info,page,"full-buffer","downloaded bytes inspected");
    nh_log_page_step(info,page,"full-decode-start","calling image_load_memory");ui_loading_note("Decoding full image - can take a few seconds");
    int ok=image_load_memory(data,len,pix,w,h,0,0);
    if(ok){snprintf(d,sizeof(d),"decoder=success width=%d height=%d",*w,*h);nh_log_page_step(info,page,"full-decode-success",d);}
    else {snprintf(d,sizeof(d),"decoder=failure reason=%s",image_last_error());nh_log_page_step(info,page,"full-decode-failure",d);nh_log_page_error(info,page,"full-decode",image_last_error());}
    free(data);nh_log_page_step(info,page,ok?"full-open-success":"full-open-failure",ok?"full image decoded":"full image could not be decoded");return ok;
}

static void draw_gallery_detail(const GalleryInfo *info,const uint32_t *cover,int cw,int ch){
    ui_clear(0xFF0D0E12);
    if(cover){int w=112,h=168;if((long)cw*h>(long)ch*w)h=(int)((long)ch*w/cw);else w=(int)((long)cw*h/ch);ui_draw_bitmap(cover,cw,ch,12+(112-w)/2,24+(168-h)/2,w,h);}else ui_fill_rect(12,24,112,168,0xFF24262C);
    int tx=140,tw=326;int total=font_width(1,info->title);if(total>tw)font_draw_box_wrap(tx,20,tw,1,info->title,0xFFFFFFFF,scroll_offset(info->title,tw,1),28);else font_draw_box(tx,20,tw,1,info->title,0xFFFFFFFF,0);
    char b[64];snprintf(b,sizeof(b),"%d pages",info->num_pages);font_draw(140,48,1,b,0xFFFFFFFF);snprintf(b,sizeof(b),"Gallery %d",info->media_id);font_draw(140,64,1,b,0xFFAAAAAA);
    font_draw(140,194,1,SYM_CROSS " Open",0xFFFFFFFF);font_draw(220,194,1,SYM_SQUARE " Jump",0xFFFFFFFF);font_draw(305,194,1,SYM_TRIANGLE " Back",0xFFAAAAAA);
    ui_present();
}

static int gallery_detail_run(int id,GalleryInfo *out_info){
    GalleryInfo info;ui_message("NHPSP","Loading gallery...");if(!nh_fetch_gallery(id,&info)){char msg[320];snprintf(msg,sizeof(msg),"Could not load gallery %d.\n%s\n\nDetails: errors.log",id,nh_last_error());ui_message("Gallery error",msg);ui_wait_exit();return 0;}
    unsigned char *cover_data=NULL;size_t cover_len=0;uint32_t *cover=NULL;int cw=0,ch=0;
    ui_message("NHPSP","Loading cover...");
    if(nh_download_cover_memory(&info,&cover_data,&cover_len)){image_load_memory(cover_data,cover_len,&cover,&cw,&ch,260,230);free(cover_data);}
    ui_wait_buttons_released();
    for(;;){
        draw_gallery_detail(&info,cover,cw,ch);uint32_t pressed=0,held=0;int ax=0,ay=0;ui_read_input(&pressed,&held,&ax,&ay);(void)held;(void)ax;(void)ay;
        if(pressed&PSP_CTRL_TRIANGLE){image_free(cover);return 0;}
        if(pressed&PSP_CTRL_CROSS){image_free(cover);if(out_info)*out_info=info;return 1;}
        if(pressed&PSP_CTRL_SQUARE){int nid=ui_gallery_number(id);if(nid>0){image_free(cover);return gallery_detail_run(nid,out_info);}}
    }
}

int reader_run(const Gallery *g){
    if(!g)return 0;GalleryInfo info;if(!gallery_detail_run(g->id,&info))return 0;
    int page=0,zoom=0,panx=0,pany=0,full=0,diagnostics=0;ui_wait_buttons_released();
    for(;;){
        uint32_t *pix=NULL;int iw=0,ih=0;
        ui_message(info.title[0]?info.title:"Gallery","Loading thumbnail...");
        if(!load_decoded_page_thumb(&info,page,&pix,&iw,&ih)){
            char msg[300];snprintf(msg,sizeof(msg),"Page %d/%d thumbnail failed.\n%s\n\nDetails: errors.log",page+1,info.num_pages,nh_last_error());ui_message("Image error",msg);ui_wait_exit();return 0;
        }
        for(;;){
            draw_reader(pix,iw,ih,page,info.num_pages,zoom,panx,pany,full,diagnostics);
            uint32_t pressed=0,held=0;int ax=0,ay=0;ui_read_input(&pressed,&held,&ax,&ay);
            if(pressed&PSP_CTRL_TRIANGLE){image_free(pix);return 0;}
            if(pressed&PSP_CTRL_SELECT){diagnostics=!diagnostics;continue;}
            if(pressed&PSP_CTRL_LTRIGGER){if(page>0){image_free(pix);page--;zoom=0;panx=pany=0;full=0;break;}}
            if(pressed&PSP_CTRL_RTRIGGER){if(page+1<info.num_pages){image_free(pix);page++;zoom=0;panx=pany=0;full=0;break;}}
            if(pressed&PSP_CTRL_SQUARE){
                if(!full){
                    nh_log_page_step(&info,page,"full-ui-request","Square pressed; beginning full-size load");
                    uint32_t *fullpix=NULL;int fw=0,fh=0;ui_message(info.title[0]?info.title:"Gallery","Loading full image...");
                    if(load_decoded_page_full(&info,page,&fullpix,&fw,&fh)){
                        if(fw>iw || fh>ih){
                            image_free(pix); pix=fullpix; iw=fw; ih=fh; full=1; zoom=4; panx=pany=0;
                            {char d[128];snprintf(d,sizeof(d),"full image installed width=%d height=%d",fw,fh);nh_log_page_step(&info,page,"full-ui-success",d);}
                        } else {
                            /* A successful full endpoint must still be larger than the thumbnail.
                               Do not silently replace the viewer with the same thumbnail. */
                            image_free(fullpix);
                            nh_log_page_step(&info,page,"full-ui-reject","decoded full image was not larger than thumbnail");
                            ui_message("Full image", "Full-size image was decoded but was not larger than the thumbnail.\n\nSee errors.log for the full trace.");
                        ui_wait_buttons_released();
                        }
                    } else {
                        nh_log_page_step(&info,page,"full-ui-failure","full-size open pipeline failed; see preceding TRACE entries");
                        ui_message("Full image", "Full-size image could not be displayed.\n\nSee errors.log for the complete open trace.");
                        ui_wait_buttons_released();
                    }
                }
            }
            if(pressed&PSP_CTRL_CROSS){if(zoom<4)zoom++;panx=pany=0;}
            if(pressed&PSP_CTRL_CIRCLE){if(zoom>0)zoom--;panx=pany=0;}
            if(zoom>0){
                static const int pct[]={50,65,80,100};
                int dw=(int)((long)iw*pct[zoom-1]/100),dh=(int)((long)ih*pct[zoom-1]/100);int vx=0,vy=0;
                int key_speed_x=dw>SCREEN_W?((dw/90)>8?(dw/90):8):0,key_speed_y=dh>SCREEN_H?((dh/90)>8?(dh/90):8):0;
                if(held&PSP_CTRL_LEFT)vx-=key_speed_x;if(held&PSP_CTRL_RIGHT)vx+=key_speed_x;if(held&PSP_CTRL_UP)vy-=key_speed_y;if(held&PSP_CTRL_DOWN)vy+=key_speed_y;
                int axabs=ax<0?-ax:ax,ayabs=ay<0?-ay:ay;
                if(axabs>10&&dw>SCREEN_W){int n=axabs-10,q=(n*n)/((118*118)/100),speed=key_speed_x+(dw/70)*q/100;if(speed<key_speed_x)speed=key_speed_x;if(speed>80)speed=80;vx+=ax>0?speed:-speed;}
                if(ayabs>10&&dh>SCREEN_H){int n=ayabs-10,q=(n*n)/((118*118)/100),speed=key_speed_y+(dh/70)*q/100;if(speed<key_speed_y)speed=key_speed_y;if(speed>80)speed=80;vy+=ay>0?speed:-speed;}
                panx+=vx;pany+=vy;int cw=dw>SCREEN_W?(int)((long)iw*SCREEN_W/dw):iw,ch=dh>SCREEN_H?(int)((long)ih*SCREEN_H/dh):ih,maxx=(iw-cw)/2,maxy=(ih-ch)/2;if(panx>maxx)panx=maxx;if(panx<-maxx)panx=-maxx;if(pany>maxy)pany=maxy;if(pany<-maxy)pany=-maxy;
            }
            sceKernelDelayThread(16000);
        }
    }
}
