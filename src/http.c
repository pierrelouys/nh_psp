#include "app.h"
#include "memprof.h"
#include "http.h"
#include <time.h>
#include <sys/stat.h>

static CURL *g_curl;
static char g_ca_path[256];
static char g_error[256];
static size_t g_last_download_bytes;
static double g_last_download_seconds;
static double g_current_download_kbps;
static size_t g_current_bytes;
static unsigned int g_speed_last_ms;
static size_t g_speed_last_bytes;
static unsigned int g_chunks, g_maxgap_ms, g_last_chunk_ms, g_first_chunk_ms;

typedef struct {
    FILE *fp;
    size_t bytes;
    size_t max_bytes;
} FileSink;

static size_t write_file(void *ptr, size_t size, size_t nmemb, void *userdata) {
    FileSink *sink = (FileSink *)userdata;
    size_t n = size * nmemb;
    if (n > sink->max_bytes || sink->bytes > sink->max_bytes - n) return 0;
    if (fwrite(ptr, 1, n, sink->fp) != n) return 0;
    sink->bytes += n;
    return n;
}


typedef struct {
    unsigned char *data;
    size_t bytes;
    size_t cap;
    size_t max_bytes;
    int overflow;          /* the response exceeded max_bytes */
} MemSink;

static size_t write_mem(void *ptr, size_t size, size_t nmemb, void *userdata) {
    MemSink *sink = (MemSink *)userdata;
    size_t n = size * nmemb;
    if (n > sink->max_bytes || sink->bytes > sink->max_bytes - n) { sink->overflow = 1; return 0; }
    if (sink->bytes + n > sink->cap) {
        size_t next = sink->cap ? sink->cap : 16384;
        while (next < sink->bytes + n) {
            if (next > sink->max_bytes / 2) { next = sink->max_bytes; break; }
            next *= 2;
        }
        unsigned char *p = (unsigned char *)realloc(sink->data, next);
        if (!p) return 0;
        sink->data = p; sink->cap = next;
    }
    memcpy(sink->data + sink->bytes, ptr, n);
    sink->bytes += n;
    {
        unsigned int now = (unsigned int)(sceKernelGetSystemTimeLow() / 1000u);
        if (g_chunks == 0) g_first_chunk_ms = now;
        else if (now - g_last_chunk_ms > g_maxgap_ms) g_maxgap_ms = now - g_last_chunk_ms;
        g_last_chunk_ms = now; g_chunks++;
        if (!g_speed_last_ms) { g_speed_last_ms = now; g_speed_last_bytes = sink->bytes; }
        else {
            unsigned int dt = now - g_speed_last_ms;
            if (dt >= 100) {
                g_current_download_kbps = ((double)(sink->bytes - g_speed_last_bytes) / 1024.0) / ((double)dt / 1000.0);
                g_speed_last_ms = now;
                g_speed_last_bytes = sink->bytes;
            }
        }
        g_current_bytes = sink->bytes;
    }
    return n;
}

static void set_error(const char *s) {
    strncpy(g_error, s ? s : "unknown error", sizeof(g_error)-1);
    g_error[sizeof(g_error)-1] = 0;
}

/* ---- per-connection resource instrumentation ---------------------------------
 * The PSP inet stack has no visible error when it runs out of something: connect()
 * just never completes. These counters, logged with the net pool statistics, show
 * which resource is draining before that happens (see NETPOOL lines in nhpsp.log). */
volatile unsigned g_net_sockets_made;   /* sockets libcurl created since the stack was (re)initialised */
volatile int g_net_max_fd;              /* highest socket descriptor handed out since then */
static int sockopt_cb(void *clientp, curl_socket_t fd, curlsocktype purpose) {
    (void)clientp; (void)purpose;
    g_net_sockets_made++;
    if ((int)fd > g_net_max_fd) g_net_max_fd = (int)fd;
    return CURL_SOCKOPT_OK;
}
typedef struct { int pool; int maximum; int free; } NhNetMallocStat;
/* asm label: no clash with whatever pspnet.h declares; weak: links even if absent */
extern int nh_net_malloc_stat(NhNetMallocStat *st) __asm__("sceNetGetMallocStat") __attribute__((weak));
static void log_net_pool(const char *why) {
    NhNetMallocStat st; int rc = -1;
    memset(&st, 0, sizeof(st));
    if (nh_net_malloc_stat) rc = nh_net_malloc_stat(&st);
    nh_diag("NETPOOL %s: pool=%d lowest_free_ever=%d free_now=%d (rc=%d) sockets_made=%u max_fd=%d", why,
            st.pool, st.maximum, st.free, rc, g_net_sockets_made, g_net_max_fd);
}

/* Persistent easy handles for the thumbnail workers (one per slot). Keeping a
 * handle alive keeps its TLS session cache and its open keep-alive connection, so
 * a batch no longer opens and tears down a TCP+TLS connection per image. */
#define WORKER_SLOTS 8
static CURL *g_worker_curl[WORKER_SLOTS];

/* ---- Shared TLS session cache ------------------------------------------------
 * Every easy handle (main, thumbnail workers, warm-up) is attached to one CURLSH that shares only
 * the TLS session cache. A full handshake costs ~1.3 s of main-CPU public-key work; a resumed one
 * does none, so once any handle has completed a handshake with a host, the others pay only the
 * short resumed handshake, including parallel workers that open their own connections. The share
 * keeps no connections and no DNS data, so each handle still owns its sockets. */
static CURLSH *g_share;
static SceUID g_share_sema = -1;
static volatile SceUID g_share_owner;
static int g_share_depth;

static void share_lock_cb(CURL *h, curl_lock_data d, curl_lock_access a, void *u) {
    SceUID me = sceKernelGetThreadId();
    (void)h; (void)d; (void)a; (void)u;
    if (g_share_owner == me) { g_share_depth++; return; }   /* recursive: same thread already holds it */
    sceKernelWaitSema(g_share_sema, 1, NULL);
    g_share_owner = me;
    g_share_depth = 1;
}
static void share_unlock_cb(CURL *h, curl_lock_data d, void *u) {
    (void)h; (void)d; (void)u;
    if (--g_share_depth > 0) return;
    g_share_depth = 0;
    g_share_owner = 0;
    sceKernelSignalSema(g_share_sema, 1);
}
/* Call after curl_easy_init() and again after every curl_easy_reset(). */
static void attach_share(CURL *easy) {
    if (g_share && easy) curl_easy_setopt(easy, CURLOPT_SHARE, g_share);
}
static void share_init(void) {
    g_share = NULL;
    g_share_sema = sceKernelCreateSema("nh_tls_share", 0, 1, 1, NULL);
    if (g_share_sema < 0) return;
    g_share = curl_share_init();
    if (g_share &&
        (curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, share_lock_cb) != CURLSHE_OK ||
         curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, share_unlock_cb) != CURLSHE_OK ||
         curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION) != CURLSHE_OK)) {
        curl_share_cleanup(g_share);
        g_share = NULL;
    }
    if (!g_share) { sceKernelDeleteSema(g_share_sema); g_share_sema = -1; }
}
static void warm_log_pending(void);
static void share_cleanup(void) {      /* only after every easy handle is cleaned up */
    if (g_share) { curl_share_cleanup(g_share); g_share = NULL; }
    if (g_share_sema >= 0) { sceKernelDeleteSema(g_share_sema); g_share_sema = -1; }
}

int http_init(void) {
    g_error[0] = 0;
    memprof_mark("curl-init-enter");
    /* Resolve mutable path/settings state on the main thread before any
     * per-image workers are started. */
    (void)settings_force_fallback();
    route_init();
    /* Diagnostics and file downloads keep using the full bundle. */
    snprintf(g_ca_path, sizeof(g_ca_path), "%s", route_ca_path(1));
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        set_error("curl_global_init failed");
        return 0;
    }
    memprof_mark("curl-global-init-done");
    share_init();
    if (!g_share) nh_diag("HTTP: TLS session sharing unavailable; every connection does a full handshake");
    g_curl = curl_easy_init();
    if (!g_curl) {
        set_error("curl_easy_init failed");
        share_cleanup();
        curl_global_cleanup();
        return 0;
    }
    attach_share(g_curl);
    memprof_mark("curl-easy-handle-ready");
    return 1;
}

/* Close every kept-alive connection. Must run while the inet stack is still up and
 * before it is torn down: after a sceNet re-init socket numbers restart, and a stale
 * handle closing "its" descriptor would close somebody else's socket. */
void http_drop_connections(void) {
    int i;
    http_warmup_stop(0);   /* its handle is one of the slots cleaned up below */
    for (i = 0; i < WORKER_SLOTS; i++) {
        if (g_worker_curl[i]) { curl_easy_cleanup(g_worker_curl[i]); g_worker_curl[i] = NULL; }
    }
    if (g_curl) {
        curl_easy_cleanup(g_curl);
        g_curl = curl_easy_init();
        attach_share(g_curl);   /* the shared session cache outlives the sockets: resumption still works */
        if (!g_curl) nh_diag("HTTP: curl_easy_init failed after dropping connections");
    }
    g_net_sockets_made = 0;
    g_net_max_fd = 0;
}

void http_shutdown(void) {
    int i;
    http_warmup_stop(0);
    route_flush();
    for (i = 0; i < WORKER_SLOTS; i++) if (g_worker_curl[i]) { curl_easy_cleanup(g_worker_curl[i]); g_worker_curl[i] = NULL; }
    if (g_curl) curl_easy_cleanup(g_curl);
    g_curl = NULL;
    share_cleanup();
    curl_global_cleanup();
}

const char *http_last_error(void) {
    return g_error[0] ? g_error : "unknown error";
}

const char *nh_last_error(void) { return http_last_error(); }
double http_last_download_kbps(void) {
    if (g_speed_last_ms) {
        unsigned int now=(unsigned int)(sceKernelGetSystemTimeLow()/1000u);
        unsigned int dt=now-g_speed_last_ms;
        if (dt>0 && dt<1000) return g_current_download_kbps;
    }
    if(g_last_download_seconds<=0.0) return 0.0;
    return ((double)g_last_download_bytes/1024.0)/g_last_download_seconds;
}
double http_current_download_kbps(void) { return g_current_download_kbps; }

static void clear_info(HttpInfo *i) {
    if (i) memset(i, 0, sizeof(*i));
}

/* nhentai.net hosts. Where to connect and which CA store to verify against is
 * decided in route.c: learned IP, pinned IP, DNS-over-HTTPS, then the PSP's own
 * DNS, with a small core CA store and a full-bundle retry. The IP is only a
 * routing hint; TLS still verifies the real hostname, and verification is never
 * disabled. See docs/NETWORK-RESILIENCE.md. */
static int g_prefer_fallback;          /* a pinned-IP route has worked this session */
static CURLcode g_last_rc;
static char g_last_err[CURL_ERROR_SIZE];

static int fallback_host(const char *url) { return route_host_index(url); }
static int fallback_now(void) { return settings_force_fallback() || g_prefer_fallback; }
static struct curl_slist *add_psp_resolve(const char *url, const char *ip) {
    int h = (ip && ip[0]) ? fallback_host(url) : -1;
    if (h < 0) return NULL;
    char entry[80];
    snprintf(entry, sizeof(entry), "%s:443:%s", settings_host(h), ip);
    return curl_slist_append(NULL, entry);
}
static int is_connect_failure(CURLcode rc) {
    return rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_CONNECT ||
           rc == CURLE_OPERATION_TIMEDOUT || rc == CURLE_SSL_CONNECT_ERROR ||
           rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_RECV_ERROR || rc == CURLE_SEND_ERROR;
}
/* mbedTLS reports expiry / name mismatch (a wrong or block-page server) separately
 * from "no trusted anchor". Only the latter can be cured by the full CA bundle. */
static int is_trust_miss(CURLcode rc, const char *err) {
    if (rc != CURLE_PEER_FAILED_VERIFICATION) return 0;
    if (!err || !*err) return 1;
    return !(strstr(err, "EXPIRED") || strstr(err, "CN_MISMATCH") || strstr(err, "REVOKED") || strstr(err, "FUTURE"));
}

static void log_http_error(const char *url, CURLcode rc, long code, long os_errno,
                           const char *err, const char *primary_ip) {
    FILE *fp = nh_log_open();
    if (!fp) return;
    fprintf(fp, "\n=== HTTP ERROR ===\nURL: %s\nCURL: %d (%s)\nHTTP: %ld\nOSERRNO: %ld\nIP: %s\nERROR: %s\n",
            url ? url : "", (int)rc, curl_easy_strerror(rc), code, os_errno,
            primary_ip ? primary_ip : "", err && *err ? err : "(none)");
    nh_log_done(fp);
}

/* curl's verbose output is kept in memory (the most recent request only) and written into the log only
 * when that request fails, so the log does not fill with healthy-request chatter. */
static char g_trace[6000];
static size_t g_trace_len;

static int trace_cb(CURL *h, curl_infotype type, char *data, size_t size, void *user) {
    const char *pfx;
    const size_t pl = 2;
    size_t n = size;
    (void)h; (void)user;
    pfx = type == CURLINFO_TEXT ? "* " : type == CURLINFO_HEADER_IN ? "< " : type == CURLINFO_HEADER_OUT ? "> " : NULL;
    if (!pfx) return 0;
    if (n + pl >= sizeof(g_trace)) { data += n - (sizeof(g_trace) - pl - 1); n = sizeof(g_trace) - pl - 1; }
    if (g_trace_len + pl + n >= sizeof(g_trace)) {          /* drop the oldest text */
        size_t keep = sizeof(g_trace) - 1 - pl - n;
        memmove(g_trace, g_trace + (g_trace_len - keep), keep);
        g_trace_len = keep;
    }
    memcpy(g_trace + g_trace_len, pfx, pl); g_trace_len += pl;
    memcpy(g_trace + g_trace_len, data, n); g_trace_len += n;
    g_trace[g_trace_len] = 0;
    return 0;
}

static void trace_begin(CURL *c) {
    g_trace_len = 0;
    g_trace[0] = 0;
    if (!settings_logging()) return;
    curl_easy_setopt(c, CURLOPT_DEBUGFUNCTION, trace_cb);
    curl_easy_setopt(c, CURLOPT_VERBOSE, 1L);
}

static void trace_end(const char *what, const char *url, CURLcode rc) {
    FILE *fp;
    if (rc == CURLE_OK || rc == CURLE_ABORTED_BY_CALLBACK || !g_trace_len) return;
    fp = nh_log_open();
    if (!fp) return;
    fprintf(fp, "\n=== CURL TRACE (%s, curl=%d) url=%s ===\n%s", what, (int)rc, url ? url : "", g_trace);
    if (g_trace[g_trace_len - 1] != '\n') fputc('\n', fp);
    nh_log_done(fp);
}

/* ---- Transfer progress -> status bar ---------------------------------------
 * curl calls this during a transfer (and at least about once a second while
 * idle). It redraws the loading screen with a scrolling bar showing what is
 * being fetched, speed, size and elapsed time. Costs a few hundred bytes of
 * statics and no extra threads. Does nothing unless a ui_message screen is up. */
static char g_activity[96];
static unsigned int g_req_start_ms, g_last_tick_ms;

/* ---- Triangle cancel ---------------------------------------------------------
 * Uses the controller *latch* (presses since the last read), so a short tap
 * between two progress callbacks is not lost. http_cancel_reset() drains it,
 * which also means a Triangle that was pressed on the previous screen (to go
 * back) cannot cancel the next one. */
static volatile int g_cancel;
static unsigned int g_cancel_poll_ms;

void http_cancel_reset(void) {
    SceCtrlLatch l;
    g_cancel = 0;
    g_cancel_poll_ms = 0;
    sceCtrlReadLatch(&l);
}
int http_cancelled(void) { return g_cancel; }
int http_cancel_poll(void) {            /* main thread only */
    unsigned int now;
    SceCtrlLatch l;
    if (g_cancel) return 1;
    if (!g_running) { g_cancel = 1; return 1; }   /* HOME > Exit Game: abort the transfer; the next input poll exits */
    now = (unsigned int)(sceKernelGetSystemTimeLow() / 1000u);
    if (g_cancel_poll_ms && now - g_cancel_poll_ms < 20u) return 0;
    g_cancel_poll_ms = now;
    if (sceCtrlReadLatch(&l) >= 0 && (l.uiMake & PSP_CTRL_TRIANGLE)) {
        g_cancel = 1;
        nh_diag("CANCEL Triangle pressed: aborting the in-flight request");
        ui_loading_note("Cancelling...");
        return 1;
    }
    return 0;
}
int http_cancel_xferinfo_main(void *cp, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)cp; (void)dt; (void)dn; (void)ut; (void)un;
    return http_cancel_poll();
}
int http_cancel_xferinfo_flag(void *cp, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)cp; (void)dt; (void)dn; (void)ut; (void)un;
    return g_cancel ? 1 : 0;
}

/* Black-hole tracking: requests that never even completed the TCP handshake,
 * in a row, on the main-thread path. Logged so the next nhpsp.log shows whether
 * the stack is wedged (see docs/CANCEL-AND-NET-RECOVERY.md). */
static int g_blackholes;

static unsigned int g_last_ok_ms;

void http_set_activity(const char *what) {
    snprintf(g_activity, sizeof(g_activity), "%s", what ? what : "");
}

static int xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow) {
    (void)clientp; (void)ultotal; (void)ulnow;
    if (http_cancel_poll()) return 1;             /* non-zero aborts the transfer */
    unsigned int now = (unsigned int)(sceKernelGetSystemTimeLow() / 1000u);
    if (now - g_last_tick_ms < 80u) return 0;     /* ~12 redraws/s at most */
    g_last_tick_ms = now;
    unsigned int el_ms = now - g_req_start_ms;
    LoadInfo li;
    li.activity = g_activity[0] ? g_activity : "Working";
    li.bytes = (long)dlnow;
    li.total = dltotal > 0 ? (long)dltotal : -1;
    li.kbps = (dlnow > 0 && el_ms > 250u) ? (int)((double)dlnow / 1024.0 / ((double)el_ms / 1000.0)) : -1;
    li.secs = (long)(el_ms / 1000u);
    ui_loading_tick(&li);
    return 0;
}

static void progress_begin(CURL *c) {
    g_req_start_ms = (unsigned int)(sceKernelGetSystemTimeLow() / 1000u);
    g_last_tick_ms = g_req_start_ms - 1000u;      /* draw the first frame at once */
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, NULL);
}

/* ---- TLS failure diagnostics -------------------------------------------
 * curl's own error text is just "SSL peer certificate was not OK" and this
 * libcurl build leaves CURLOPT_ERRORBUFFER empty. These helpers record what
 * actually decides the outcome: mbedTLS's verify flags, the PSP's clock, the
 * CA file on disk, and (once per session) the chain the server presents. */
static const struct { unsigned long bit; const char *name; } k_x509_flags[] = {
    {0x01,"EXPIRED"},{0x02,"REVOKED"},{0x04,"CN_MISMATCH"},{0x08,"NOT_TRUSTED"},
    {0x10,"CRL_NOT_TRUSTED"},{0x20,"CRL_EXPIRED"},{0x40,"MISSING"},{0x80,"SKIP_VERIFY"},
    {0x100,"OTHER"},{0x200,"NOT_YET_VALID"},{0x400,"KEY_USAGE"},{0x800,"EXT_KEY_USAGE"},
    {0x1000,"NS_CERT_TYPE"},{0x2000,"BAD_HASH"},{0x4000,"BAD_KEY_TYPE"},{0x8000,"BAD_KEY_SIZE"},
};

static void x509_flags_str(unsigned long f, char *out, size_t n) {
    out[0] = 0;
    if (!f) { snprintf(out, n, "none reported"); return; }
    for (size_t i = 0; i < sizeof(k_x509_flags)/sizeof(k_x509_flags[0]); ++i) {
        if (!(f & k_x509_flags[i].bit)) continue;
        size_t len = strlen(out);
        snprintf(out + len, n - len, "%s%s", len ? "|" : "", k_x509_flags[i].name);
        f &= ~k_x509_flags[i].bit;
    }
    if (f) { size_t len = strlen(out); snprintf(out + len, n - len, "%s0x%lX", len ? "|" : "", f); }
}

extern time_t __real_time(time_t *t);

static int is_tls_error(CURLcode rc) {
    return rc == CURLE_SSL_CONNECT_ERROR || rc == CURLE_PEER_FAILED_VERIFICATION ||
           rc == CURLE_SSL_CERTPROBLEM || rc == CURLE_SSL_CACERT_BADFILE ||
           rc == CURLE_SSL_CIPHER || rc == CURLE_SSL_ISSUER_ERROR;
}

/* Writes a block to nhpsp.log and a one-line summary (for the on-screen
 * error) into `summary`. Must run before the handle is reused. */
static void tls_report(CURL *c, const char *url, CURLcode rc, const char *errbuf,
                       char *summary, size_t sn) {
    long vr = 0;
    curl_easy_getinfo(c, CURLINFO_SSL_VERIFYRESULT, &vr);
    char flags[200];
    x509_flags_str((unsigned long)vr, flags, sizeof(flags));

    time_t now = time(NULL);                 /* wrapped: RTC-based, see timefix.c */
    time_t raw_now = __real_time(NULL);      /* what libc alone would have said */
    struct tm *tmv = gmtime(&now);
    char clock_full[40] = "unknown", clock_day[16] = "?";
    if (tmv) {
        strftime(clock_full, sizeof(clock_full), "%Y-%m-%d %H:%M:%S", tmv);
        strftime(clock_day, sizeof(clock_day), "%Y-%m-%d", tmv);
    }
    long ca_size = -1;
    struct stat st;
    if (stat(nh_path("cacert.pem"), &st) == 0) ca_size = (long)st.st_size;
    const curl_version_info_data *vi = curl_version_info(CURLVERSION_NOW);

    snprintf(summary, sn, "cert check 0x%lX %s, PSP date %s", (unsigned long)vr, flags, clock_day);

    FILE *fp = nh_log_open();
    if (fp) {
        fprintf(fp, "\n=== TLS FAILURE ===\nURL: %s\nCURL: %d (%s)\nerrbuf: %s\n"
                    "mbedTLS verify flags: 0x%lX = %s%s\n"
                    "PSP clock (RTC): %s  [epoch %ld]  (raw libc time(): %ld)\n"
                    "cacert.pem: %ld bytes on disk, %lu embedded\n"
                    "libcurl %s / %s\n",
                url ? url : "", (int)rc, curl_easy_strerror(rc), errbuf && *errbuf ? errbuf : "(empty)",
                (unsigned long)vr, flags, vr ? "" : "  (backend may not populate this)",
                clock_full, (long)now, (long)raw_now, ca_size, (unsigned long)nh_ca_bundle_len,
                vi && vi->version ? vi->version : "?", vi && vi->ssl_version ? vi->ssl_version : "?");
        nh_log_done(fp);
    }

    /* The verbose trace of the failed request (it names the exact verify failure even when the error
     * buffer is empty) is written into the log by trace_end() right before this report. */

    /* Once per session: look at what the server actually presents, with
     * verification OFF, body discarded. Used only to log the chain; the
     * result is never trusted or used. */
    static int probed;
    if (!probed && url) {
        probed = 1;
        HttpInfo pi;
        http_tls_probe(url, 0, &pi);
        fp = nh_log_open();
        if (fp) {
            fprintf(fp, "-- presented leaf cert (unverified probe, curl=%d) --\nSubject: %s\nIssuer: %s\nStart: %s\nExpire: %s\n",
                    (int)pi.curl_code, pi.cert_subject[0] ? pi.cert_subject : "(n/a)",
                    pi.cert_issuer[0] ? pi.cert_issuer : "(n/a)",
                    pi.cert_start[0] ? pi.cert_start : "(n/a)",
                    pi.cert_expire[0] ? pi.cert_expire : "(n/a)");
            nh_log_done(fp);
        }
    }
}

int http_get_to_file_ex(const char *url, const char *path, size_t max_bytes,
                        long timeout_sec, HttpInfo *info) {
    clear_info(info);
    if (!g_curl) { set_error("HTTP is not initialized"); return 0; }

    FILE *fp = fopen(path, "wb");
    if (!fp) { set_error("Cannot create output file"); return 0; }

    FileSink sink = { fp, 0, max_bytes };
    char errbuf[CURL_ERROR_SIZE];
    memset(errbuf, 0, sizeof(errbuf));

    curl_easy_reset(g_curl);
    attach_share(g_curl);
    progress_begin(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url, fallback_now() ? route_peek_ip(fallback_host(url)) : NULL);
    if (psp_resolve) curl_easy_setopt(g_curl, CURLOPT_RESOLVE, psp_resolve);
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(g_curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(g_curl, CURLOPT_USERAGENT, "NHPSP/0.2 (PlayStation Portable homebrew)");
    curl_easy_setopt(g_curl, CURLOPT_ACCEPT_ENCODING, "gzip");
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, timeout_sec);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, timeout_sec + 30L);
    curl_easy_setopt(g_curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(g_curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(g_curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(g_curl, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(g_curl, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(g_curl, CURLOPT_TCP_NODELAY, 1L);

    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, write_file);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(g_curl, CURLOPT_ERRORBUFFER, errbuf);

    /* Modern TLS: require TLS 1.2 or newer; never disable certificate verification. */
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(g_curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    /* PSP has no /etc/ssl/certs. Explicitly clear curl's build-time CA directory,
       then point mbedTLS at the bundle written to the Memory Stick. */
    curl_easy_setopt(g_curl, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(g_curl, CURLOPT_CAINFO, g_ca_path);

    trace_begin(g_curl);

    CURLcode rc = curl_easy_perform(g_curl);
    if (psp_resolve) curl_slist_free_all(psp_resolve);
    long code = 0, os_errno = 0;
    double total = 0.0;
    char *primary = NULL, *local = NULL;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(g_curl, CURLINFO_OS_ERRNO, &os_errno);
    curl_easy_getinfo(g_curl, CURLINFO_TOTAL_TIME, &total);
    curl_easy_getinfo(g_curl, CURLINFO_PRIMARY_IP, &primary);
    curl_easy_getinfo(g_curl, CURLINFO_LOCAL_IP, &local);

    if (info) {
        info->curl_code = rc;
        info->http_status = code;
        info->os_errno = os_errno;
        info->total_seconds = total;
        if (primary) strncpy(info->primary_ip, primary, sizeof(info->primary_ip)-1);
        if (local) strncpy(info->local_ip, local, sizeof(info->local_ip)-1);
        if (errbuf[0]) strncpy(info->error, errbuf, sizeof(info->error)-1);
    }

    trace_end("download to file", url, rc);
    fclose(fp);

    if (rc != CURLE_OK) {
        const char *e = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        char tls_sum[200];
        log_http_error(url, rc, code, os_errno, e, primary);
        if (is_tls_error(rc)) {
            tls_report(g_curl, url, rc, errbuf, tls_sum, sizeof(tls_sum));
            e = tls_sum;
        }
        set_error(e);
        remove(path);
        return 0;
    }
    if (code < 200 || code >= 300) {
        char tmp[96];
        snprintf(tmp, sizeof(tmp), "HTTP status %ld", code);
        set_error(tmp);
        log_http_error(url, rc, code, os_errno, tmp, primary);
        remove(path);
        return 0;
    }
    g_error[0] = 0;
    return 1;
}

static void copy_cert_field(char *dst, size_t dstsz, const char *line, const char *prefix) {
    if (!dst || !dstsz || !line || !prefix) return;
    size_t n = strlen(prefix);
    if (strncmp(line, prefix, n) == 0) {
        snprintf(dst, dstsz, "%s", line + n);
    }
}

static void collect_cert_info(CURL *curl, HttpInfo *info) {
    struct curl_certinfo *ci = NULL;
    if (!info) return;
    info->cert_subject[0] = info->cert_issuer[0] = 0;
    info->cert_start[0] = info->cert_expire[0] = info->cert_verify[0] = 0;
    if (curl_easy_getinfo(curl, CURLINFO_CERTINFO, &ci) != CURLE_OK || !ci || ci->num_of_certs <= 0) return;
    struct curl_slist *p = ci->certinfo[0];
    for (; p; p = p->next) {
        copy_cert_field(info->cert_subject, sizeof(info->cert_subject), p->data, "Subject:");
        copy_cert_field(info->cert_issuer, sizeof(info->cert_issuer), p->data, "Issuer:");
        copy_cert_field(info->cert_start, sizeof(info->cert_start), p->data, "Start date:");
        copy_cert_field(info->cert_expire, sizeof(info->cert_expire), p->data, "Expire date:");
        copy_cert_field(info->cert_verify, sizeof(info->cert_verify), p->data, "SSL certificate verify result:");
    }
}

static size_t discard_body(void *ptr, size_t size, size_t nmemb, void *userdata) {
    (void)ptr; (void)userdata;
    return size * nmemb;
}

int http_tls_probe(const char *url, int verify, HttpInfo *info) {
    clear_info(info);
    if (!g_curl) { set_error("HTTP is not initialized"); return 0; }
    char errbuf[CURL_ERROR_SIZE];
    memset(errbuf, 0, sizeof(errbuf));

    curl_easy_reset(g_curl);
    attach_share(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url, fallback_now() ? route_peek_ip(fallback_host(url)) : NULL);
    if (psp_resolve) curl_easy_setopt(g_curl, CURLOPT_RESOLVE, psp_resolve);
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(g_curl, CURLOPT_USERAGENT, "NHPSP/0.2 (PlayStation Portable homebrew)");
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(g_curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(g_curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(g_curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(g_curl, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(g_curl, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYPEER, verify ? 1L : 0L);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYHOST, verify ? 2L : 0L);
    curl_easy_setopt(g_curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(g_curl, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(g_curl, CURLOPT_CAINFO, g_ca_path);
    curl_easy_setopt(g_curl, CURLOPT_CERTINFO, 1L);
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, discard_body);
    curl_easy_setopt(g_curl, CURLOPT_ERRORBUFFER, errbuf);
    trace_begin(g_curl);

    CURLcode rc = curl_easy_perform(g_curl);
    if (psp_resolve) curl_slist_free_all(psp_resolve);
    long code = 0, os_errno = 0;
    double total = 0.0;
    char *primary = NULL, *local = NULL;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(g_curl, CURLINFO_OS_ERRNO, &os_errno);
    curl_easy_getinfo(g_curl, CURLINFO_TOTAL_TIME, &total);
    curl_easy_getinfo(g_curl, CURLINFO_PRIMARY_IP, &primary);
    curl_easy_getinfo(g_curl, CURLINFO_LOCAL_IP, &local);
    if (info) {
        info->curl_code = rc;
        info->http_status = code;
        info->os_errno = os_errno;
        info->total_seconds = total;
        if (primary) snprintf(info->primary_ip, sizeof(info->primary_ip), "%s", primary);
        if (local) snprintf(info->local_ip, sizeof(info->local_ip), "%s", local);
        if (errbuf[0]) snprintf(info->error, sizeof(info->error), "%s", errbuf);
    }
    collect_cert_info(g_curl, info);
    trace_end("TLS probe", url, rc);
    if (rc != CURLE_OK) {
        if (errbuf[0]) set_error(errbuf); else set_error(curl_easy_strerror(rc));
        return 0;
    }
    g_error[0] = 0;
    return 1;
}

static int get_to_memory_once(const char *url, unsigned char **data, size_t *len, size_t max_bytes, long *status, Route *rt) {
    g_last_rc = CURLE_OK;
    g_last_err[0] = 0;
    g_chunks = 0; g_maxgap_ms = 0; g_last_chunk_ms = 0; g_first_chunk_ms = 0;
    unsigned int t_start = nh_ms();
    nh_diag("HTTP try  mode=%s%s%s trust=%s url=%s max_bytes=%lu signal=%d%%", rt->system_dns ? "system-dns" : "pinned-ip",
            rt->system_dns ? "" : " ip=", rt->system_dns ? "" : rt->ip, rt->full_trust ? "full" : "core",
            url ? url : "", (unsigned long)max_bytes, net_signal_percent());
    g_current_download_kbps = 0.0; g_current_bytes = 0; g_speed_last_ms = 0; g_speed_last_bytes = 0;
    log_net_pool("before request");
    if (data) *data = NULL;
    if (len) *len = 0;
    if (status) *status = 0;
    if (!g_curl || !data || !len) { set_error("HTTP is not initialized"); return 0; }
    if (http_cancelled()) { g_last_rc = CURLE_ABORTED_BY_CALLBACK; set_error("Cancelled"); return 0; }

    MemSink sink; memset(&sink, 0, sizeof(sink)); sink.max_bytes = max_bytes;
    char errbuf[CURL_ERROR_SIZE]; memset(errbuf, 0, sizeof(errbuf));

    curl_easy_reset(g_curl);
    attach_share(g_curl);
    progress_begin(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url, rt->system_dns ? NULL : rt->ip);
    if (psp_resolve) curl_easy_setopt(g_curl, CURLOPT_RESOLVE, psp_resolve);
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(g_curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(g_curl, CURLOPT_USERAGENT, "NHPSP/0.3 (PlayStation Portable homebrew)");
    curl_easy_setopt(g_curl, CURLOPT_ACCEPT_ENCODING, "gzip");
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, 45L);
    curl_easy_setopt(g_curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(g_curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(g_curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(g_curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(g_curl, CURLOPT_SOCKOPTFUNCTION, sockopt_cb);     /* keep-alive reuse is the default */
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, write_mem);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(g_curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(g_curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(g_curl, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(g_curl, CURLOPT_CAINFO, route_ca_path(rt->full_trust));
    trace_begin(g_curl);

    CURLcode rc = curl_easy_perform(g_curl);
    long new_conns = 0;
    curl_easy_getinfo(g_curl, CURLINFO_NUM_CONNECTS, &new_conns);
    if (rc != CURLE_OK && rc != CURLE_ABORTED_BY_CALLBACK && new_conns == 0 && !http_cancelled()) {
        /* The failure was on a kept-alive connection (server idle-closed it, NAT dropped it):
         * not a routing problem. Redo once on a brand-new connection. */
        nh_diag("HTTP reused connection failed (curl=%d %s); retrying on a fresh connection", (int)rc, curl_easy_strerror(rc));
        free(sink.data); memset(&sink, 0, sizeof(sink)); sink.max_bytes = max_bytes;
        memset(errbuf, 0, sizeof(errbuf));
        curl_easy_setopt(g_curl, CURLOPT_FRESH_CONNECT, 1L);
        curl_easy_setopt(g_curl, CURLOPT_FORBID_REUSE, 1L);
        rc = curl_easy_perform(g_curl);
        curl_easy_getinfo(g_curl, CURLINFO_NUM_CONNECTS, &new_conns);
    }
    g_last_rc = rc;
    snprintf(g_last_err, sizeof(g_last_err), "%s", errbuf);
    trace_end("download to memory", url, rc);
    long code = 0, os_errno = 0; char *primary = NULL; char *ctype = NULL; char *effective = NULL; long redirects = 0; double total_seconds=0.0;
    curl_easy_getinfo(g_curl, CURLINFO_TOTAL_TIME, &total_seconds);
    curl_easy_getinfo(g_curl, CURLINFO_CONTENT_TYPE, &ctype);
    curl_easy_getinfo(g_curl, CURLINFO_EFFECTIVE_URL, &effective);
    curl_easy_getinfo(g_curl, CURLINFO_REDIRECT_COUNT, &redirects);
    g_last_download_bytes=sink.bytes; g_last_download_seconds=total_seconds;
    if (total_seconds > 0.0) g_current_download_kbps=((double)sink.bytes/1024.0)/total_seconds;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(g_curl, CURLINFO_OS_ERRNO, &os_errno);
    curl_easy_getinfo(g_curl, CURLINFO_PRIMARY_IP, &primary);
    if (rt->system_dns && primary && settings_valid_ip(primary)) snprintf(rt->ip, sizeof(rt->ip), "%s", primary);
    {
        double t_dns = 0, t_conn = 0, t_tls = 0, t_pre = 0, t_ttfb = 0, t_tot = 0;
        curl_easy_getinfo(g_curl, CURLINFO_NAMELOOKUP_TIME, &t_dns);
        curl_easy_getinfo(g_curl, CURLINFO_CONNECT_TIME, &t_conn);
        curl_easy_getinfo(g_curl, CURLINFO_APPCONNECT_TIME, &t_tls);
        curl_easy_getinfo(g_curl, CURLINFO_PRETRANSFER_TIME, &t_pre);
        curl_easy_getinfo(g_curl, CURLINFO_STARTTRANSFER_TIME, &t_ttfb);
        curl_easy_getinfo(g_curl, CURLINFO_TOTAL_TIME, &t_tot);
        unsigned int wall = nh_ms() - t_start;
        nh_diag("HTTP %s mode=%s url=%s curl=%d(%s) http=%ld bytes=%lu wall=%ums", rc == CURLE_OK && code >= 200 && code < 300 ? "ok  " : "FAIL",
                rt->system_dns ? "system-dns" : "pinned-ip", url ? url : "", (int)rc, curl_easy_strerror(rc), code, (unsigned long)sink.bytes, wall);
        nh_diag("HTTP timing  dns=%.0fms tcp_connect_done=%.0fms tls_done=%.0fms request_sent=%.0fms first_byte=%.0fms total=%.0fms  (cumulative from start; transfer=%.0fms)",
                t_dns * 1000, t_conn * 1000, t_tls * 1000, t_pre * 1000, t_ttfb * 1000, t_tot * 1000, (t_tot - t_ttfb) * 1000);
        nh_diag("HTTP detail  ip=%s chunks=%u longest_gap_between_chunks=%ums avg=%.1fKB/s redirects=%ld os_errno=%ld signal=%d%% err=%s",
                primary ? primary : "", g_chunks, g_maxgap_ms, t_tot > 0 ? (double)sink.bytes / 1024.0 / t_tot : 0.0, redirects, os_errno, net_signal_percent(), errbuf[0] ? errbuf : "none");
        if (rc == CURLE_OPERATION_TIMEDOUT) nh_diag("HTTP note  timed out: connect timeout is 15s, whole-transfer timeout 45s");
        if (new_conns == 0 && rc == CURLE_OK) nh_diag("HTTP note  reused kept-alive connection");
        if (rc != CURLE_OK && new_conns > 0 && t_conn <= 0.0) nh_diag("HTTP note  never reached TCP connect (DNS failed, blocked, or no route) after %ums", wall);
        else if (rc != CURLE_OK && new_conns > 0 && t_tls <= 0.0) nh_diag("HTTP note  TCP connected but TLS handshake did not complete");
        if (rc != CURLE_OK && rc != CURLE_ABORTED_BY_CALLBACK && new_conns > 0 && t_conn <= 0.0 && t_dns <= 0.05) {
            /* name lookup was instant (pinned IP) yet TCP never completed */
            g_blackholes++;
            nh_diag("NETDIAG connect black-hole #%d in a row; last main-thread success %us ago", g_blackholes,
                    g_last_ok_ms ? (nh_ms() - g_last_ok_ms) / 1000u : 0u);
            net_log_state("at black-hole");
            log_net_pool("at black-hole");
        }
    }
    if (psp_resolve) curl_slist_free_all(psp_resolve);
    if (status) *status = code;
    {
        FILE *fp=nh_log_open();
        if(fp){fprintf(fp,"TRACE: HTTP url=%s curl=%d http=%ld bytes=%lu ip=%s content-type=%s effective=%s redirects=%ld error=%s\n",
            url?url:"",(int)rc,code,(unsigned long)sink.bytes,primary?primary:"",ctype?ctype:"",effective?effective:"",redirects,errbuf[0]?errbuf:"none");nh_log_done(fp);}
    }
    if (rc != CURLE_OK) {
        const char *e = rc == CURLE_ABORTED_BY_CALLBACK ? "Cancelled" : errbuf[0] ? errbuf : curl_easy_strerror(rc);
        char tls_sum[200], big[96];
        if (sink.overflow) {   /* our own size cap stopped it: not a network problem */
            snprintf(big, sizeof(big), "Response is larger than the %lu KiB limit", (unsigned long)(max_bytes / 1024u));
            e = big;
        }
        log_http_error(url, rc, code, os_errno, e, primary);
        if (is_tls_error(rc)) {
            tls_report(g_curl, url, rc, errbuf, tls_sum, sizeof(tls_sum));
            e = tls_sum;
        }
        set_error(e);
        free(sink.data); return 0;
    }
    if (code < 200 || code >= 300) {
        char tmp[96]; snprintf(tmp, sizeof(tmp), "HTTP status %ld", code); set_error(tmp);
        log_http_error(url, rc, code, os_errno, tmp, primary);
        free(sink.data); return 0;
    }
    *data = sink.data; *len = sink.bytes; g_error[0] = 0;
    g_blackholes = 0; g_last_ok_ms = nh_ms();
    return 1;
}

int http_get_to_memory(const char *url, unsigned char **data, size_t *len, size_t max_bytes, long *status) {
    unsigned int t0 = nh_ms();
    warm_log_pending();
    http_warmup_reap();
    int h = route_host_index(url), ok = 0, attempts = 0;
    RouteIter it;
    Route r;
    memset(&r, 0, sizeof(r));
    nh_diag("FETCH begin url=%s host_index=%d pinned_only=%d", url ? url : "", h, settings_force_fallback());
    route_iter_begin(&it, h, 1);
    while (route_iter_next(&it, &r)) {
        attempts++;
        ok = get_to_memory_once(url, data, len, max_bytes, status, &r);
        if (!ok && !r.full_trust && is_trust_miss(g_last_rc, g_last_err)) {
            nh_diag("FETCH core CA store did not anchor the chain (%s); retrying this route with the full store", g_last_err);
            http_set_activity("Retrying with full CA store");
            r.full_trust = 1;
            ok = get_to_memory_once(url, data, len, max_bytes, status, &r);
        }
        route_report(h, &r, ok);
        if (ok || !is_connect_failure(g_last_rc)) break;
        nh_diag("FETCH route failed after %ums (curl=%d %s); trying next route", nh_ms() - t0, (int)g_last_rc, curl_easy_strerror(g_last_rc));
        http_set_activity("Trying another route");
    }
    if (!attempts) {
        if (data) *data = NULL;
        if (len) *len = 0;
        if (status) *status = 0;
        set_error(http_cancelled() ? "Cancelled" : "No reachable route to the server");
    }
    if (ok && !r.system_dns) g_prefer_fallback = 1;
    route_flush();
    nh_diag("FETCH %s total=%ums routes_tried=%d url=%s", ok ? "done" : "FAILED", nh_ms() - t0, attempts, url ? url : "");
    return ok;
}

/* ---- Independent easy-handle path for simultaneous image downloads ---------
 * The normal request path intentionally reuses g_curl and its transfer
 * statistics. It must not be entered concurrently. Each image worker uses
 * this path instead: its own easy handle, response buffer, error buffer and
 * fallback attempt state. curl_global_init() has already run in http_init(). */
typedef struct {
    unsigned char *data;
    size_t bytes;
    size_t cap;
    size_t max_bytes;
    int overflow;          /* the response exceeded max_bytes */
} ParallelMemSink;

static size_t write_parallel_mem(void *ptr, size_t size, size_t nmemb, void *userdata) {
    ParallelMemSink *sink = (ParallelMemSink *)userdata;
    size_t n = size * nmemb;
    if (n > sink->max_bytes || sink->bytes > sink->max_bytes - n) { sink->overflow = 1; return 0; }
    if (sink->bytes + n > sink->cap) {
        size_t next = sink->cap ? sink->cap : 16384;
        while (next < sink->bytes + n) {
            if (next > sink->max_bytes / 2) { next = sink->max_bytes; break; }
            next *= 2;
        }
        if (next < sink->bytes + n) return 0;
        unsigned char *grown = (unsigned char *)realloc(sink->data, next);
        if (!grown) return 0;
        sink->data = grown;
        sink->cap = next;
    }
    memcpy(sink->data + sink->bytes, ptr, n);
    sink->bytes += n;
    return n;
}

static int parallel_get_once(int slot, const char *url, unsigned char **data, size_t *len,
                             size_t max_bytes, long *status, Route *rt,
                             int *curl_code, char *error, size_t error_cap) {
    int owned;
    CURL *easy = NULL;
    struct curl_slist *psp_resolve = NULL;
    ParallelMemSink sink;
    char errbuf[CURL_ERROR_SIZE];
    CURLcode rc = CURLE_FAILED_INIT;
    long code = 0;
    memset(&sink, 0, sizeof(sink));
    sink.max_bytes = max_bytes;
    memset(errbuf, 0, sizeof(errbuf));
    if (data) *data = NULL;
    if (len) *len = 0;
    if (status) *status = 0;
    if (curl_code) *curl_code = (int)CURLE_FAILED_INIT;
    if (error && error_cap) error[0] = 0;
    if (!url || !data || !len || max_bytes == 0) {
        if (error && error_cap) snprintf(error, error_cap, "invalid parallel HTTP arguments");
        return 0;
    }

    if (http_cancelled()) {
        if (curl_code) *curl_code = (int)CURLE_ABORTED_BY_CALLBACK;
        if (error && error_cap) snprintf(error, error_cap, "Cancelled");
        return 0;
    }
    owned = (slot >= 0 && slot < WORKER_SLOTS);
    if (owned) {
        if (!g_worker_curl[slot]) g_worker_curl[slot] = curl_easy_init();
        easy = g_worker_curl[slot];
        if (easy) curl_easy_reset(easy);      /* drops options, keeps the open connection + TLS sessions */
    } else {
        easy = curl_easy_init();
    }
    attach_share(easy);
    if (!easy) {
        if (error && error_cap) snprintf(error, error_cap, "curl_easy_init failed");
        return 0;
    }

    psp_resolve = add_psp_resolve(url, rt->system_dns ? NULL : rt->ip);
    if (psp_resolve) curl_easy_setopt(easy, CURLOPT_RESOLVE, psp_resolve);
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, "NHPSP/0.3 (PlayStation Portable homebrew)");
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "gzip");
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, 45L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(easy, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(easy, CURLOPT_SOCKOPTFUNCTION, sockopt_cb);
    /* Workers never touch the pad or the screen: the main thread latches
     * Triangle into g_cancel and this callback only reads that flag. */
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, http_cancel_xferinfo_flag);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_parallel_mem);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(easy, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(easy, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(easy, CURLOPT_CAINFO, route_ca_path(rt->full_trust));

    rc = curl_easy_perform(easy);
    {
        long nconn = 0;
        curl_easy_getinfo(easy, CURLINFO_NUM_CONNECTS, &nconn);
        if (rc != CURLE_OK && rc != CURLE_ABORTED_BY_CALLBACK && nconn == 0 && !http_cancelled()) {
            /* dead kept-alive connection: redo once on a fresh one */
            free(sink.data); memset(&sink, 0, sizeof(sink)); sink.max_bytes = max_bytes;
            memset(errbuf, 0, sizeof(errbuf));
            curl_easy_setopt(easy, CURLOPT_FRESH_CONNECT, 1L);
            curl_easy_setopt(easy, CURLOPT_FORBID_REUSE, 1L);
            rc = curl_easy_perform(easy);
        }
    }
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
    {
        char *primary = NULL;
        curl_easy_getinfo(easy, CURLINFO_PRIMARY_IP, &primary);
        if (rt->system_dns && primary && settings_valid_ip(primary)) snprintf(rt->ip, sizeof(rt->ip), "%s", primary);
    }
    if (status) *status = code;
    if (curl_code) *curl_code = (int)rc;
    if (!owned) curl_easy_cleanup(easy);
    if (psp_resolve) curl_slist_free_all(psp_resolve);

    if (rc != CURLE_OK) {
        if (error && error_cap) {
            if (sink.overflow)   /* our own size cap stopped it: not a network problem */
                snprintf(error, error_cap, "Response is larger than the %lu KiB limit", (unsigned long)(max_bytes / 1024u));
            else
                snprintf(error, error_cap, "%s", rc == CURLE_ABORTED_BY_CALLBACK ? "Cancelled" : errbuf[0] ? errbuf : curl_easy_strerror(rc));
        }
        free(sink.data);
        return 0;
    }
    if (code < 200 || code >= 300) {
        if (error && error_cap) snprintf(error, error_cap, "HTTP status %ld", code);
        free(sink.data);
        return 0;
    }
    if (!sink.data || sink.bytes == 0) {
        if (error && error_cap) snprintf(error, error_cap, "empty HTTP response");
        free(sink.data);
        return 0;
    }

    *data = sink.data;
    *len = sink.bytes;
    if (error && error_cap) error[0] = 0;
    return 1;
}

int http_get_to_memory_threaded(const char *url, unsigned char **data, size_t *len,
                                size_t max_bytes, long *status, int *fallback_worked,
                                int *curl_code, char *error, size_t error_cap, int slot) {
    int h = route_host_index(url), ok = 0;
    int local_code = (int)CURLE_FAILED_INIT;
    RouteIter it;
    Route r;
    memset(&r, 0, sizeof(r));
    if (fallback_worked) *fallback_worked = 0;
    if (data) *data = NULL;
    if (len) *len = 0;
    if (status) *status = 0;
    if (curl_code) *curl_code = (int)CURLE_FAILED_INIT;
    if (error && error_cap) error[0] = 0;
    if (!g_curl) {
        if (error && error_cap) snprintf(error, error_cap, "HTTP is not initialized");
        return 0;
    }

    /* Worker threads: no logging, no DoH (http_prepare_route() settles that on
     * the main thread before the batch starts). */
    route_iter_begin(&it, h, 0);
    while (route_iter_next(&it, &r)) {
        ok = parallel_get_once(slot, url, data, len, max_bytes, status, &r,
                               &local_code, error, error_cap);
        if (!ok && !r.full_trust && is_trust_miss((CURLcode)local_code, error)) {
            r.full_trust = 1;
            ok = parallel_get_once(slot, url, data, len, max_bytes, status, &r,
                                   &local_code, error, error_cap);
        }
        route_report(h, &r, ok);
        if (ok || !is_connect_failure((CURLcode)local_code)) break;
    }
    if (curl_code) *curl_code = local_code;
    if (ok && !r.system_dns && fallback_worked) *fallback_worked = 1;
    if (!ok && local_code == (int)CURLE_FAILED_INIT && error && error_cap && !error[0])
        snprintf(error, error_cap, "No reachable route to the server");
    return ok;
}

/* ---- TLS warm-up ---------------------------------------------------------------
 * http_warmup_start() runs while the "Connected" splash is on screen and the menu is idle. A
 * low-priority thread completes one TLS handshake with each host (API, thumbnails, pages), in the
 * order the app needs them. Its only purpose is the handshake: the session lands in the shared
 * cache, so the first real request to each host, and every thumbnail worker, resumes it instead of
 * doing a full ~1.3 s key exchange (the log shows 139-159 ms resumed against 1310 ms full).
 *
 * It uses CURLOPT_CONNECT_ONLY: libcurl connects and finishes the TLS handshake, then stops. No
 * request is sent, so what the server answers for "/" cannot make the warm-up fail, and nothing is
 * downloaded. The handle is a temporary one (closed at once, so no socket is left open) with the
 * same TLS options as parallel_get_once(), which is what the session-cache lookup matches on.
 *
 * The thread never falls back to the PSP's DNS and never repeats the reachability probe: the main
 * thread already probed each IP in http_warmup_start() (route.c remembers it). If no pinned IP is
 * available the host is skipped and its first real request pays the handshake as before.
 * The thread stays silent; results are logged from the main thread (warm_log_pending). */
#define WARM_HOSTS 3
typedef struct { const char *name; int host; } WarmTarget;
static const WarmTarget g_warm_targets[WARM_HOSTS] = {
    { "nhentai.net",   0 },
    { "t.nhentai.net", 2 },
    { "i.nhentai.net", 1 },
};
#define WARM_NO_ROUTE   (-1)   /* g_warm_curl: no candidate IP */
#define WARM_SKIPPED    (-2)   /* g_warm_curl: only the PSP's DNS was left; not used from a thread */
static SceUID g_warm_tid = -1;
static volatile int g_warm_done[WARM_HOSTS];
static volatile int g_warm_curl[WARM_HOSTS];      /* CURLcode, or WARM_NO_ROUTE / WARM_SKIPPED */
static volatile unsigned g_warm_ms[WARM_HOSTS];   /* whole attempt */
static volatile unsigned g_warm_tls_ms[WARM_HOSTS]; /* time until the handshake finished (libcurl's appconnect) */
static char g_warm_via[WARM_HOSTS][20];           /* IP used */
static char g_warm_err[WARM_HOSTS][64];
static int g_warm_logged[WARM_HOSTS];

/* One TLS handshake, nothing else. Returns 1 if the handshake completed. Worker-thread safe. */
static int warm_handshake(const char *host_name, const Route *rt, int *curl_code, unsigned *tls_ms,
                          char *error, size_t error_cap) {
    CURL *easy;
    struct curl_slist *psp_resolve = NULL;
    char url[64], errbuf[CURL_ERROR_SIZE];
    CURLcode rc;
    double appc = 0.0;
    *curl_code = (int)CURLE_FAILED_INIT;
    *tls_ms = 0;
    if (error && error_cap) error[0] = 0;
    memset(errbuf, 0, sizeof(errbuf));
    easy = curl_easy_init();
    if (!easy) { if (error && error_cap) snprintf(error, error_cap, "curl_easy_init failed"); return 0; }
    attach_share(easy);
    snprintf(url, sizeof(url), "https://%s/", host_name);
    psp_resolve = add_psp_resolve(url, rt->ip);
    if (psp_resolve) curl_easy_setopt(easy, CURLOPT_RESOLVE, psp_resolve);
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(easy, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(easy, CURLOPT_SOCKOPTFUNCTION, sockopt_cb);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, http_cancel_xferinfo_flag);   /* flag only: worker-safe */
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(easy, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(easy, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(easy, CURLOPT_CAINFO, route_ca_path(rt->full_trust));
    rc = curl_easy_perform(easy);
    curl_easy_getinfo(easy, CURLINFO_APPCONNECT_TIME, &appc);
    curl_easy_cleanup(easy);                   /* closes the socket */
    if (psp_resolve) curl_slist_free_all(psp_resolve);
    *curl_code = (int)rc;
    *tls_ms = appc > 0.0 ? (unsigned)(appc * 1000.0 + 0.5) : 0u;
    if (rc != CURLE_OK) {
        if (error && error_cap)
            snprintf(error, error_cap, "%s", rc == CURLE_ABORTED_BY_CALLBACK ? "Cancelled" : errbuf[0] ? errbuf : curl_easy_strerror(rc));
        return 0;
    }
    return 1;
}

static int warm_thread(SceSize args, void *argp) {
    int i;
    (void)args; (void)argp;
    for (i = 0; i < WARM_HOSTS; i++) {
        RouteIter it;
        Route r;
        int cc = WARM_NO_ROUTE, ok = 0;
        unsigned tls = 0;
        unsigned t0 = (unsigned)(sceKernelGetSystemTimeLow() / 1000u);
        memset(&r, 0, sizeof(r));
        g_warm_via[i][0] = 0;
        g_warm_err[i][0] = 0;
        if (http_cancelled()) {
            cc = (int)CURLE_ABORTED_BY_CALLBACK;
        } else {
            route_iter_begin(&it, g_warm_targets[i].host, 0);
            if (route_iter_next(&it, &r)) {
                if (r.system_dns) {
                    cc = WARM_SKIPPED;
                    snprintf(g_warm_via[i], sizeof(g_warm_via[i]), "psp-dns");
                } else {
                    snprintf(g_warm_via[i], sizeof(g_warm_via[i]), "%s", r.ip);
                    ok = warm_handshake(g_warm_targets[i].name, &r, &cc, &tls, g_warm_err[i], sizeof(g_warm_err[i]));
                    /* a completed, verified handshake teaches the route cache like any verified request */
                    if (ok) route_report(g_warm_targets[i].host, &r, 1);
                    else if (cc != (int)CURLE_ABORTED_BY_CALLBACK) route_report(g_warm_targets[i].host, &r, 0);
                }
            }
        }
        g_warm_curl[i] = cc;
        g_warm_tls_ms[i] = tls;
        g_warm_ms[i] = (unsigned)(sceKernelGetSystemTimeLow() / 1000u) - t0;
        g_warm_done[i] = 1;
    }
    return 0;
}

/* Main thread: log each finished warm-up handshake once. The verdict is derived from the result
 * (curl=0 and a non-zero TLS time), never printed as a fixed claim. */
static void warm_log_pending(void) {
    int i;
    for (i = 0; i < WARM_HOSTS; i++) {
        if (g_warm_done[i] && !g_warm_logged[i]) {
            int cc = g_warm_curl[i];
            const char *verdict = cc == 0 ? "handshake ok, session cached"
                                : cc == WARM_NO_ROUTE ? "NO handshake: no reachable pinned IP"
                                : cc == WARM_SKIPPED ? "NO handshake: only PSP DNS left, skipped in thread"
                                : cc == (int)CURLE_ABORTED_BY_CALLBACK ? "NO handshake: cancelled"
                                : "NO handshake: failed";
            g_warm_logged[i] = 1;
            nh_diag("WARM host=%s via=%s %s curl=%d tls=%ums wall=%ums%s%s", g_warm_targets[i].name,
                    g_warm_via[i][0] ? g_warm_via[i] : "-", verdict, cc, g_warm_tls_ms[i], g_warm_ms[i],
                    g_warm_err[i][0] ? " err=" : "", g_warm_err[i]);
        }
    }
}

void http_warmup_start(void) {
    int i;
    if (!g_curl || !g_share || g_warm_tid >= 0) return;
    nh_diag_part("warm-up before create");
    /* Route probes (one TCP round trip per host) and any DoH happen here, on the main thread. */
    for (i = 0; i < WARM_HOSTS; i++) route_prepare(g_warm_targets[i].host);
    g_warm_tid = sceKernelCreateThread("NH TLS warm-up", warm_thread, 40, 0x8000, PSP_THREAD_ATTR_USER, NULL);
    if (g_warm_tid < 0) { nh_diag("WARM thread create failed 0x%08X", (unsigned)g_warm_tid); g_warm_tid = -1; return; }
    if (sceKernelStartThread(g_warm_tid, 0, NULL) < 0) {
        sceKernelDeleteThread(g_warm_tid);
        g_warm_tid = -1;
        nh_diag("WARM thread start failed");
    }
}

/* Delete the warm-up thread once it has ended. The thread returns by itself after its three requests,
 * but a returned thread keeps its 32 KB stack until it is deleted, and the user partition has only
 * about 512 KB of room outside the malloc heap. Main thread only; cheap when there is nothing to do. */
void http_warmup_reap(void) {
    SceKernelThreadInfo ti;
    if (g_warm_tid < 0) return;
    memset(&ti, 0, sizeof(ti));
    ti.size = sizeof(ti);
    if (sceKernelReferThreadStatus(g_warm_tid, &ti) >= 0 && !(ti.status & PSP_THREAD_STOPPED)) return;
    sceKernelDeleteThread(g_warm_tid);
    g_warm_tid = -1;
    warm_log_pending();
    nh_diag_part("warm-up reaped");
}

/* Wait for the warm-up thread (it may hold a socket, so it must be gone before the network stack is
 * stopped). abort_transfers: cancel its
 * in-flight request first (HOME exit). Main thread only. */
void http_warmup_stop(int abort_transfers) {
    SceUInt timeout = 4000000u;
    if (g_warm_tid < 0) return;
    if (abort_transfers) g_cancel = 1;
    if (sceKernelWaitThreadEnd(g_warm_tid, &timeout) < 0) sceKernelTerminateDeleteThread(g_warm_tid);
    else sceKernelDeleteThread(g_warm_tid);
    g_warm_tid = -1;
    warm_log_pending();
}

void http_note_fallback_success(void) {
    g_prefer_fallback = 1;
    route_flush();          /* main thread (called after the workers are joined) */
}

void http_prepare_route(const char *url) {
    route_prepare(route_host_index(url));
}

int http_get_to_file(const char *url, const char *path, long *status) {
    HttpInfo info;
    int ok = http_get_to_file_ex(url, path, 14u * 1024u * 1024u, 15L, &info);
    if (status) *status = info.http_status;
    return ok;
}
