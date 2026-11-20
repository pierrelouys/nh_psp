/* Resilient endpoint selection for the three nhentai hosts.
 *
 * Two independent problems, both solved without adding time to the normal path:
 *
 *  1. WHERE to connect (IP).  The IP is only a routing hint: TLS still
 *     verifies the real hostname, so a wrong IP can only fail, never mislead.
 *     Candidates are tried best-first:
 *       a. last IP that completed a verified request (netstate.txt, learned)
 *       b. the user / built-in pinned IP (settings.c)
 *       c. fresh IPs from DNS-over-HTTPS (only when a and b are unreachable)
 *       d. the PSP's own DNS (last resort: in blocked countries it returns a
 *          block-page server, which is what cost 7.7 s per session before)
 *     Before the first request to a host in a session, a candidate gets a
 *     TCP-connect probe (~1 RTT, ~40 ms) so a dead IP costs ~2.5 s, not 15 s.
 *
 *  2. WHO to trust (CA store).  Parsing the 152-cert / 227 KB bundle is done
 *     by libcurl on EVERY connection and is the dominant constant cost, so the
 *     default store is a 13-root "core" (ca_core.c).  If a chain is rejected as
 *     untrusted, that one request is retried with the full bundle, and the host
 *     is then remembered as needing the full store.  Verification is never
 *     disabled.
 *
 * Threading: route_iter_begin/next may run on the thumbnail worker threads
 * (can_doh == 0, silent).  nh_diag(), DoH and file writes are main-thread only. */
#include "app.h"

#define NH_HOSTS   3
#define DOH_MAX    4
#define PROBE_MS   2500L

static char g_good[NH_HOSTS][16];            /* last verified IP, "" if unknown */
static char g_doh[NH_HOSTS][DOH_MAX][16];
static unsigned char g_doh_n[NH_HOSTS];
static unsigned char g_doh_done[NH_HOSTS];
static volatile unsigned char g_sess_ok[NH_HOSTS];   /* verified request seen this session */
static char g_probed[NH_HOSTS][16];                   /* IP a main-thread probe found reachable this session */
static volatile unsigned char g_full[NH_HOSTS];      /* host needs the full CA store */
static volatile int g_dirty;
static char g_ca_core[256], g_ca_full[256];

static const char *const k_prefix[NH_HOSTS] = {
    "https://nhentai.net/", "https://i.nhentai.net/", "https://t.nhentai.net/"
};

int route_host_index(const char *url) {
    if (!url) return -1;
    for (int i = 0; i < NH_HOSTS; i++)
        if (strstr(url, k_prefix[i]) == url) return i;
    return -1;
}

const char *route_ca_path(int full) { return full ? g_ca_full : g_ca_core; }

const char *route_peek_ip(int h) {
    if (h < 0 || h >= NH_HOSTS) return NULL;
    return g_good[h][0] ? g_good[h] : settings_ip(h);
}

/* ---- persisted state: netstate.txt ---------------------------------------- */
static void state_load(void) {
    FILE *fp = fopen(nh_path("netstate.txt"), "rb");
    char line[64];
    unsigned core = 0;
    unsigned char full[NH_HOSTS] = {0};
    if (!fp) return;
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "core=", 5)) core = (unsigned)strtoul(line + 5, NULL, 10);
        else if (!strncmp(line, "good", 4) && line[4] >= '0' && line[4] < '0' + NH_HOSTS && line[5] == '=') {
            if (settings_valid_ip(line + 6)) snprintf(g_good[line[4] - '0'], sizeof(g_good[0]), "%s", line + 6);
        } else if (!strncmp(line, "full", 4) && line[4] >= '0' && line[4] < '0' + NH_HOSTS && line[5] == '=') {
            full[line[4] - '0'] = (line[6] == '1');
        }
    }
    fclose(fp);
    /* "needs full store" flags only mean something for the core set they were
     * learned against; a new build with a different core starts clean. */
    if (core == nh_ca_core_len)
        for (int i = 0; i < NH_HOSTS; i++) g_full[i] = full[i];
}

static void state_save(void) {
    FILE *fp = fopen(nh_path("netstate.txt"), "wb");
    if (!fp) return;
    fprintf(fp, "core=%u\n", nh_ca_core_len);
    for (int i = 0; i < NH_HOSTS; i++) {
        if (g_good[i][0]) fprintf(fp, "good%d=%s\n", i, g_good[i]);
        fprintf(fp, "full%d=%d\n", i, g_full[i] ? 1 : 0);
    }
    fclose(fp);
}

void route_init(void) {
    FILE *uf;
    snprintf(g_ca_core, sizeof(g_ca_core), "%s", nh_path("cacert_core.pem"));
    /* Dropping a fresh cacert.pem next to the app as cacert_user.pem replaces
     * the embedded full bundle without a rebuild. */
    uf = fopen(nh_path("cacert_user.pem"), "rb");
    if (uf) { fclose(uf); snprintf(g_ca_full, sizeof(g_ca_full), "%s", nh_path("cacert_user.pem")); }
    else snprintf(g_ca_full, sizeof(g_ca_full), "%s", nh_path("cacert.pem"));
    state_load();
    nh_diag("ROUTE init good=[%s %s %s] full_store=[%d %d %d] core_certs_bytes=%u ca_full=%s",
            g_good[0], g_good[1], g_good[2], g_full[0], g_full[1], g_full[2], nh_ca_core_len, g_ca_full);
}

void route_flush(void) {            /* main thread only */
    if (!g_dirty) return;
    g_dirty = 0;
    state_save();
}

/* ---- TCP reachability probe (libcurl, no raw sockets) ---------------------- */
static int route_probe(const char *ip, long ms) {
    CURL *c = curl_easy_init();
    char url[40];
    CURLcode rc;
    if (!c) return 1;                         /* cannot probe: let the real request decide */
    snprintf(url, sizeof(url), "http://%s:443/", ip);   /* http:// => TCP only, no TLS */
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, ms);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);                       /* Triangle can abort the probe; */
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, http_cancel_xferinfo_flag); /* flag only: may run on a worker */
    rc = curl_easy_perform(c);
    curl_easy_cleanup(c);
    return rc == CURLE_OK;
}

/* ---- DNS-over-HTTPS (main thread only) -------------------------------------- */
static char g_doh_buf[6144];
static size_t g_doh_len;

static size_t doh_write(void *ptr, size_t size, size_t nmemb, void *ud) {
    size_t n = size * nmemb;
    (void)ud;
    if (g_doh_len < sizeof(g_doh_buf) - 1) {
        size_t room = sizeof(g_doh_buf) - 1 - g_doh_len;
        size_t take = n < room ? n : room;
        memcpy(g_doh_buf + g_doh_len, ptr, take);
        g_doh_len += take;
        g_doh_buf[g_doh_len] = 0;
    }
    return n;                                 /* never fail the transfer on a long answer */
}

/* Collect A-record addresses from a dns-json answer: every "data":"x.x.x.x".
 * CNAME targets and AAAA addresses are not valid dotted quads and are skipped. */
static int parse_doh(const char *json, char out[][16], int max) {
    int n = 0;
    const char *p = json;
    while (n < max && (p = strstr(p, "\"data\":\"")) != NULL) {
        const char *q;
        char ip[16];
        int dup = 0;
        p += 8;
        q = strchr(p, '"');
        if (!q) break;
        if (q - p < 7 || q - p > 15) { p = q; continue; }
        memcpy(ip, p, (size_t)(q - p));
        ip[q - p] = 0;
        p = q;
        if (!settings_valid_ip(ip) || !strncmp(ip, "0.", 2) || !strncmp(ip, "127.", 4)) continue;
        for (int i = 0; i < n; i++) if (!strcmp(out[i], ip)) dup = 1;
        if (!dup) snprintf(out[n++], 16, "%s", ip);
    }
    return n;
}

static void doh_fill(int h) {
    static const char *const ep[2] = {
        "https://1.1.1.1/dns-query?name=%s&type=A",
        "https://8.8.8.8/resolve?name=%s&type=A"
    };
    unsigned int t0 = nh_ms();
    g_doh_done[h] = 1;
    g_doh_n[h] = 0;
    for (int e = 0; e < 2 && !g_doh_n[h] && !http_cancelled(); e++) {
        for (int full = 0; full < 2; full++) {
            CURL *c;
            if (http_cancelled()) break;
            c = curl_easy_init();
            struct curl_slist *hdr;
            char url[96];
            long code = 0;
            CURLcode rc;
            if (!c) break;
            snprintf(url, sizeof(url), ep[e], settings_host(h));
            hdr = curl_slist_append(NULL, "Accept: application/dns-json");
            g_doh_len = 0;
            g_doh_buf[0] = 0;
            curl_easy_setopt(c, CURLOPT_URL, url);
            curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
            curl_easy_setopt(c, CURLOPT_USERAGENT, "NHPSP/0.3 (PlayStation Portable homebrew)");
            curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 6L);
            curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
            curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
            curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
            curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(c, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
            curl_easy_setopt(c, CURLOPT_CAPATH, NULL);
            curl_easy_setopt(c, CURLOPT_CAINFO, route_ca_path(full));
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, doh_write);
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, http_cancel_xferinfo_main);   /* DoH is main-thread only */
            rc = curl_easy_perform(c);
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
            curl_easy_cleanup(c);
            curl_slist_free_all(hdr);
            if (rc == CURLE_OK && code == 200) {
                g_doh_n[h] = (unsigned char)parse_doh(g_doh_buf, g_doh[h], DOH_MAX);
                break;
            }
            if (rc != CURLE_PEER_FAILED_VERIFICATION) break;   /* only a trust miss merits the full store */
        }
    }
    nh_diag("ROUTE doh host=%s -> %d address(es)%s%s in %ums", settings_host(h), g_doh_n[h],
            g_doh_n[h] ? " first=" : "", g_doh_n[h] ? g_doh[h][0] : "", nh_ms() - t0);
}

/* ---- candidate iteration ---------------------------------------------------- */
void route_iter_begin(RouteIter *it, int h, int main_thread) {
    memset(it, 0, sizeof(*it));
    it->h = h;
    it->main_thread = main_thread;
}

int route_iter_next(RouteIter *it, Route *out) {
    int h = it->h;
    memset(out, 0, sizeof(*out));
    if (http_cancelled()) return 0;          /* user cancelled: stop trying routes */
    if (h < 0 || h >= NH_HOSTS) {            /* not an nhentai host: PSP DNS, full trust */
        if (it->stage++) return 0;
        out->system_dns = 1;
        out->full_trust = 1;
        return 1;
    }
    for (;;) {
        const char *ip = NULL;
        switch (it->stage) {
        case 0: ip = g_good[h]; it->stage = 1; break;
        case 1: ip = settings_ip(h); it->stage = 2; break;
        case 2:
            if (it->k == 0 && !g_doh_done[h] && it->main_thread) doh_fill(h);
            if (it->k < g_doh_n[h]) ip = g_doh[h][it->k++];
            else { it->stage = 3; continue; }
            break;
        case 3:
            it->stage = 4;
            if (settings_force_fallback()) continue;      /* user asked for pinned IPs only */
            out->system_dns = 1;
            out->full_trust = g_full[h];
            return 1;
        default:
            return 0;
        }
        if (!ip || !ip[0]) continue;
        {
            int seen = 0;
            for (int i = 0; i < it->ntried; i++) if (!strcmp(it->tried[i], ip)) seen = 1;
            if (seen || it->ntried >= ROUTE_MAX_TRIED) continue;
            snprintf(it->tried[it->ntried++], sizeof(it->tried[0]), "%s", ip);
        }
        /* A probe is skipped when this session already proved the host (g_sess_ok) or when the main
         * thread probed this very IP (g_probed). Workers and the warm-up thread used to repeat the
         * probe while the network was busy; a probe that missed its 2.5 s window dropped the warm-up
         * to the PSP's DNS, which fails inside a thread (i.nhentai.net: curl=6, wall=2542 ms). */
        if (!g_sess_ok[h] && strcmp(g_probed[h], ip) != 0) {
            unsigned int t0 = nh_ms();
            int up = route_probe(ip, PROBE_MS);
            if (it->main_thread) {
                nh_diag("ROUTE probe host=%s ip=%s %s in %ums", settings_host(h), ip,
                        up ? "reachable" : "UNREACHABLE", nh_ms() - t0);
                if (up) snprintf(g_probed[h], sizeof(g_probed[h]), "%s", ip);   /* main thread only writes */
            }
            if (!up) continue;
        }
        snprintf(out->ip, sizeof(out->ip), "%s", ip);
        out->full_trust = g_full[h];
        return 1;
    }
}

/* Called after every attempt. A verified success teaches the cache. */
void route_report(int h, const Route *r, int ok) {
    if (h < 0 || h >= NH_HOSTS) return;
    if (!ok) { g_probed[h][0] = 0; return; }   /* a failed attempt: probe this host again next time */
    if (r->ip[0] && settings_valid_ip(r->ip) && strcmp(g_good[h], r->ip)) {
        snprintf(g_good[h], sizeof(g_good[h]), "%s", r->ip);
        g_dirty = 1;
    }
    if (r->full_trust && !g_full[h]) { g_full[h] = 1; g_dirty = 1; }
    g_sess_ok[h] = 1;
}

/* After net_full_reset(): the old reachability verdicts and the (possibly empty)
 * DoH answers were learned on a stack that no longer exists. Probe again. */
void route_reset_session(void) {
    for (int i = 0; i < NH_HOSTS; i++) { g_sess_ok[i] = 0; g_probed[i][0] = 0; g_doh_done[i] = 0; g_doh_n[i] = 0; }
}

/* Main thread, before a batch of worker threads: settle DoH / reachability
 * once so the workers (which must stay silent) find a working candidate. */
void route_prepare(int h) {
    RouteIter it;
    Route r;
    if (h < 0 || h >= NH_HOSTS || g_sess_ok[h]) return;
    route_iter_begin(&it, h, 1);
    (void)route_iter_next(&it, &r);
}
