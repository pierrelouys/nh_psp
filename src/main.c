#include "app.h"

PSP_MODULE_INFO("NHPSP", 0, 2, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);

static volatile int g_running = 1;

static int exit_cb(int arg1, int arg2, void *common) {
    (void)arg1; (void)arg2; (void)common;
    g_running = 0;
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

static int net_connect(void) {
    if (sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON) < 0) return 0;
    if (sceUtilityLoadNetModule(PSP_NET_MODULE_INET) < 0) return 0;
    if (pspSdkInetInit() < 0) return 0;
    /* pspSdkInetInit initializes the PSP internet stack used by Apctl. */
    if (sceNetApctlConnect(1) < 0) return 0;

    int state = 0;
    for (int i=0; i<300; ++i) {
        if (sceNetApctlGetState(&state) < 0) return 0;
        if (state == 4) return 1;
        sceKernelDelayThread(100000);
        if (!g_running) return 0;
    }
    return 0;
}

static int write_ca_bundle(void) {
    sceIoMkdir("ms0:/PSP", 0777);
    sceIoMkdir("ms0:/PSP/GAME", 0777);
    sceIoMkdir("ms0:/PSP/GAME/NHPSP", 0777);
    sceIoMkdir(CACHE_DIR, 0777);
    FILE *cf = fopen("ms0:/PSP/GAME/NHPSP/cacert.pem", "wb");
    if (!cf) return 0;
    size_t wrote = fwrite(nh_ca_bundle, 1, nh_ca_bundle_len, cf);
    fclose(cf);
    return wrote == nh_ca_bundle_len;
}

static int normal_app(void) {
    int page=1,selected=0;Gallery galleries[MAX_GALLERIES];int count=0;
    for(;;){
        ui_message("NHPSP","Loading latest galleries...");
        Gallery next[MAX_GALLERIES]; memset(next,0,sizeof(next));
        int next_count=nh_fetch_latest(page,next,MAX_GALLERIES);
        if(next_count<=0){char err[300];snprintf(err,sizeof(err),"Latest galleries failed.\n%s\n\nDetails: ms0:/PSP/GAME/NHPSP/errors.log\n\nX retry   TRI exit",nh_last_error());int a=ui_error_choice(err);if(a==PSP_CTRL_TRIANGLE)return 0;continue;}
        nh_free_galleries(galleries,count);
        memcpy(galleries,next,sizeof(galleries));
        count=next_count;
        for(;;){
            ui_home(galleries,count,selected,page);int a=ui_poll();if(!a)continue;
            if(a&PSP_CTRL_TRIANGLE){nh_free_galleries(galleries,count);return 0;}
            if(a&PSP_CTRL_LTRIGGER){if(page>1){page--;selected=0;break;}}
            else if(a&PSP_CTRL_RTRIGGER){page++;selected=0;break;}
            else if(a&PSP_CTRL_LEFT){if((selected&1)==1)selected--;}
            else if(a&PSP_CTRL_RIGHT){if((selected&1)==0&&selected+1<count)selected++;}
            else if(a&PSP_CTRL_UP){if(selected>=2)selected-=2;}
            else if(a&PSP_CTRL_DOWN){if(selected+2<count)selected+=2;}
            else if(a&PSP_CTRL_CROSS){ui_wait_buttons_released();reader_run(&galleries[selected]);}
            else if(a&PSP_CTRL_SQUARE){int id=ui_gallery_number(0);if(id>0){Gallery direct;memset(&direct,0,sizeof(direct));direct.id=id;snprintf(direct.title,sizeof(direct.title),"Gallery %d",id);reader_run(&direct);}ui_wait_buttons_released();}
        }
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    setup_callbacks();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    if (!ui_init()) { sceKernelExitGame(); return 0; }
    ui_message("NHPSP", "Connecting Wi-Fi profile 1...");
    if (!net_connect()) {
        ui_message("NETWORK", "Wi-Fi connection failed.\n\nConfigure PSP network profile 1.\n\nTriangle = quit");
        ui_wait_exit(); ui_shutdown(); sceKernelExitGame(); return 0;
    }

    if (!write_ca_bundle()) {
        ui_message("TLS", "Could not write CA bundle to Memory Stick.\n\nTriangle = quit");
        ui_wait_exit(); ui_shutdown(); sceKernelExitGame(); return 0;
    }
    if (!http_init()) {
        ui_message("HTTP", http_last_error());
        ui_wait_exit(); ui_shutdown(); sceKernelExitGame(); return 0;
    }

    /* Diagnostic build: gallery 4220912, page 7. The extension is still
       taken from the live API metadata; no image type is hardcoded. */
    reader_full_test(4220912, 6);

    normal_app();

    http_shutdown();
    sceNetApctlTerm();
    pspSdkInetTerm();
    ui_shutdown();
    sceKernelExitGame();
    return 0;
}
