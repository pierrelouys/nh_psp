#include "app.h"

static char g_err[256];
extern int json_parse_gallery_list(const char *, Gallery *, int);
extern int json_parse_gallery(const char *, GalleryInfo *);
extern int json_parse_search_meta(const char *, int *, int *, int *);
static void seterr(const char *s){snprintf(g_err,sizeof(g_err),"%s",s?s:"unknown error");}
static void append_context(const char *kind,int gallery,int page,const char *url){
    nh_diag("CONTEXT failure kind=%s gallery=%d page=%d url=%s",kind?kind:"",gallery,page,url?url:"");
    FILE *fp=nh_log_fopen("errors.log","ab"); if(!fp)return;
    fprintf(fp,"CONTEXT: %s gallery=%d page=%d url=%s\n",kind?kind:"",gallery,page,url?url:""); fclose(fp);
}

void nh_log_page_step(const GalleryInfo *info, int page, const char *stage, const char *detail) {
    nh_diag("STEP gallery=%d page=%d stage=%s detail=%s",info?info->media_id:0,page+1,stage?stage:"",detail?detail:"");
    FILE *fp=nh_log_fopen("errors.log","ab"); if(!fp)return;
    const char *ext=(info && page>=0 && page<info->num_pages) ? info->page_exts[page] : "";
    fprintf(fp,"TRACE: gallery=%d page=%d ext=%s stage=%s detail=%s\n",
            info?info->media_id:0,page+1,ext?ext:"",stage?stage:"",detail?detail:"");
    fclose(fp);
}

void nh_free_galleries(Gallery *g,int count){
    if(!g)return;
    for(int i=0;i<count;i++){
        free(g[i].thumb_pixels); g[i].thumb_pixels=NULL;
    }
}

static void append_page_log(const GalleryInfo *info, int page, const char *stage, const char *detail) {
    nh_diag("PAGE-ERROR gallery=%d page=%d stage=%s detail=%s",info?info->media_id:0,page+1,stage?stage:"",detail?detail:"");
    FILE *fp=nh_log_fopen("errors.log","ab");
    if(!fp)return;
    const char *ext=(info && page>=0 && page<info->num_pages) ? info->page_exts[page] : "";
    char url[256]; url[0]=0;
    if(info && page>=0 && page<info->num_pages && ext && ext[0]) {
        const char *host=(stage && strstr(stage,"thumbnail")) ? "t.nhentai.net" : "i.nhentai.net";
        if(stage && strstr(stage,"thumbnail"))
            snprintf(url,sizeof(url),"https://%s/galleries/%d/%dt.%s",host,info->media_id,page+1,ext);
        else
            snprintf(url,sizeof(url),"https://%s/galleries/%d/%d.%s",host,info->media_id,page+1,ext);
    }
    fprintf(fp,"\n=== IMAGE ERROR ===\nGALLERY: %d\nPAGE: %d\nEXTENSION: %s\nURL: %s\nSTAGE: %s\nDETAIL: %s\n",
            info?info->media_id:0,page+1,ext?ext:"",url,stage?stage:"",detail?detail:"");
    fclose(fp);
}

void nh_log_page_error(const GalleryInfo *info, int page, const char *stage, const char *detail) {
    append_page_log(info,page,stage,detail);
}

static int load_thumb_url(Gallery *g, const char *url){
    unsigned char *data=NULL; size_t len=0; long s=0;
    if(!url || !*url) return 0;
    unsigned int t0=nh_ms();
    if(!http_get_to_memory(url,&data,&len,512*1024,&s)){nh_diag("THUMB gallery=%d download FAILED after %ums: %s",g->id,nh_ms()-t0,nh_last_error());return 0;}
    unsigned int t1=nh_ms();
    int ok=image_load_memory(data,len,&g->thumb_pixels,&g->thumb_w,&g->thumb_h,96,96);
    nh_diag("THUMB gallery=%d download=%ums decode=%ums %s",g->id,t1-t0,nh_ms()-t1,ok?"ok":"DECODE FAILED");
    free(data); return ok;
}

static int load_thumb_exact(Gallery *g){
    if(!g || !g->thumb_url[0]) return 0;
    if(load_thumb_url(g,g->thumb_url)) return 1;
    return 0;
}


void nh_load_thumbs(Gallery *out,int count){
    unsigned int tl=nh_ms();
    nh_diag("THUMBS begin count=%d",count);
    for(int i=0;i<count;i++){
        char act[48];snprintf(act,sizeof(act),"Thumbnail %d/%d",i+1,count);http_set_activity(act);
        int ok=load_thumb_exact(&out[i]);
        if(!ok){
            char msg[256];
            snprintf(msg,sizeof(msg),"thumbnail gallery=%d ext=%s url=%s",
                     out[i].id,out[i].thumb_ext[0]?out[i].thumb_ext:"?",out[i].thumb_url);
            append_context("thumbnail",out[i].id,0,msg);
            out[i].thumb_pixels=NULL;out[i].thumb_w=out[i].thumb_h=0;
        }
    }
    nh_diag("THUMBS done count=%d total=%ums",count,nh_ms()-tl);
}

/* Returns count, 0 if the response held no galleries, -1 if the request failed. */
static int nh_fetch_list_ex(const char *url,const char *label,Gallery *out,int max,int thumbs,int *np,int *pp,int *tot){
    if(!out||max<=0)return 0;
    memset(out,0,(size_t)max*sizeof(*out));
    char act[64];snprintf(act,sizeof(act),"Fetching %s",label?label:"list");http_set_activity(act);
    unsigned int tl=nh_ms();
    nh_diag("LIST begin %s url=%s",label?label:"list",url);
    unsigned char*json=NULL;size_t json_len=0;long status=0;
    if(!http_get_to_memory(url,&json,&json_len,1024*1024,&status)){
        snprintf(g_err,sizeof(g_err),"%s request failed: %.220s",label?label:"Gallery list",nh_last_error());
        return -1;
    }
    char*tmp=(char*)malloc(json_len+1);
    if(!tmp){free(json);seterr("Not enough RAM for gallery list response.");return -1;}
    memcpy(tmp,json,json_len);tmp[json_len]=0;free(json);
    unsigned int tp=nh_ms();
    int count=json_parse_gallery_list(tmp,out,max);
    nh_diag("LIST %s: http+copy=%ums json_bytes=%lu parse=%ums parsed=%d",label?label:"list",tp-tl,(unsigned long)json_len,nh_ms()-tp,count);
    if(np||pp||tot){
        int a=0,b=0,c=0;json_parse_search_meta(tmp,&a,&b,&c);
        if(np)*np=a;if(pp)*pp=b;if(tot)*tot=c;
    }
    free(tmp);
    if(count<=0){seterr("Gallery list response did not contain galleries.");return 0;}
    if(thumbs)nh_load_thumbs(out,count);
    nh_diag("LIST done %s total=%ums",label?label:"list",nh_ms()-tl);
    return count;
}

static int nh_fetch_list(const char *url,const char *label,Gallery *out,int max){
    return nh_fetch_list_ex(url,label,out,max,1,NULL,NULL,NULL);
}

int nh_fetch_latest(int page,Gallery*out,int max){
    char url[256];
    snprintf(url,sizeof(url),"https://nhentai.net/api/v2/galleries?page=%d&per_page=%d",page,max);
    return nh_fetch_list(url,"Latest galleries",out,max);
}

/* The popular endpoint takes no parameters and returns a fixed set (5). We show the first max. */
int nh_fetch_popular(Gallery*out,int max){
    return nh_fetch_list("https://nhentai.net/api/v2/galleries/popular","Popular galleries",out,max);
}

int nh_fetch_search(const char*query,int page,Gallery*out,int max,int*np,int*pp,int*tot){
    char enc[256];size_t w=0;
    for(const unsigned char*c=(const unsigned char*)(query?query:"");*c&&w+4<sizeof(enc);c++){
        if(isalnum(*c)||*c=='-'||*c=='_'||*c=='.'||*c=='~')enc[w++]=(char)*c;
        else if(*c==' ')enc[w++]='+';
        else w+=(size_t)snprintf(enc+w,sizeof(enc)-w,"%%%02X",*c);
    }
    enc[w]=0;
    char url[400];
    /* The search endpoint has a fixed page size and takes no per_page. */
    snprintf(url,sizeof(url),"https://nhentai.net/api/v2/search?query=%s&sort=date&page=%d",enc,page);
    return nh_fetch_list_ex(url,"search results",out,max,0,np,pp,tot);
}

int nh_fetch_gallery(int id,GalleryInfo*info){
    if(!info)return 0;
    memset(info,0,sizeof(*info));
    char url[192];snprintf(url,sizeof(url),"https://nhentai.net/api/v2/galleries/%d",id);
    {char act[48];snprintf(act,sizeof(act),"Gallery %d info",id);http_set_activity(act);}
    unsigned char*json=NULL;size_t len=0;long status=0;
    if(!http_get_to_memory(url,&json,&len,2*1024*1024,&status)){
        snprintf(g_err,sizeof(g_err),"Gallery API failed: %.230s",nh_last_error());return 0;
    }
    char*tmp=(char*)malloc(len+1);
    if(!tmp){free(json);seterr("Not enough RAM for gallery metadata.");return 0;}
    memcpy(tmp,json,len);tmp[len]=0;free(json);
    unsigned int tp=nh_ms();
    int ok=json_parse_gallery(tmp,info);free(tmp);
    nh_diag("GALLERY %d info: json_bytes=%lu parse=%ums ok=%d pages=%d",id,(unsigned long)len,nh_ms()-tp,ok,ok?info->num_pages:0);
    if(!ok)seterr("Gallery response is missing page metadata.");
    return ok;
}

static int get_page_url(const GalleryInfo*info,int page,const char*ext,unsigned char**data,size_t*len){
    char url[256];long status=0;
    if(!info||page<0||page>=info->num_pages||!ext||!*ext){seterr("invalid page URL arguments");return 0;}
    snprintf(url,sizeof(url),"https://i.nhentai.net/galleries/%d/%d.%s",info->media_id,page+1,ext);
    {char act[64];snprintf(act,sizeof(act),"Page %d/%d (full size)",page+1,info->num_pages);http_set_activity(act);}
    { char d[320]; snprintf(d,sizeof(d),"url=%s",url); nh_log_page_step(info,page,"full-http-start",d); }
    int ok=http_get_to_memory(url,data,len,14*1024*1024,&status);
    if(ok){ char d[320]; snprintf(d,sizeof(d),"http=%ld bytes=%lu type=%s",status,(unsigned long)(len?*len:0),image_detect_type(data?*data:NULL,len?*len:0)); nh_log_page_step(info,page,"full-http-success",d); }
    else { char d[320]; snprintf(d,sizeof(d),"http=%ld error=%s",status,nh_last_error()); nh_log_page_step(info,page,"full-http-failure",d); append_context("page",info->media_id,page+1,url); }
    return ok;
}

int nh_download_page_thumb_memory(const GalleryInfo *info,int page,unsigned char **data,size_t *len){
    if(data) *data = NULL;
    if(len) *len = 0;
    if(!info || page < 0 || page >= info->num_pages) return 0;
    const char *ext=info->page_exts[page];
    if(!ext[0]){seterr("Gallery metadata has no image extension for this page.");nh_log_page_step(info,page,"thumbnail-metadata-failure","pages[].path has no usable extension");return 0;}
    char url[256];long status=0;snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/%dt.%s",info->media_id,page+1,ext);
    {char act[64];snprintf(act,sizeof(act),"Page %d/%d (preview)",page+1,info->num_pages);http_set_activity(act);}
    {char d[320];snprintf(d,sizeof(d),"url=%s",url);nh_log_page_step(info,page,"thumbnail-http-start",d);}
    if(http_get_to_memory(url,data,len,1024*1024,&status)){char d[320];snprintf(d,sizeof(d),"http=%ld bytes=%lu type=%s",status,(unsigned long)(len?*len:0),image_detect_type(data?*data:NULL,len?*len:0));nh_log_page_step(info,page,"thumbnail-http-success",d);return 1;}
    {char d[320];snprintf(d,sizeof(d),"http=%ld error=%s",status,nh_last_error());nh_log_page_step(info,page,"thumbnail-http-failure",d);}
    append_context("page-thumb",info->media_id,page+1,url);return 0;
}

int nh_download_page_memory(const GalleryInfo*info,int page,unsigned char**data,size_t*len){
    if(data) *data = NULL;
    if(len) *len = 0;
    if(!info || page < 0 || page >= info->num_pages) return 0;
    const char *ext=info->page_exts[page];
    if(!ext[0]){
        seterr("Gallery metadata has no image extension for this page.");
        append_page_log(info,page,"metadata","pages[].path has no usable extension");
        return 0;
    }
    return get_page_url(info,page,ext,data,len);
}

int nh_download_cover_memory(const GalleryInfo *info,unsigned char **data,size_t *len){
    if(data) *data = NULL;
    if(len) *len = 0;
    if(!info || info->media_id <= 0) return 0;
    const char *ext=info->cover_ext;
    if(!ext[0]){
        seterr("Gallery metadata has no cover image extension.");
        return 0;
    }
    char url[256];long status=0;
    snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/cover.%s",info->media_id,ext);
    http_set_activity("Cover image");
    if(http_get_to_memory(url,data,len,1024*1024,&status)) return 1;
    append_context("cover",info->media_id,0,url);
    return 0;
}

/* Favorites only store ids, so rebuild a list entry from the gallery API plus its cover. */
int nh_fetch_favorite(int id,Gallery *out){
    if(!out)return 0;
    memset(out,0,sizeof(*out));
    out->id=id;
    GalleryInfo *info=(GalleryInfo*)malloc(sizeof(GalleryInfo));
    if(!info){snprintf(out->title,sizeof(out->title),"Gallery %d",id);return 0;}
    int ok=nh_fetch_gallery(id,info);
    if(!ok){snprintf(out->title,sizeof(out->title),"Gallery %d (offline)",id);free(info);return 0;}
    out->media_id=info->media_id;
    snprintf(out->title,sizeof(out->title),"%s",info->title[0]?info->title:"Gallery");
    unsigned char *d=NULL;size_t l=0;
    if(nh_download_cover_memory(info,&d,&l)){
        image_load_memory(d,l,&out->thumb_pixels,&out->thumb_w,&out->thumb_h,96,96);
        free(d);
    }
    free(info);
    return 1;
}
