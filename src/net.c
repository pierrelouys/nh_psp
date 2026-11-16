/* Wi-Fi: enumerate saved PSP network profiles and connect to one.
 *
 * Profiles are the entries under Settings > Network Settings > Infrastructure
 * Mode. Slot numbers are 1-based and are the same ids sceNetApctlConnect()
 * takes. sceUtilityCheckNetParam() returns 0 for slots that hold a config. */
#include "app.h"
#include "memprof.h"

static char g_err[128] = "";
static int g_last_profile_id = 0;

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
static int g_cancelable;     /* Triangle aborts the Wi-Fi join (reconnect only, not the startup screen) */

int net_connect_profile(int id) {
    int r, state = 0;
    unsigned int t0, last_change;
    int prev = -1;
    if (id > 0) g_last_profile_id = id;
    /* A weak-link drop can leave the APCTL state reporting an existing
     * association even though TCP traffic is dead. Force a disconnect and
     * wait for state 0 before requesting a fresh association and IP lease. */
    sceNetApctlDisconnect();
    for (int i = 0; i < 50; ++i) {
        r = sceNetApctlGetState(&state);
        if (r < 0) {
            set_err("Could not read Wi-Fi state while disconnecting", r);
            nh_diag("WIFI disconnect state read failed rc=0x%08X", (unsigned)r);
            return 0;
        }
        if (state == 0) break;
        if (net_progress_cb) net_progress_cb(0, i / 10);
        sceKernelDelayThread(100000);
    }
    if (state != 0) {
        snprintf(g_err, sizeof(g_err), "Timed out waiting for Wi-Fi to disconnect before reconnecting");
        nh_diag("WIFI disconnect wait timed out state=%d", state);
        return 0;
    }
    t0 = nh_ms();
    last_change = t0;
    nh_diag("WIFI connect profile=%d begin signal=%d%%", id, net_signal_percent());
    if ((r = sceNetApctlConnect(id)) < 0) { set_err("Connect request failed", r); nh_diag("WIFI connect request failed 0x%08X", (unsigned)r); return 0; }

    for (int i = 0; i < 300; ++i) {            /* 30 s */
        if (!g_running) { snprintf(g_err, sizeof(g_err), "Cancelled"); return 0; }
        if (g_cancelable && http_cancel_poll()) {
            sceNetApctlDisconnect();
            nh_diag("WIFI connect cancelled by user in state %d", state);
            snprintf(g_err, sizeof(g_err), "Cancelled");
            return 0;
        }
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

/* Logged on every black-holed request, so nhpsp.log shows what the PSP itself
 * believed at that moment (association, lease, gateway). */
void net_log_state(const char *why) {
    int st = -1, r;
    union SceNetApctlInfo ip, gw;
    memset(&ip, 0, sizeof(ip));
    memset(&gw, 0, sizeof(gw));
    r = sceNetApctlGetState(&st);
    nh_diag("NETSTATE %s: apctl_state=%d (rc=0x%08X) ip=%s gateway=%s signal=%d%%",
            why ? why : "", st, (unsigned)r,
            sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &ip) >= 0 ? ip.ip : "?",
            sceNetApctlGetInfo(PSP_NET_APCTL_INFO_GATEWAY, &gw) >= 0 ? gw.gateway : "?",
            net_signal_percent());
}

/* Reconnecting Wi-Fi only cycles the access-point association (apctl). It never
 * touched the PSP's inet stack, so any socket/pool state wedged in there
 * survived every "Reconnect Wi-Fi" (the run in psplink/nhpsp.log: association
 * and IP fine, every TCP connect to every host still times out). Tear the
 * whole stack down and bring it back up. Main thread only, and only while no
 * download worker is running (all callers are after the workers are joined). */
int net_full_reset(void) {
    int r, state = 0;
    nh_diag("NETRESET begin: Apctl down, sceNet* term, sceNet* init");
    http_drop_connections();   /* close kept-alive sockets while the stack that owns them still exists */
    net_log_state("before reset");
    sceNetApctlDisconnect();
    for (int i = 0; i < 30; ++i) {
        if (sceNetApctlGetState(&state) < 0 || state == 0) break;
        sceKernelDelayThread(100000);
    }
    pspSdkInetTerm();
    sceKernelDelayThread(500000);
    if ((r = pspSdkInetInit()) < 0) {
        set_err("Network re-init failed", r);
        nh_diag("NETRESET FAILED: pspSdkInetInit rc=0x%08X", (unsigned)r);
        return 0;
    }
    route_reset_session();
    nh_diag("NETRESET done");
    return 1;
}

int net_reconnect_last_profile(void) {
    if (g_last_profile_id <= 0) { snprintf(g_err,sizeof(g_err),"No previously selected Wi-Fi profile"); return 0; }
    if (!net_full_reset()) return 0;
    return net_connect_profile(g_last_profile_id);
}

/* Shared handler for failed API, image, and favorite requests. Reconnect is
 * deliberately a distinct third menu choice: it forces an AP disconnect and
 * a fresh association/IP acquisition even when the PSP's status page still
 * reports that it is online. A failed reconnect returns to the same menu
 * instead of silently retrying the HTTP request over a dead route. */
static void reconnect_progress(int state, long secs) {
    const char *what = state == 1 ? "Searching for network..." :
                       state == 2 ? "Joining network..." :
                       state == 3 ? "Getting IP address..." : "Reconnecting...";
    ui_connect_status("Saved Wi-Fi profile", what, net_signal_percent(), secs);
}

int net_request_failure_choice(const char *message) {
    char current[384];
    if (message) snprintf(current, sizeof(current), "%s", message);
    else snprintf(current, sizeof(current), "The network request failed.");

    /* Triangle on the loading screen: the user already chose; no menu. */
    if (http_cancelled()) { nh_diag("CANCEL request cancelled by user; going back without the failure menu"); return 0; }

    for (;;) {
        int choice;
        if (!g_running) return 0;
        choice = ui_network_error_choice(current);
        if (choice == 0) return 0; /* Back */
        if (choice == 1) { http_cancel_reset(); return 1; } /* Retry request */

        ui_message("WI-FI", "Reconnecting to the saved Wi-Fi profile...");
        {
            void (*previous_progress)(int, long) = net_progress_cb;
            int connected;
            net_progress_cb = reconnect_progress;
            g_cancelable = 1;
            connected = net_reconnect_last_profile();
            g_cancelable = 0;
            net_progress_cb = previous_progress;
            if (connected) {
                ui_message("WI-FI", "Wi-Fi reconnected. Retrying the request...");   /* also clears any cancel */
                return 1;
            }
            http_cancel_reset();     /* a cancelled reconnect returns to this menu, not to Back */
        }
        {
            char failed[384];
            snprintf(failed, sizeof(failed),
                     "Reconnect failed.\n%s\n\nOriginal request: %.150s\n\nChoose Retry, Back, or Reconnect Wi-Fi again.",
                     net_last_error(), message ? message : "network request");
            snprintf(current, sizeof(current), "%s", failed);
        }
    }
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
