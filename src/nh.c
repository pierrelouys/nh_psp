#include "app.h"
#include "memprof.h"

static char g_err[256];
extern int json_parse_gallery_list(const char *, Gallery *, int);
extern int json_parse_gallery(const char *, GalleryInfo *);
extern int json_parse_search_meta(const char *, int *, int *, int *);
static void seterr(const char *s){snprintf(g_err,sizeof(g_err),"%s",s?s:"unknown error");}
static void append_context(const char *kind,int gallery,int page,const char *url){
    nh_diag("CONTEXT failure kind=%s gallery=%d page=%d url=%s",kind?kind:"",gallery,page,url?url:"");
    FILE *fp=nh_log_open(); if(!fp)return;
    fprintf(fp,"CONTEXT: %s gallery=%d page=%d url=%s\n",kind?kind:"",gallery,page,url?url:""); nh_log_done(fp);
}

void nh_log_page_step(const GalleryInfo *info, int page, const char *stage, const char *detail) {
    nh_diag("STEP gallery=%d page=%d stage=%s detail=%s",info?info->media_id:0,page+1,stage?stage:"",detail?detail:"");
    FILE *fp=nh_log_open(); if(!fp)return;
    const char *ext=(info && page>=0 && page<info->num_pages) ? info->page_exts[page] : "";
    fprintf(fp,"TRACE: gallery=%d page=%d ext=%s stage=%s detail=%s\n",
            info?info->media_id:0,page+1,ext?ext:"",stage?stage:"",detail?detail:"");
    nh_log_done(fp);
}

void nh_free_galleries(Gallery *g,int count){
    if(!g)return;
    for(int i=0;i<count;i++){
        image_free(g[i].thumb_pixels); g[i].thumb_pixels=NULL;
    }
}

static void append_page_log(const GalleryInfo *info, int page, const char *stage, const char *detail) {
    nh_diag("PAGE-ERROR gallery=%d page=%d stage=%s detail=%s",info?info->media_id:0,page+1,stage?stage:"",detail?detail:"");
    FILE *fp=nh_log_open();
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
    nh_log_done(fp);
}

void nh_log_page_error(const GalleryInfo *info, int page, const char *stage, const char *detail) {
    append_page_log(info,page,stage,detail);
}

/* The thumbnail host also serves "<name>.png" as "<name>.png.webp". A lossy WebP decodes on the Media
 * Engine (~150 ms) while the PNG costs ~2.3 s of main CPU, so PNG thumbnails are requested as WebP first
 * and the original PNG stays as the fallback (download failure or decode failure). */
static int thumb_png_webp_url(const char *url,char *out,size_t cap){
    size_t n=url?strlen(url):0;
    const char *e;
    if(n<5||n+6>cap) return 0;
    e=url+n-4;
    if(e[0]!='.'||(e[1]|32)!='p'||(e[2]|32)!='n'||(e[3]|32)!='g') return 0;
    memcpy(out,url,n);
    memcpy(out+n,".webp",6);
    return 1;
}

static int load_thumb_raw(Gallery *g, const char *url, const char *decode_note){
    unsigned char *data=NULL; size_t len=0; long s=0;
    if(!url || !*url) return 0;
    unsigned int t0=nh_ms();
    if(!http_get_to_memory(url,&data,&len,NH_THUMB_MAX_BYTES,&s)){nh_diag("THUMB gallery=%d download FAILED after %ums: %s",g->id,nh_ms()-t0,nh_last_error());return 0;}
    unsigned int t1=nh_ms();
    ui_loading_note(decode_note && *decode_note ? decode_note : "Decoding image");
    http_set_activity(decode_note && *decode_note ? decode_note : "Decoding thumbnail");
    int ok=image_load_memory(data,len,&g->thumb_pixels,&g->thumb_w,&g->thumb_h,96,96);
    nh_diag("THUMB gallery=%d download=%ums decode=%ums %s",g->id,t1-t0,nh_ms()-t1,ok?"ok":"DECODE FAILED");
    free(data); return ok;
}

static int load_thumb_url(Gallery *g, const char *url, const char *decode_note){
    char v[256];
    if(thumb_png_webp_url(url,v,sizeof(v))){
        if(load_thumb_raw(g,v,decode_note)) return 1;
        nh_diag("THUMB gallery=%d .png.webp failed (%s); falling back to PNG",g?g->id:0,nh_last_error());
    }
    return load_thumb_raw(g,url,decode_note);
}

static int load_thumb_exact(Gallery *g, const char *decode_note){
    if(!g || !g->thumb_url[0]) return 0;
    if(load_thumb_url(g,g->thumb_url,decode_note)) return 1;
    return 0;
}

/* Only invoke this after an HTTP download failure. Decode failures remain
 * decode failures; they are not mislabeled as Wi-Fi problems. */
static int retry_thumb_after_network_error(Gallery *g,const char *initial_error){
    char error[192];
    snprintf(error,sizeof(error),"%s",initial_error?initial_error:"Network request failed");
    for(;;){
        char msg[320];
        snprintf(msg,sizeof(msg),"Thumbnail download failed for gallery %d.\n%s\n\nRetry the thumbnail, go back, or reconnect Wi-Fi.",g?g->id:0,error);
        if(!net_request_failure_choice(msg))return 0;
        if(load_thumb_exact(g,"Decoding thumbnail retry"))return 1;
        const char *e=nh_last_error();
        if(!e||!strcmp(e,"unknown error"))return 0; /* download worked; decoder failed */
        snprintf(error,sizeof(error),"%s",e);
    }
}


typedef struct {
    char url[256];
    unsigned char *data;
    size_t len;
    long status;
    int ok;
    volatile int done;
    int fallback_worked;
    int used_variant;         /* downloaded <url>.webp in place of the PNG; PNG is the fallback */
    int curl_code;
    unsigned int download_ms;
    int slot;                 /* persistent curl handle used by this worker */
    int stack_free;           /* worker stack headroom at exit (bytes), diagnostic */
    char error[192];
} ThumbDownloadJob;

static void log_thumb_failure(const Gallery *g);

/* Common tail of a thumbnail decode, whichever core did the work. */
static void thumb_decode_finished(Gallery *g, ThumbDownloadJob *job, int ok, unsigned int decode_ms,
                                  int *ready, int decoded, int downloaded, int count, const char *by){
    char act[64];
    if(!ok && job->used_variant){
        unsigned int tf=nh_ms();
        nh_diag("THUMB gallery=%d .png.webp decode failed (%s); fetching the PNG",g->id,image_last_error());
        free(job->data);
        job->data=NULL;
        job->used_variant=0;
        ok=load_thumb_raw(g,g->thumb_url,"Decoding thumbnail");
        decode_ms+=nh_ms()-tf;
        by="CPU-PNG";
    }
    nh_diag("THUMB gallery=%d download=%ums decode=%ums by=%s bytes=%lu %s",
            g->id,job->download_ms,decode_ms,by,(unsigned long)job->len,ok?"ok":"DECODE FAILED");
    if(!ok){
        char detail[192];
        snprintf(detail,sizeof(detail),"thumbnail decoder failed: %s",image_last_error());
        append_context("thumbnail-decode",g->id,0,detail);
    }
    free(job->data);
    job->data=NULL;
    if(ok) ++*ready;
    else{
        log_thumb_failure(g);
        g->thumb_pixels=NULL;
        g->thumb_w=g->thumb_h=0;
    }
    snprintf(act,sizeof(act),"Fetched %d/%d  Decoded %d/%d  Ready %d/%d",
             downloaded,count,decoded,count,*ready,count);
    ui_loading_note(act);
}


/* Worker stack. Logged stack_free (high-water headroom) was 26248 of 32768 bytes, i.e. ~6.5 KB used, in
 * every worker of the last run; 16 KB leaves ~9 KB spare. Raise it here if a PART/stack_free line ever shows
 * a worker close to the limit (a full TLS handshake in a worker has not been measured). */
#define NH_THUMB_STACK 0x4000

static int thumb_download_worker(SceSize args, void *argp) {
    ThumbDownloadJob *job = NULL;
    unsigned int t0;
    (void)args;
    if (!argp) return -1;
    /* sceKernelStartThread copies the argument bytes onto the new thread's
     * stack. Pass a pointer value so the worker writes into the caller's
     * still-live job record instead of a private copy. */
    memcpy(&job, argp, sizeof(job));
    if (!job) return -1;
    t0 = nh_ms();
    {
        char v[sizeof(job->url)];
        job->ok = 0;
        job->used_variant = 0;
        if (thumb_png_webp_url(job->url, v, sizeof(v))) {
            job->ok = http_get_to_memory_threaded(v, &job->data, &job->len,
                                                  NH_THUMB_MAX_BYTES, &job->status,
                                                  &job->fallback_worked,
                                                  &job->curl_code,
                                                  job->error, sizeof(job->error), job->slot);
            job->used_variant = job->ok;
        }
        if (!job->ok)
            job->ok = http_get_to_memory_threaded(job->url, &job->data, &job->len,
                                                  NH_THUMB_MAX_BYTES, &job->status,
                                                  &job->fallback_worked,
                                                  &job->curl_code,
                                                  job->error, sizeof(job->error), job->slot);
    }
    job->download_ms = nh_ms() - t0;
    job->stack_free = sceKernelGetThreadStackFreeSize(0);
    job->done=1;
    return 0;
}

static void log_thumb_failure(const Gallery *g) {
    char msg[256];
    snprintf(msg, sizeof(msg), "thumbnail gallery=%d ext=%s url=%s",
             g->id, g->thumb_ext[0] ? g->thumb_ext : "?", g->thumb_url);
    append_context("thumbnail", g->id, 0, msg);
}

void nh_load_thumbs(Gallery *out,int count){
    unsigned int tl=nh_ms();
    if (!out || count <= 0 || !settings_load_thumbnails()) return;
    nh_diag("THUMBS begin count=%d",count);
    memprof_mark("thumbnail-batch-begin");

    /* Single images keep the established synchronous path. A batch gets one
     * PSP user thread and one independent curl easy handle per image. */
    if (count == 1 || count > MAX_GALLERIES) {
        {int ready=0;for (int i=0;i<count;i++) {
            char act[64];
            snprintf(act,sizeof(act),"Downloading %d/%d",i+1,count);
            ui_loading_note(act);
            http_set_activity(act);
            {
                char decode_act[48];
                snprintf(decode_act,sizeof(decode_act),"Decoding %d/%d",i+1,count);
                int ok=load_thumb_exact(&out[i],decode_act);
                if(!ok && out[i].thumb_url[0]){
                    const char *e=nh_last_error();
                    if(e && strcmp(e,"unknown error")!=0)
                        ok=retry_thumb_after_network_error(&out[i],e);
                }
                if (!ok) {
                log_thumb_failure(&out[i]);
                out[i].thumb_pixels=NULL;
                out[i].thumb_w=out[i].thumb_h=0;
            } else {
                ready++;
                snprintf(act,sizeof(act),"Ready %d/%d images",ready,count);
                ui_loading_note(act);
                }
            }
        }
        {char act[64];snprintf(act,sizeof(act),"Ready %d/%d images",ready,count);ui_loading_note(act);}}
        nh_diag("THUMBS done count=%d total=%ums mode=serial",count,nh_ms()-tl);
    memprof_mark("thumbnail-batch-complete-serial");
        return;
    }

    {
        ThumbDownloadJob jobs[MAX_GALLERIES];
        SceUID tids[MAX_GALLERIES];
        int started[MAX_GALLERIES];
        int fallback_preferred = 0;
        memset(jobs, 0, sizeof(jobs));
        memset(started, 0, sizeof(started));
        for (int i=0;i<count;i++) tids[i] = -1;

        /* Settle the route (reachability / DoH) once, on this thread, so the
         * silent workers find a working candidate. */
        for (int i=0;i<count;i++) if (out[i].thumb_url[0]) { http_prepare_route(out[i].thumb_url); break; }
        http_set_activity("Downloading thumbnails in parallel");
        http_warmup_reap();   /* free the finished warm-up thread's stack before asking for more */
        nh_diag("THUMBS parallel launch count=%d stack=0x%X",count,NH_THUMB_STACK);
        nh_diag_part("thumbs launch");
        for (int i=0;i<count;i++) {
            char name[32];
            ThumbDownloadJob *job = &jobs[i];
            if (!out[i].thumb_url[0]) {
                snprintf(job->error,sizeof(job->error),"missing thumbnail URL");
                nh_diag("THUMBS[%d] gallery=%d skipped: missing URL",i,out[i].id);
                continue;
            }
            snprintf(job->url,sizeof(job->url),"%s",out[i].thumb_url);
            job->slot=i;
            snprintf(name,sizeof(name),"NH Thumb %d",i+1);
            tids[i] = sceKernelCreateThread(name,thumb_download_worker,32,NH_THUMB_STACK,PSP_THREAD_ATTR_USER,NULL);
            if (tids[i] < 0) {
                nh_diag("THUMBS[%d] gallery=%d create failed rc=0x%08X; will run serially",i,out[i].id,(unsigned)tids[i]);
                nh_diag_part("thumb create failed");
                continue;
            }
            {
                ThumbDownloadJob *arg = job;
                int sr = sceKernelStartThread(tids[i],sizeof(arg),&arg);
                if (sr < 0) {
                    nh_diag("THUMBS[%d] gallery=%d start failed rc=0x%08X; will run serially",i,out[i].id,(unsigned)sr);
                    sceKernelDeleteThread(tids[i]);
                    tids[i] = -1;
                    continue;
                }
                started[i] = 1;
                nh_diag("THUMBS[%d] gallery=%d worker started tid=%d url=%s",i,out[i].id,(int)tids[i],job->url);
            }
        }

        /* Decode each response as soon as its downloader finishes. Downloads
         * continue on their own PSP threads while the main CPU decodes the
         * already-arrived image; a slow fourth request no longer holds the
         * first three images hostage. Image decoder state remains main-thread
         * only, and each response buffer is freed immediately after decode. */
        {
            int active=0, finished=0, downloaded=0, decoded=0, ready=0;
            int processed[MAX_GALLERIES];
            int last_waiting=-1;
            memset(processed,0,sizeof(processed));
            for(int i=0;i<count;i++) if(started[i]) active++;
            {
                char act[64];
                snprintf(act,sizeof(act),"Downloading 0/%d",count);
                ui_loading_note(act);
            }
            int me_pending=0;
            ImageAsync *pend_ia[MAX_GALLERIES];
            unsigned int pend_t0[MAX_GALLERIES];
            memset(pend_ia,0,sizeof(pend_ia));
            memset(pend_t0,0,sizeof(pend_t0));
            for(;;){
                int waiting=0;
                for(int i=0;i<count;i++) if(started[i] && jobs[i].done && !processed[i]) waiting++;
                if(!(finished<active || me_pending>0 || waiting>0)) break;
                int newly_finished=0, progressed=0;
                http_cancel_poll();     /* Triangle: workers see the flag and abort their transfers */
                finished=0;
                for(int i=0;i<count;i++)
                    if(started[i] && jobs[i].done) finished++;
                downloaded=finished;
                /* Collect Media Engine decodes that completed while the CPU did something else. */
                for(int i=0;i<count;i++){
                    ThumbDownloadJob *job=&jobs[i];
                    uint32_t *px=NULL; int pw=0,ph=0,ok;
                    int r;
                    if(!pend_ia[i]) continue;
                    r=image_async_poll(pend_ia[i],&px,&pw,&ph);
                    if(r==0) continue;
                    pend_ia[i]=NULL; --me_pending; progressed=1; ++decoded;
                    if(r>0){
                        out[i].thumb_pixels=px; out[i].thumb_w=pw; out[i].thumb_h=ph; ok=1;
                    }else{
                        ok=0;   /* image_last_error() carries the ME failure */
                    }
                    thumb_decode_finished(&out[i],job,ok,nh_ms()-pend_t0[i],&ready,decoded,downloaded,count,"ME");
                }
                for(int i=0;i<count;i++){
                    ThumbDownloadJob *job=&jobs[i];
                    if(!started[i] || !job->done) continue;
                    if(!processed[i]){
                        unsigned int dt;
                        int ok=0;
                        /* An image the Media Engine decodes waits for the ME when it is busy; it is never
                         * decoded on the CPU instead (a CPU JPEG decode took ~1 s against ~80 ms on the ME). */
                        if(me_pending>0 && job->ok && job->data && job->len &&
                           image_me_wanted(job->data,job->len,96,96)) continue;
                        processed[i]=1;
                        ++newly_finished;
                        if(job->ok && job->data && job->len){
                            char act[64];
                            ImageAsync *ia=NULL;
                            snprintf(act,sizeof(act),"Decoding %d/%d",decoded+1,downloaded);
                            ui_loading_note(act);
                            http_set_activity(act);
                            dt=nh_ms();
                            /* Free Media Engine? Give it this image and keep the CPU for the next one. */
                            ia=image_async_begin(job->data,job->len,96,96);   /* NULL: not an ME format */
                            if(ia){
                                pend_ia[i]=ia; pend_t0[i]=dt; ++me_pending;
                                nh_diag("THUMB PIPE gallery=%d decode on Media Engine (%d other downloads active)",
                                        out[i].id, active - finished);
                                continue;
                            }
                            nh_diag("THUMB PIPE gallery=%d no async ME job (format the ME cannot decode, or ME out of memory), %d other downloads active",
                                    out[i].id, active - finished);
                            ok=image_load_memory(job->data,job->len,
                                                 &out[i].thumb_pixels,&out[i].thumb_w,
                                                 &out[i].thumb_h,96,96);
                            ++decoded;
                            thumb_decode_finished(&out[i],job,ok,nh_ms()-dt,&ready,decoded,downloaded,count,"CPU");
                        }else{
                            nh_diag("THUMB gallery=%d download FAILED curl=%d http=%ld: %s",
                                    out[i].id,job->curl_code,job->status,
                                    job->error[0]?job->error:"unknown error");
                            ui_loading_note("Thumbnail download failed");
                            free(job->data);
                            job->data=NULL;
                            log_thumb_failure(&out[i]);
                            out[i].thumb_pixels=NULL;
                            out[i].thumb_w=out[i].thumb_h=0;
                            {
                                char act[64];
                                snprintf(act,sizeof(act),"Fetched %d/%d  Decoded %d/%d  Ready %d/%d",
                                         downloaded,count,decoded,count,ready,count);
                                ui_loading_note(act);
                            }
                        }
                    }
                }
                if(newly_finished||progressed) last_waiting=finished;
                if(!newly_finished && !progressed){
                    if(finished<active && finished!=last_waiting){
                        char act[48];
                        snprintf(act,sizeof(act),"Downloading %d/%d",finished,count);
                        ui_loading_note(act);
                        last_waiting=finished;
                    }
                    sceKernelDelayThread(me_pending?2000:10000);
                }
            }
        }
        /* Join all download workers after their response buffers have been
         * consumed. This also completes any worker-side curl cleanup. */
        for (int i=0;i<count;i++) {
            if (!started[i]) continue;
            {
                int wr = sceKernelWaitThreadEnd(tids[i],NULL);
                nh_diag("THUMBS[%d] gallery=%d worker joined tid=%d rc=%d ok=%d curl=%d http=%ld bytes=%lu ms=%u stack_free=%d error=%s",
                        i,out[i].id,(int)tids[i],wr,jobs[i].ok,jobs[i].curl_code,jobs[i].status,
                        (unsigned long)jobs[i].len,jobs[i].download_ms,jobs[i].stack_free,
                        jobs[i].error[0]?jobs[i].error:"none");
            }
            sceKernelDeleteThread(tids[i]);
            if (jobs[i].fallback_worked) fallback_preferred = 1;
        }
        if (fallback_preferred) http_note_fallback_success();

        /* Only failed thread creation/start is retried through the existing
         * serial downloader. This is an explicit scheduling path, not a retry
         * for decoder or GU failures. */
        for(int i=0;i<count;i++){
            if(started[i]) continue;
            {
                char act[64];
                int ok;
                snprintf(act,sizeof(act),"Downloading %d/%d",i+1,count);
                ui_loading_note(act);
                http_set_activity(act);
                {
                    char decode_act[48];
                    snprintf(decode_act,sizeof(decode_act),"Decoding %d/%d",i+1,count);
                    ok=load_thumb_exact(&out[i],decode_act);
                }
                if(!ok && out[i].thumb_url[0]){
                    const char *e=nh_last_error();
                    if(e && strcmp(e,"unknown error")!=0)
                        ok=retry_thumb_after_network_error(&out[i],e);
                }
                if(!ok){
                    log_thumb_failure(&out[i]);
                    out[i].thumb_pixels=NULL;
                    out[i].thumb_w=out[i].thumb_h=0;
                }
                else{
                    int ready=0;
                    for(int j=0;j<count;j++) if(out[j].thumb_pixels) ready++;
                    snprintf(act,sizeof(act),"Ready %d/%d images",ready,count);
                    ui_loading_note(act);
                }
            }
        }
        for(int i=0;i<count;i++){
            if(started[i] && !jobs[i].ok && out[i].thumb_url[0]){
                if(retry_thumb_after_network_error(&out[i],jobs[i].error)){
                    int ready=0;for(int j=0;j<count;j++)if(out[j].thumb_pixels)ready++;
                    char act[64];snprintf(act,sizeof(act),"Ready %d/%d images",ready,count);ui_loading_note(act);
                }
            }
        }
    }
    nh_diag("THUMBS done count=%d total=%ums mode=parallel",count,nh_ms()-tl);
    memprof_mark("thumbnail-batch-complete");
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
        if(np)*np=a;
        if(pp)*pp=b;
        if(tot)*tot=c;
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
    if(settings_load_thumbnails()){
        for(;;){
            if(nh_download_cover_memory(info,&d,&l)){
                image_load_memory(d,l,&out->thumb_pixels,&out->thumb_w,&out->thumb_h,96,96);
                free(d);d=NULL;break;
            }
            char msg[300];snprintf(msg,sizeof(msg),"Cover thumbnail for favorite %d failed.\n%s\n\nRetry, go back, or reconnect Wi-Fi.",id,nh_last_error());
            if(!net_request_failure_choice(msg))break;
        }
    }
    free(info);
    return 1;
}
