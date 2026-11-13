/* Wi-Fi: enumerate saved PSP network profiles and connect to one.
 *
 * Profiles are the entries under Settings > Network Settings > Infrastructure
 * Mode. Slot numbers are 1-based and are the same ids sceNetApctlConnect()
 * takes. sceUtilityCheckNetParam() returns 0 for slots that hold a config. */
#include "app.h"
#include "memprof.h"

static char g_err[128] = "";

const char *net_last_error(void) { return g_err; }

static void set_err(const char *what, int code) {
    snprintf(g_err, sizeof(g_err), "%s (0x%08X)", what, (unsigned)code);
}

int net_start(void) {
    int r;
    memprof_mark("net-start-enter");
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON)) < 0) { set_err("Load net common failed", r); return 0; }
    memprof_mark("psp-net-common-loaded");
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_INET)) < 0)   { set_err("Load net inet failed", r); return 0; }
    memprof_mark("psp-net-inet-loaded");
    if ((r = pspSdkInetInit()) < 0)                               { set_err("Network init failed", r); return 0; }
    memprof_mark("psp-inet-initialized");
    return 1;
}

int net_list_profiles(NetProfile *out, int max) {
    int n = 0;
    for (int id = 1; id <= NET_MAX_PROFILES && n < max; ++id) {
        if (sceUtilityCheckNetParam(id) != 0) continue;
        netData d;
        memset(&d, 0, sizeof(d));
        out[n].id = id;
        out[n].name[0] = 0;
        if (sceUtilityGetNetParam(id, PSP_NETPARAM_NAME, &d) >= 0) {
            d.asString[sizeof(d.asString) - 1] = 0;
            snprintf(out[n].name, sizeof(out[n].name), "%s", (const char *)d.asString);
        }
        if (!out[n].name[0]) snprintf(out[n].name, sizeof(out[n].name), "Profile %d", id);
        ++n;
    }
    return n;
}

void (*net_progress_cb)(int state, long secs) = NULL;

int net_connect_profile(int id) {
    int r, state = 0;
    /* Safe to call when not connected; needed when retrying another profile. */
    sceNetApctlDisconnect();
    unsigned int t0 = nh_ms(), last_change = t0;
    int prev = -1;
    nh_diag("WIFI connect profile=%d begin signal=%d%%", id, net_signal_percent());
    if ((r = sceNetApctlConnect(id)) < 0) { set_err("Connect request failed", r); nh_diag("WIFI connect request failed 0x%08X", (unsigned)r); return 0; }

    for (int i = 0; i < 300; ++i) {            /* 30 s */
        if (!g_running) { snprintf(g_err, sizeof(g_err), "Cancelled"); return 0; }
        if ((r = sceNetApctlGetState(&state)) < 0) { set_err("Apctl state read failed", r); return 0; }
        if (state != prev) { nh_diag("WIFI state %d -> %d after %ums (previous state lasted %ums) signal=%d%%", prev, state, nh_ms() - t0, nh_ms() - last_change, net_signal_percent()); prev = state; last_change = nh_ms(); }
        if (state == 4) { nh_diag("WIFI got IP after %ums signal=%d%%", nh_ms() - t0, net_signal_percent()); return 1; }   /* got IP */
        if (net_progress_cb) net_progress_cb(state, i / 10);
        sceKernelDelayThread(100000);
    }
    sceNetApctlDisconnect();
    nh_diag("WIFI timed out after %ums stuck in state %d", nh_ms() - t0, state);
    snprintf(g_err, sizeof(g_err), "Timed out waiting for an IP address");
    return 0;
}

void net_stop(void) {
    sceNetApctlDisconnect();
    sceNetApctlTerm();
    pspSdkInetTerm();
}

/* Current Wi-Fi signal strength in percent. One cheap syscall, cached for a
 * second so callers can poll it every frame. */
int net_signal_percent(void) {
    static unsigned int last_ms;
    static int cached = -1, have;
    unsigned int now = (unsigned int)(sceKernelGetSystemTimeLow() / 1000u);
    if (have && now - last_ms < 1000u) return cached;
    union SceNetApctlInfo info;
    memset(&info, 0, sizeof(info));
    int r = sceNetApctlGetInfo(PSP_NET_APCTL_INFO_STRENGTH, &info);
    cached = (r >= 0) ? (int)info.strength : -1;
    if (cached > 100) cached = 100;
    last_ms = now;
    have = 1;
    return cached;
}
