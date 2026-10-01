#include "app.h"

static char g_err[256];
extern int json_parse_gallery_list(const char *, Gallery *, int);
extern int json_parse_gallery(const char *, GalleryInfo *);
static void seterr(const char *s){snprintf(g_err,sizeof(g_err),"%s",s?s:"unknown error");}
static void append_context(const char *kind,int gallery,int page,const char *url){
    FILE *fp=fopen("ms0:/PSP/GAME/NHPSP/errors.log","ab"); if(!fp)return;
    fprintf(fp,"CONTEXT: %s gallery=%d page=%d url=%s\n",kind?kind:"",gallery,page,url?url:""); fclose(fp);
}

void nh_free_galleries(Gallery *g,int count){
    if(!g)return;
    for(int i=0;i<count;i++){
        free(g[i].thumb_pixels); g[i].thumb_pixels=NULL;
    }
}

static const char *image_ext(char t){
    switch(t){
        case 'p': return "png";
        case 'g': return "gif";
        case 'w': return "webp";
        case 'b': return "bmp";
        default: return "jpg";
    }
}

static int load_thumb_url(Gallery *g, const char *url){
    unsigned char *data=NULL; size_t len=0; long s=0;
    if(!url || !*url) return 0;
    if(!http_get_to_memory(url,&data,&len,512*1024,&s)) return 0;
    int ok=image_load_memory(data,len,&g->thumb_pixels,&g->thumb_w,&g->thumb_h,96,96);
    free(data); return ok;
}

static int load_thumb_ext(Gallery *g, const char *ext){
    char url[256];
    if(!g || g->media_id<=0 || !ext || !*ext) return 0;
    snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/thumb.%s",g->media_id,ext);
    if(load_thumb_url(g,url)){
        snprintf(g->thumb_url,sizeof(g->thumb_url),"%s",url);
        return 1;
    }
    return 0;
}

static int load_thumb_with_fallbacks(Gallery *g){
    const char *primary = g->thumb_type ? image_ext(g->thumb_type) : NULL;
    const char *fallbacks[] = { "jpg", "webp" };

    /* 1. Exact format from API/URL. */
    if(primary && load_thumb_ext(g,primary)) return 1;

    /* 2. JPG, then 3. WebP. Never probe a long list of unrelated formats. */
    for(int i=0;i<2;i++){
        if(primary && strcmp(primary,fallbacks[i])==0) continue;
        if(load_thumb_ext(g,fallbacks[i])) return 1;
    }
    return 0;
}


int nh_fetch_latest(int page,Gallery*out,int max){
    if(!out||max<=0)return 0;
    memset(out,0,(size_t)max*sizeof(*out));
    char url[256];snprintf(url,sizeof(url),"https://nhentai.net/api/v2/galleries?page=%d&per_page=%d",page,max);
    unsigned char*json=NULL;size_t json_len=0;long status=0;
    if(!http_get_to_memory(url,&json,&json_len,1024*1024,&status)){
        snprintf(g_err,sizeof(g_err),"Latest API request failed: %.220s",nh_last_error());return 0;
    }
    char*tmp=(char*)malloc(json_len+1);
    if(!tmp){free(json);seterr("Not enough RAM for API response.");return 0;}
    memcpy(tmp,json,json_len);tmp[json_len]=0;free(json);
    int count=json_parse_gallery_list(tmp,out,max);free(tmp);
    if(count<=0){seterr("API response did not contain galleries.");return 0;}

    for(int i=0;i<count;i++){
        /* Exact API type first; if that fails, JPG; then WebP. */
        int ok=load_thumb_with_fallbacks(&out[i]);
        if(!ok){
            char msg[256];
            snprintf(msg,sizeof(msg),"thumbnail gallery=%d type=%c url=%s",
                     out[i].id,out[i].thumb_type?out[i].thumb_type:'?',out[i].thumb_url);
            append_context("thumbnail",out[i].id,0,msg);
            out[i].thumb_pixels=NULL; out[i].thumb_w=out[i].thumb_h=0;
        }
    }
    return count;
}

int nh_fetch_gallery(int id,GalleryInfo*info){
    if(!info)return 0;
    memset(info,0,sizeof(*info));
    char url[192];snprintf(url,sizeof(url),"https://nhentai.net/api/v2/galleries/%d",id);
    unsigned char*json=NULL;size_t len=0;long status=0;
    if(!http_get_to_memory(url,&json,&len,2*1024*1024,&status)){
        snprintf(g_err,sizeof(g_err),"Gallery API failed: %.230s",nh_last_error());return 0;
    }
    char*tmp=(char*)malloc(len+1);
    if(!tmp){free(json);seterr("Not enough RAM for gallery metadata.");return 0;}
    memcpy(tmp,json,len);tmp[len]=0;free(json);
    int ok=json_parse_gallery(tmp,info);free(tmp);
    if(!ok)seterr("Gallery response is missing page metadata.");
    return ok;
}

static const char*page_ext(char t){if(t=='p')return"png";if(t=='g')return"gif";if(t=='w')return"webp";if(t=='b')return"bmp";if(t=='j')return"jpg";return NULL;}

static int get_page_url(const GalleryInfo*info,int page,const char*ext,unsigned char**data,size_t*len){
    char url[256];long status=0;
    if(!ext || !*ext) return 0;
    snprintf(url,sizeof(url),"https://i.nhentai.net/galleries/%d/%d.%s",info->media_id,page+1,ext);
    int ok=http_get_to_memory(url,data,len,14*1024*1024,&status);
    if(!ok) append_context("page",info->media_id,page+1,url);
    return ok;
}

static int try_page_exts(const GalleryInfo *info,int page,const char *primary,unsigned char **data,size_t *len){
    const char *fallbacks[]={"jpg","webp"};
    if(primary && get_page_url(info,page,primary,data,len)) return 1;
    for(int i=0;i<2;i++){
        if(primary && strcmp(primary,fallbacks[i])==0) continue;
        if(get_page_url(info,page,fallbacks[i],data,len)) return 1;
    }
    return 0;
}

int nh_download_page_thumb_memory(const GalleryInfo *info,int page,unsigned char **data,size_t *len){
    if(data)*data=NULL;if(len)*len=0;
    if(!info||page<0||page>=info->num_pages)return 0;
    const char *primary=page_ext(info->page_types[page]);
    char url[256]; long status=0;
    if(primary){
        snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/%dt.%s",info->media_id,page+1,primary);
        if(http_get_to_memory(url,data,len,1024*1024,&status))return 1;
    }
    const char *fallbacks[]={"jpg","webp"};
    for(int i=0;i<2;i++){
        if(primary && strcmp(fallbacks[i],primary)==0)continue;
        snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/%dt.%s",info->media_id,page+1,fallbacks[i]);
        if(http_get_to_memory(url,data,len,1024*1024,&status))return 1;
    }
    append_context("page-thumb",info->media_id,page+1,url);
    return 0;
}

int nh_download_page_memory(const GalleryInfo*info,int page,unsigned char**data,size_t*len){
    if(data)*data=NULL;if(len)*len=0;
    if(!info||page<0||page>=info->num_pages)return 0;
    const char *primary=page_ext(info->page_types[page]);
    return try_page_exts(info,page,primary,data,len);
}

int nh_download_cover_memory(const GalleryInfo *info,unsigned char **data,size_t *len){
    if(data)*data=NULL;if(len)*len=0;if(!info||info->media_id<=0)return 0;
    const char *primary=page_ext(info->cover_type?info->cover_type:'j');
    const char *fallbacks[] = {"jpg","webp"};
    char url[256]; long status=0;

    /* Exact cover format from API first. */
    snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/cover.%s",info->media_id,primary);
    if(http_get_to_memory(url,data,len,1024*1024,&status)) return 1;

    /* Then JPG, then WebP. */
    for(int i=0;i<2;i++){
        if(strcmp(fallbacks[i],primary)==0) continue;
        snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/cover.%s",info->media_id,fallbacks[i]);
        if(http_get_to_memory(url,data,len,1024*1024,&status)) return 1;
    }

    /* Some deployments expose only the thumbnail endpoint. Keep the same
       exact-format -> JPG -> WebP order there as a final fallback. */
    snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/thumb.%s",info->media_id,primary);
    if(http_get_to_memory(url,data,len,1024*1024,&status)) return 1;
    for(int i=0;i<2;i++){
        if(strcmp(fallbacks[i],primary)==0) continue;
        snprintf(url,sizeof(url),"https://t.nhentai.net/galleries/%d/thumb.%s",info->media_id,fallbacks[i]);
        if(http_get_to_memory(url,data,len,1024*1024,&status)) return 1;
    }

    append_context("cover",info->media_id,0,url);
    return 0;
}
