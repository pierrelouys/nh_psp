#include "app.h"
#include "font.h"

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
        size_t free_ram=(size_t)sceKernelTotalFreeMemSize();
        size_t total_ram=32u*1024u*1024u;
        size_t used_ram=free_ram<total_ram ? total_ram-free_ram : 0;
        snprintf(d,sizeof(d),"RAM %lu/%lu MB   DL %.1f KB/s",
                 (unsigned long)(used_ram/(1024u*1024u)),
                 (unsigned long)(total_ram/(1024u*1024u)),
                 http_current_download_kbps());
        font_draw(5,253,1,d,0xFFFFFFFF);
    }
    ui_present();
}

static int load_decoded_page_thumb(const GalleryInfo *info,int page,uint32_t **pix,int *w,int *h){
    unsigned char *data=NULL;size_t len=0;
    if(!nh_download_page_thumb_memory(info,page,&data,&len))return 0;
    int ok=image_load_memory(data,len,pix,w,h,0,0);
    if(!ok){ char detail[256]; unsigned char b[12]={0}; size_t n=len<sizeof(b)?len:sizeof(b); memcpy(b,data,n); snprintf(detail,sizeof(detail),"HTTP succeeded; %s; bytes=%lu; head=%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",image_last_error(),(unsigned long)len,b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11]); nh_log_page_error(info,page,"thumbnail-decode",detail); }
    free(data);return ok;
}
static int load_decoded_page_full(const GalleryInfo *info,int page,uint32_t **pix,int *w,int *h){
    unsigned char *data=NULL;size_t len=0;
    if(!nh_download_page_memory(info,page,&data,&len))return 0;
    int ok=image_load_memory(data,len,pix,w,h,0,0);
    if(!ok){ char detail[256]; unsigned char b[12]={0}; size_t n=len<sizeof(b)?len:sizeof(b); memcpy(b,data,n); snprintf(detail,sizeof(detail),"HTTP succeeded; %s; bytes=%lu; head=%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",image_last_error(),(unsigned long)len,b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11]); nh_log_page_error(info,page,"full-decode",detail); }
    free(data);return ok;
}

static void draw_gallery_detail(const GalleryInfo *info,const uint32_t *cover,int cw,int ch){
    ui_clear(0xFF0D0E12);
    if(cover){int w=112,h=168;if((long)cw*h>(long)ch*w)h=(int)((long)ch*w/cw);else w=(int)((long)cw*h/ch);ui_draw_bitmap(cover,cw,ch,12+(112-w)/2,24+(168-h)/2,w,h);}else ui_fill_rect(12,24,112,168,0xFF24262C);
    int tx=140,tw=326;int total=font_width(1,info->title);if(total>tw)font_draw_box_wrap(tx,20,tw,1,info->title,0xFFFFFFFF,scroll_offset(info->title,tw,1),28);else font_draw_box(tx,20,tw,1,info->title,0xFFFFFFFF,0);
    char b[64];snprintf(b,sizeof(b),"%d pages",info->num_pages);font_draw(140,48,1,b,0xFFFFFFFF);snprintf(b,sizeof(b),"Gallery %d",info->media_id);font_draw(140,64,1,b,0xFFAAAAAA);
    font_draw(140,194,1,"X Open",0xFFFFFFFF);font_draw(220,194,1,"□ Jump",0xFFFFFFFF);font_draw(305,194,1,"△ Back",0xFFAAAAAA);
    ui_present();
}

static int gallery_detail_run(int id,GalleryInfo *out_info){
    GalleryInfo info;if(!nh_fetch_gallery(id,&info)){char msg[320];snprintf(msg,sizeof(msg),"Could not load gallery %d.\n%s\n\nDetails: errors.log",id,nh_last_error());ui_message("Gallery error",msg);ui_wait_exit();return 0;}
    unsigned char *cover_data=NULL;size_t cover_len=0;uint32_t *cover=NULL;int cw=0,ch=0;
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
            char msg[480];snprintf(msg,sizeof(msg),"Page %d/%d thumbnail failed.\n\n%s\n\nDetails: errors.log\n\nPress X to continue.",page+1,info.num_pages,image_last_error());ui_message("Image error",msg);ui_wait_x();return 0;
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
                    uint32_t *fullpix=NULL;int fw=0,fh=0;ui_message(info.title[0]?info.title:"Gallery","Loading full image...");
                    if(load_decoded_page_full(&info,page,&fullpix,&fw,&fh)){
                        if(fw>iw || fh>ih){
                            image_free(pix); pix=fullpix; iw=fw; ih=fh; full=1; zoom=4; panx=pany=0;
                        } else {
                            /* A successful full endpoint must still be larger than the thumbnail.
                               Do not silently replace the viewer with the same thumbnail. */
                            image_free(fullpix);
                            ui_message("Full image", "Full-size image was not larger than the thumbnail.\n\nCheck errors.log for the attempted formats.");
                        ui_wait_buttons_released();
                        }
                    } else {
                        char msg[480];
                        snprintf(msg,sizeof(msg),"Full-size image failed.\n\n%s\n\nSee errors.log for the URL and byte count.\n\nPress X to continue.",image_last_error());
                        ui_message("Full image error",msg);
                        ui_wait_x();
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
