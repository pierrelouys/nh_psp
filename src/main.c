#include "app.h"
#include "memory.h"
#include "memprof.h"
#include <sys/stat.h>

PSP_MODULE_INFO("NHPSP", 0, 2, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);

volatile int g_running = 1;

/* HOME > Exit Game. The main thread notices g_running == 0 at its next input poll (ui_poll,
 * ui_read_input and the other input loops call NH_EXIT_IF_REQUESTED) and runs nh_exit_app().
 * Some places never poll input for a while: a page decode, a download, the Media Engine wait loop,
 * the system keyboard. This callback thread is the watchdog for those: it gives the main thread
 * EXIT_GRACE_MS to exit by itself, then exits the game directly. It never does so while a Media
 * Engine job is in flight, because the ME would keep writing into memory the system takes back. */
#define EXIT_GRACE_MS 3000
#define EXIT_ME_WAIT_MS 10000
static volatile int g_exit_started;

void nh_exit_app(void) {
    unsigned int waited = 0;
    if (g_exit_started) for (;;) sceKernelDelayThread(100000);   /* the other thread is already exiting */
    g_exit_started = 1;
    nh_diag("EXIT requested (HOME > Exit Game): shutting down");
    while (me_busy() && waited < 4000u) { sceKernelDelayThread(10000); waited += 10; }
    http_warmup_stop(1);   /* the TLS warm-up thread owns sockets: stop it before the net stack goes */
    net_stop();
    image_shutdown();
    ui_shutdown();
    memprof_end();
    sceKernelExitGame();
    for (;;) sceKernelDelayThread(100000);
}

static int exit_cb(int arg1, int arg2, void *common) {
    unsigned int waited = 0;
    (void)arg1; (void)arg2; (void)common;
    g_running = 0;
    /* 1. let the main thread exit cleanly (it ends in sceKernelExitGame(), so this never returns then) */
    while (waited < EXIT_GRACE_MS || (g_exit_started && waited < 2u * EXIT_GRACE_MS)) {
        sceKernelDelayThread(20000);
        waited += 20;
    }
    /* 2. the main thread is stuck in something that does not poll input: force the exit, but only
     *    once the Media Engine is idle */
    while (me_busy() && waited < EXIT_GRACE_MS + EXIT_ME_WAIT_MS) {
        sceKernelDelayThread(20000);
        waited += 20;
    }
    nh_diag("EXIT forced by the HOME callback after %ums (main thread did not exit; ME %s)",
            waited, me_busy() ? "still busy" : "idle");
    sceKernelExitGame();
    return 0;
}

static int cb_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int cb = sceKernelCreateCallback("NHPSP Exit", exit_cb, NULL);
    if (cb >= 0) sceKernelRegisterExitCallback(cb);
    sceKernelSleepThreadCB();
    return 0;
}

static void setup_callbacks(void) {
    SceUID thid = sceKernelCreateThread("NHPSP Callback", cb_thread,
                                        0x11, 0xFA0, PSP_THREAD_ATTR_USER, NULL);
    if (thid >= 0) sceKernelStartThread(thid, 0, NULL);
}

/* Lists the PSP's saved Wi-Fi profiles. One profile: use it. Several: let the
 * user pick. A failed connection goes back to the picker (or retries, if
 * there is only one). Returns 1 once we have an IP, 0 after showing an error
 * screen (caller waits for Triangle), -1 if the user already chose to quit. */
static const char *g_conn_name = "";
static void conn_progress(int state, long secs) {
    const char *what = state == 1 ? "Searching for network..." :
                       state == 2 ? "Joining network..." :
                       state == 3 ? "Getting IP address..." : "Connecting...";
    ui_connect_status(g_conn_name, what, net_signal_percent(), secs);
}

/* The "Connected" splash stays up for SPLASH_US. connect_wifi() only stamps the moment it was drawn;
 * main() does the CA bundle write, http_init() and the TLS warm-up inside that window and sleeps
 * whatever is left of it, so the splash lasts the same 1.2 s but the time is no longer dead. */
#define SPLASH_US 1200000u
static unsigned int g_connected_us;

static int connect_wifi(void) {
    static NetProfile profiles[NET_MAX_PROFILES];
    static char labels[NET_MAX_PROFILES][NET_NAME_MAX + 8];
    static const char *label_ptrs[NET_MAX_PROFILES];

    ui_message("NHPSP", "Starting network...");
    if (!net_start()) {
        char m[220];
        snprintf(m, sizeof(m), "Network failed to start.\n\n%s\n\n" SYM_TRIANGLE " quit", net_last_error());
        ui_message("NETWORK", m);
        return 0;
    }

    int n = net_list_profiles(profiles, NET_MAX_PROFILES);
    memprof_mark("wifi-profiles-enumerated");
    if (n <= 0) {
        ui_message("NETWORK", "No saved Wi-Fi connections.\n\nCreate one in Settings > Network Settings >\nInfrastructure Mode, then restart.\n\n" SYM_TRIANGLE " quit");
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        snprintf(labels[i], sizeof(labels[i]), "%d. %s", profiles[i].id, profiles[i].name);
        label_ptrs[i] = labels[i];
    }

    int idx = (n == 1) ? 0 : -1;
    for (;;) {
        if (idx < 0) {
            idx = ui_pick_list("WI-FI NETWORK", SYM_CROSS " Connect   Up/Down Move   " SYM_TRIANGLE " Quit", label_ptrs, n);
            if (idx < 0) return -1;
        }
        g_conn_name = profiles[idx].name;
        ui_connect_status(g_conn_name, "Connecting...", net_signal_percent(), 0);
        net_progress_cb = conn_progress;
        int connected = net_connect_profile(profiles[idx].id);
        net_progress_cb = NULL;
        if (connected) {
            memprof_mark("wifi-connected-ip-acquired");
            ui_connect_status(g_conn_name, "Connected", net_signal_percent(), 0);
            g_connected_us = sceKernelGetSystemTimeLow();   /* main() holds the splash for the rest of 1.2 s */
            return 1;
        }
        if (!g_running) return -1;

        char err[300];
        snprintf(err, sizeof(err), "Could not connect to\n%s\n\n%s\n\n%s", profiles[idx].name,
                 net_last_error(), n == 1 ? SYM_CROSS " retry   " SYM_TRIANGLE " quit" : SYM_CROSS " choose network   " SYM_TRIANGLE " quit");
        if (ui_error_choice(err) == PSP_CTRL_TRIANGLE) return -1;
        if (n > 1) idx = -1;
    }
}

static int write_ca_file(const char *name, const unsigned char *data, unsigned int len, int always) {
    struct stat st;
    if (!always && stat(nh_path(name), &st) == 0 && (unsigned int)st.st_size == len) return 1;
    FILE *cf = fopen(nh_path(name), "wb");
    if (!cf) return 0;
    size_t wrote = fwrite(data, 1, len, cf);
    fclose(cf);
    return wrote == len;
}

/* The small core store is what every connection loads, so it is always
 * rewritten. The 227 KB full bundle is only read on the rare fallback path
 * (see route.c), so it is written only when missing or a different size. */
static int write_ca_bundle(void) {
    nh_make_dirs();
    return write_ca_file("cacert_core.pem", nh_ca_core, nh_ca_core_len, 1) &&
           write_ca_file("cacert.pem", nh_ca_bundle, nh_ca_bundle_len, 0);
}

/* mode: 0 latest, 1 popular */
static int run_gallery_browser(const char *title, int mode){
    int page=1,selected=0;
    Gallery galleries[MAX_GALLERIES];int count=0;
    memset(galleries,0,sizeof(galleries));
    for(;;){
        ui_message("NHPSP",mode==1?"Loading popular galleries...":"Loading latest galleries...");
        Gallery next[MAX_GALLERIES];memset(next,0,sizeof(next));
        int next_count=mode==1?nh_fetch_popular(next,MAX_GALLERIES):nh_fetch_latest(page,next,MAX_GALLERIES);
        if(next_count<=0){
            char err[300];
            snprintf(err,sizeof(err),"%s failed.\n%s\n\nDetails: %s",title,nh_last_error(),nh_path("nhpsp.log"));
            if(!net_request_failure_choice(err)){nh_free_galleries(galleries,count);return 0;}
            continue;
        }
        nh_free_galleries(galleries,count);
        memcpy(galleries,next,sizeof(galleries));
        count=next_count;
        if(selected>=count)selected=count-1;

        for(;;){
            ui_home(galleries,count,selected,mode==1?0:page-1,title);
            int a=ui_poll();if(!a)continue;
            if(a&PSP_CTRL_TRIANGLE){nh_free_galleries(galleries,count);return 0;}
            if(a&PSP_CTRL_LTRIGGER){if(mode!=1&&page>1){page--;selected=0;break;}}
            else if(a&PSP_CTRL_RTRIGGER){if(mode!=1){page++;selected=0;break;}}
            else if(a&PSP_CTRL_LEFT){if((selected&1)==1)selected--;}
            else if(a&PSP_CTRL_RIGHT){if((selected&1)==0&&selected+1<count)selected++;}
            else if(a&PSP_CTRL_UP){if(selected>=2)selected-=2;}
            else if(a&PSP_CTRL_DOWN){if(selected+2<count)selected+=2;}
            else if(a&PSP_CTRL_SQUARE){fav_toggle_confirm(galleries[selected].id);}
            else if(a&PSP_CTRL_CROSS){ui_wait_buttons_released();reader_run(&galleries[selected]);}
        }
    }
}

/* Search results come in fixed-size API pages (25), but are shown as one continuous list, 4 at a
 * time. A screen can straddle two API pages (25 = 6 screens + 1 left over), so a lone trailing
 * result is never shown on a screen of its own. A two-slot cache (slot = API page parity) holds the
 * current page and its neighbour. Navigation is bounded by total / num_pages from the response, and
 * by the first short or empty page when the response carries no totals. */
#define SEARCH_UNBOUNDED 0x7fffffff

/* Results on API page p (cached; fetched on demand). 0 = past the end. *quit is set if the user
 * gave up after a failed request. */
static int search_get_page(const char *query,int p,Gallery cache[2][NH_SEARCH_MAX],int cache_page[2],int cache_n[2],
                           int *num_pages,int *per_page,int *total,int *quit){
    int slot=p&1;
    if(cache_page[slot]==p)return cache_n[slot];
    for(;;){
        int np=0,pp=0,tot=0,n;
        ui_message("NHPSP","Searching...");
        n=nh_fetch_search(query,p,cache[slot],NH_SEARCH_MAX,&np,&pp,&tot);
        if(n<0){
            char err[300];
            snprintf(err,sizeof(err),"Search failed.\n%s\n\nDetails: %s",nh_last_error(),nh_path("nhpsp.log"));
            if(!net_request_failure_choice(err)){*quit=1;return 0;}
            continue;
        }
        cache_page[slot]=p;cache_n[slot]=n;
        if(np>0)*num_pages=np;
        if(pp>0)*per_page=pp;
        if(tot>0)*total=tot;
        return n;
    }
}

static int run_search_browser(const char *query){
    static Gallery cache[2][NH_SEARCH_MAX];
    int cache_page[2]={0,0},cache_n[2]={0,0};
    Gallery shown[MAX_GALLERIES];
    int shown_count=0,screen=0,selected=0;
    int num_pages=0,per_page=0,total=0,limit=0,quit=0,n1;
    char title[160];
    memset(shown,0,sizeof(shown));
    n1=search_get_page(query,1,cache,cache_page,cache_n,&num_pages,&per_page,&total,&quit);
    if(quit)return 0;
    if(n1==0){
        char m[200];snprintf(m,sizeof(m),"No results for \"%.60s\".\n\n" SYM_TRIANGLE " back",query);
        ui_message("SEARCH",m);ui_wait_exit();
        return 0;
    }
    if(per_page<=0)per_page=n1;
    if(per_page>NH_SEARCH_MAX)per_page=NH_SEARCH_MAX;
    limit=total>0?total:(num_pages==1?n1:SEARCH_UNBOUNDED);   /* number of results; unbounded until known */
    for(;;){
        int start=screen*MAX_GALLERIES,want,i,has_next;
        nh_free_galleries(shown,shown_count);
        memset(shown,0,sizeof(shown));
        shown_count=0;
        want=limit-start;
        if(want>MAX_GALLERIES)want=MAX_GALLERIES;
        for(i=0;i<want;i++){
            int idx=start+i,p=idx/per_page+1,off=idx%per_page;
            int n=search_get_page(query,p,cache,cache_page,cache_n,&num_pages,&per_page,&total,&quit);
            if(quit)return 0;
            if(n<per_page){int lim=(p-1)*per_page+n;if(lim<limit)limit=lim;}   /* a short page is the last one */
            if(off>=n)break;
            memcpy(&shown[i],&cache[p&1][off],sizeof(Gallery));
            shown_count=i+1;
        }
        if(shown_count==0){
            if(screen>0){screen--;continue;}   /* ran past the end */
            return 0;
        }
        has_next=start+shown_count<limit;
        if(settings_load_thumbnails()) ui_message("NHPSP","Loading thumbnails...");
        nh_load_thumbs(shown,shown_count);
        if(selected>=shown_count)selected=shown_count-1;
        if(selected<0)selected=0;
        if(total>0)snprintf(title,sizeof(title),"SEARCH: %.80s (%d results)",query,total);
        else snprintf(title,sizeof(title),"SEARCH: %.100s",query);

        for(;;){
            ui_home(shown,shown_count,selected,screen,title);
            int a=ui_poll();if(!a)continue;
            if(a&PSP_CTRL_TRIANGLE){nh_free_galleries(shown,shown_count);return 0;}
            if(a&PSP_CTRL_LTRIGGER){
                if(screen>0){screen--;selected=0;break;}
            }
            else if(a&PSP_CTRL_RTRIGGER){
                if(has_next){screen++;selected=0;break;}
            }
            else if(a&PSP_CTRL_LEFT){if((selected&1)==1)selected--;}
            else if(a&PSP_CTRL_RIGHT){if((selected&1)==0&&selected+1<shown_count)selected++;}
            else if(a&PSP_CTRL_UP){if(selected>=2)selected-=2;}
            else if(a&PSP_CTRL_DOWN){if(selected+2<shown_count)selected+=2;}
            else if(a&PSP_CTRL_SQUARE){fav_toggle_confirm(shown[selected].id);}
            else if(a&PSP_CTRL_CROSS){ui_wait_buttons_released();reader_run(&shown[selected]);}
        }
    }
}

/* Favorites are just saved ids (favorites.txt); titles and covers are fetched
 * for the 4 on screen. Newest favorite first. Square removes the selected one. */
static int run_favorites_browser(void){
    Gallery shown[MAX_GALLERIES];
    memset(shown,0,sizeof(shown));
    int shown_count=0,page=1,selected=0;
    for(;;){
        int n=fav_count();
        if(n==0){
            nh_free_galleries(shown,shown_count);
            ui_message("FAVORITES","No favorites yet.\n\nPress " SYM_SQUARE " on any gallery to add it.\n\n" SYM_TRIANGLE " back");
            ui_wait_exit();return 0;
        }
        int pages=(n+MAX_GALLERIES-1)/MAX_GALLERIES;
        if(page>pages)page=pages;
        if(page<1)page=1;
        nh_free_galleries(shown,shown_count);
        memset(shown,0,sizeof(shown));
        shown_count=n-(page-1)*MAX_GALLERIES;
        if(shown_count>MAX_GALLERIES)shown_count=MAX_GALLERIES;
        for(int i=0;i<shown_count;i++){
            char m[64];snprintf(m,sizeof(m),"Loading favorite %d/%d...",i+1,shown_count);
            int fav_id=fav_get(n-1-((page-1)*MAX_GALLERIES+i));
            for(;;){
                ui_message("NHPSP",m);
                if(nh_fetch_favorite(fav_id,&shown[i]))break;
                char err[300];snprintf(err,sizeof(err),"Could not load favorite gallery %d.\n%s\n\nDetails: %s",fav_id,nh_last_error(),nh_path("nhpsp.log"));
                int action=net_request_failure_choice(err);
                if(action==0){nh_free_galleries(shown,shown_count);return 0;}
            }
        }
        if(selected>=shown_count)selected=shown_count-1;
        if(selected<0)selected=0;
        char title[48];snprintf(title,sizeof(title),"FAVORITES (%d)",n);
        for(;;){
            ui_home(shown,shown_count,selected,page-1,title);
            int a=ui_poll();if(!a)continue;
            if(a&PSP_CTRL_TRIANGLE){nh_free_galleries(shown,shown_count);return 0;}
            if(a&PSP_CTRL_LTRIGGER){if(page>1){page--;selected=0;break;}}
            else if(a&PSP_CTRL_RTRIGGER){if(page<pages){page++;selected=0;break;}}
            else if(a&PSP_CTRL_LEFT){if((selected&1)==1)selected--;}
            else if(a&PSP_CTRL_RIGHT){if((selected&1)==0&&selected+1<shown_count)selected++;}
            else if(a&PSP_CTRL_UP){if(selected>=2)selected-=2;}
            else if(a&PSP_CTRL_DOWN){if(selected+2<shown_count)selected+=2;}
            else if(a&PSP_CTRL_SQUARE){int before=fav_count();fav_toggle_confirm(shown[selected].id);if(fav_count()!=before)break;}   /* reload without it */
            else if(a&PSP_CTRL_CROSS){
                ui_wait_buttons_released();
                int before=fav_count();
                reader_run(&shown[selected]);
                if(fav_count()!=before)break;   /* changed in the detail page: reload */
            }
        }
    }
}

/* Search submenu: new query, one of the saved MRU queries, clear history. */
static void run_search_menu(void){
    char query[96];
    for(;;){
        const char *items[SEARCH_HISTORY_MAX + 3];
        char labels[SEARCH_HISTORY_MAX + 3][100];
        int hc=search_history_count();
        snprintf(labels[0],sizeof(labels[0]),"New search...");items[0]=labels[0];
        for(int i=0;i<hc;i++){
            snprintf(labels[i+1],sizeof(labels[0]),"%s",search_history_get(i));
            items[i+1]=labels[i+1];
        }
        int clear_idx=hc+1,back_idx=hc+2;
        snprintf(labels[clear_idx],sizeof(labels[0]),"Clear search history");items[clear_idx]=labels[clear_idx];
        snprintf(labels[back_idx],sizeof(labels[0]),"Back");items[back_idx]=labels[back_idx];
        int choice=ui_pick_list_at("SEARCH",SYM_CROSS " Select   Up/Down Move   " SYM_TRIANGLE " Back",items,hc+3,0);
        if(choice<0||choice==back_idx)return;
        if(choice==clear_idx){
            if(hc>0&&ui_error_choice("Clear all saved search queries?\n\n" SYM_CROSS " yes   " SYM_TRIANGLE " no")==PSP_CTRL_CROSS){
                search_history_clear();
            }
            continue;
        }
        if(choice==0){
            query[0]=0;
            if(!ui_text_input("SEARCH",query,sizeof(query))||!query[0])continue;
        }else{
            snprintf(query,sizeof(query),"%s",search_history_get(choice-1));
        }
        search_history_add(query);
        run_search_browser(query);
    }
}

/* Settings: connection, display, thumbnail memory, input method, and pinned IPs. */
static void run_settings(void){
    static const char *input_names[]={"Danzeff","Sony OSK"};
    char labels[10][96];const char *ptrs[10];
    int sel=0;
    for(;;){
        int im=settings_search_input();
        snprintf(labels[0],sizeof(labels[0]),"Always use fallback IPs: %s",settings_force_fallback()?"ON":"OFF");
        snprintf(labels[1],sizeof(labels[1]),"Logging: %s",settings_logging()?"ON":"OFF");
        snprintf(labels[2],sizeof(labels[2]),"Show free memory: %s",settings_show_free_memory()?"ON":"OFF");
        snprintf(labels[3],sizeof(labels[3]),"Tate mode (rotate PSP): %s",settings_tate_mode()?"ON":"OFF");
        snprintf(labels[4],sizeof(labels[4]),"Load gallery thumbnails: %s",settings_load_thumbnails()?"ON":"OFF");
        snprintf(labels[5],sizeof(labels[5]),"Keyboard: %s",input_names[im==1?1:0]);
        for(int i=0;i<3;i++)snprintf(labels[6+i],sizeof(labels[0]),"%s IP: %s",settings_host(i),settings_ip(i));
        snprintf(labels[9],sizeof(labels[9]),"Reset IPs to defaults");
        for(int i=0;i<10;i++)ptrs[i]=labels[i];
        int dir=0;
        sel=ui_pick_list_adjust("SETTINGS","Left/Right " SYM_CROSS " Change   Up/Down Move   " SYM_TRIANGLE " Back",ptrs,10,sel,&dir);
        if(sel<0)return;
        if(dir!=0&&sel>=6)continue;      /* IP rows and Reset need Cross: Left/Right must not edit them */
        if(sel==0)settings_set_force_fallback(!settings_force_fallback());
        else if(sel==1)settings_set_logging(!settings_logging());
        else if(sel==2)settings_set_show_free_memory(!settings_show_free_memory());
        else if(sel==3)settings_set_tate_mode(!settings_tate_mode());
        else if(sel==4)settings_set_load_thumbnails(!settings_load_thumbnails());
        else if(sel==5)settings_set_search_input(settings_search_input()==1?0:1);
        else if(sel>=6&&sel<=8){
            int h=sel-6;char ip[16];snprintf(ip,sizeof(ip),"%s",settings_ip(h));
            char title[48];snprintf(title,sizeof(title),"IP: %s",settings_host(h));
            while(ui_text_input(title,ip,sizeof(ip))){
                if(settings_set_ip(h,ip))break;
                if(ui_error_choice("Not a valid IPv4 address.\n\n" SYM_CROSS " edit   " SYM_TRIANGLE " cancel")!=PSP_CTRL_CROSS)break;
            }
        }
        else if(sel==9){
            if(ui_error_choice("Reset all three IPs to defaults?\n\n" SYM_CROSS " yes   " SYM_TRIANGLE " no")==PSP_CTRL_CROSS)settings_reset_ips();
        }
    }
}

static int normal_app(void) {
    for(;;){
        int choice=ui_main_menu();
        if(choice==0){run_gallery_browser("POPULAR GALLERIES",1);}
        else if(choice==1){run_gallery_browser("LATEST GALLERIES",0);}
        else if(choice==2){run_search_menu();}
        else if(choice==3){run_favorites_browser();}
        else if(choice==4){run_settings();}
        else return 0;
    }
}

int main(int argc, char **argv) {
    nh_paths_init(argc > 0 ? argv[0] : NULL);
    nh_diag_begin();            /* creates nhpsp.log (build stamp first); memprof logs into it */
    memprof_begin();
    memprof_mark("paths-initialized");
    memprof_mark("diagnostics-started");
    /* The ME is reset and taken over here, before the GU, Wi-Fi and the worker
     * threads exist (that is where every sample of the library initialises it). */
    me_start();      /* any failure here crashes the app on purpose (nh_fatal) */
    memprof_mark("me-started");
    setup_callbacks();
    memprof_mark("exit-callback-thread");
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    nh_memory_start();   /* measure the heap end now, while nothing else allocates */
    memprof_mark("memory-monitor-started");
    memprof_mark("before-ui-init");
    if (!ui_init()) { memprof_mark("ui-init-failed"); memprof_end(); sceKernelExitGame(); return 0; }
    memprof_mark("after-ui-init-font-and-framebuffers");
    nh_diag_mem("start");
    memprof_mark("before-wifi-startup");
    int wifi = connect_wifi();
    memprof_mark("after-wifi-startup");
    if (wifi != 1) {
        if (wifi == 0) ui_wait_exit();
        memprof_mark("wifi-startup-failed"); net_stop(); ui_shutdown(); memprof_end(); sceKernelExitGame(); return 0;
    }

    memprof_mark("before-ca-bundle-write");
    if (!write_ca_bundle()) {
        ui_message("TLS", "Could not write CA bundle to Memory Stick.\n\n" SYM_TRIANGLE " quit");
        ui_wait_exit(); ui_shutdown(); memprof_mark("ca-bundle-write-failed"); memprof_end(); sceKernelExitGame(); return 0;
    }
    memprof_mark("after-ca-bundle-write");
    if (!http_init()) {
        ui_message("HTTP", http_last_error());
        ui_wait_exit(); ui_shutdown(); memprof_mark("http-init-failed"); memprof_end(); sceKernelExitGame(); return 0;
    }

    memprof_mark("after-curl-global-and-easy-init");
    http_warmup_start();   /* runs in the background from here: during the splash and the idle menu */
    {
        unsigned int spent = sceKernelGetSystemTimeLow() - g_connected_us;
        if (spent < SPLASH_US) sceKernelDelayThread(SPLASH_US - spent);
    }
    nh_diag("APP network up, entering main menu");
    normal_app();

    memprof_mark("before-http-shutdown");
    http_shutdown();
    memprof_mark("after-http-shutdown");
    net_stop();
    memprof_mark("after-network-shutdown");
    image_shutdown();
    ui_shutdown();
    memprof_end();
    sceKernelExitGame();
    return 0;
}
