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
} MemSink;

static size_t write_mem(void *ptr, size_t size, size_t nmemb, void *userdata) {
    MemSink *sink = (MemSink *)userdata;
    size_t n = size * nmemb;
    if (n > sink->max_bytes || sink->bytes > sink->max_bytes - n) return 0;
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

int http_init(void) {
    g_error[0] = 0;
    memprof_mark("curl-init-enter");
    /* Resolve mutable path/settings state on the main thread before any
     * per-image workers are started. */
    snprintf(g_ca_path, sizeof(g_ca_path), "%s", nh_path("cacert.pem"));
    (void)settings_force_fallback();
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        set_error("curl_global_init failed");
        return 0;
    }
    memprof_mark("curl-global-init-done");
    g_curl = curl_easy_init();
    if (!g_curl) {
        set_error("curl_easy_init failed");
        curl_global_cleanup();
        return 0;
    }
    memprof_mark("curl-easy-handle-ready");
    return 1;
}

void http_shutdown(void) {
    if (g_curl) curl_easy_cleanup(g_curl);
    g_curl = NULL;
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

/* nhentai.net hosts: normal DNS first. If that fails to connect (censored or
 * stale DNS), fall back to pinned IPs from settings via CURLOPT_RESOLVE. This
 * only picks the TCP destination; TLS still verifies the real hostname. Once
 * the fallback has worked, it is used for the rest of the session so we do not
 * pay a failed DNS attempt on every request. The settings can force it. */
static int g_prefer_fallback;
static CURLcode g_last_rc;
static const char *const k_prefix[3] = {"https://nhentai.net/", "https://i.nhentai.net/", "https://t.nhentai.net/"};

static int fallback_host(const char *url) {
    if (!url) return -1;
    for (int i = 0; i < 3; i++) if (strstr(url, k_prefix[i]) == url) return i;
    return -1;
}
static int fallback_now(void) { return settings_force_fallback() || g_prefer_fallback; }
static struct curl_slist *add_psp_resolve(const char *url, int fallback) {
    int h = fallback ? fallback_host(url) : -1;
    if (h < 0) return NULL;
    char entry[80];
    snprintf(entry, sizeof(entry), "%s:443:%s", settings_host(h), settings_ip(h));
    return curl_slist_append(NULL, entry);
}
static int is_connect_failure(CURLcode rc) {
    return rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_CONNECT ||
           rc == CURLE_OPERATION_TIMEDOUT || rc == CURLE_SSL_CONNECT_ERROR ||
           rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_RECV_ERROR || rc == CURLE_SEND_ERROR;
}

static void log_http_error(const char *url, CURLcode rc, long code, long os_errno,
                           const char *err, const char *primary_ip) {
    FILE *fp = nh_log_fopen("errors.log","ab");
    if (!fp) return;
    fprintf(fp, "\n=== HTTP ERROR ===\nURL: %s\nCURL: %d (%s)\nHTTP: %ld\nOSERRNO: %ld\nIP: %s\nERROR: %s\n",
            url ? url : "", (int)rc, curl_easy_strerror(rc), code, os_errno,
            primary_ip ? primary_ip : "", err && *err ? err : "(none)");
    fclose(fp);
}

/* ---- Transfer progress -> status bar ---------------------------------------
 * curl calls this during a transfer (and at least about once a second while
 * idle). It redraws the loading screen with a scrolling bar showing what is
 * being fetched, speed, size and elapsed time. Costs a few hundred bytes of
 * statics and no extra threads. Does nothing unless a ui_message screen is up. */
static char g_activity[96];
static unsigned int g_req_start_ms, g_last_tick_ms;

void http_set_activity(const char *what) {
    snprintf(g_activity, sizeof(g_activity), "%s", what ? what : "");
}

static int xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow) {
    (void)clientp; (void)ultotal; (void)ulnow;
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

/* Writes a block to errors.log and a one-line summary (for the on-screen
 * error) into `summary`. Must run before the handle is reused. */
static void tls_report(CURL *c, const char *url, CURLcode rc, const char *errbuf,
                       const char *trace_file, char *summary, size_t sn) {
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

    FILE *fp = nh_log_fopen("errors.log","ab");
    if (fp) {
        fprintf(fp, "\n=== TLS FAILURE ===\nURL: %s\nCURL: %d (%s)\nerrbuf: %s\n"
                    "mbedTLS verify flags: 0x%lX = %s%s\n"
                    "PSP clock (RTC): %s  [epoch %ld]  (raw libc time(): %ld)\n"
                    "cacert.pem: %ld bytes on disk, %lu embedded\n"
                    "libcurl %s / %s\n"
                    "verbose trace: %s\n",
                url ? url : "", (int)rc, curl_easy_strerror(rc), errbuf && *errbuf ? errbuf : "(empty)",
                (unsigned long)vr, flags, vr ? "" : "  (backend may not populate this)",
                clock_full, (long)now, (long)raw_now, ca_size, (unsigned long)nh_ca_bundle_len,
                vi && vi->version ? vi->version : "?", vi && vi->ssl_version ? vi->ssl_version : "?",
                trace_file ? trace_file : "(none)");
        fclose(fp);
    }

    /* curl's verbose output usually names the exact verify failure even when
     * the error buffer is empty. Copy the relevant lines from the tail. */
    if (trace_file) {
        FILE *tf = fopen(nh_path(trace_file), "rb");
        if (tf) {
            char buf[6001];
            fseek(tf, 0, SEEK_END);
            long end = ftell(tf), start = end > 6000 ? end - 6000 : 0;
            fseek(tf, start, SEEK_SET);
            size_t got = fread(buf, 1, 6000, tf);
            fclose(tf);
            buf[got] = 0;
            FILE *lf = nh_log_fopen("errors.log","ab");
            if (lf) {
                fputs("-- relevant curl trace lines --\n", lf);
                for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
                    if (strstr(line, "erify") || strstr(line, "ertificate") || strstr(line, "SSL") ||
                        strstr(line, "TLS") || strstr(line, "mbed") || strstr(line, "issuer"))
                        fprintf(lf, "  %s\n", line);
                }
                fclose(lf);
            }
        }
    }

    /* Once per session: look at what the server actually presents, with
     * verification OFF, body discarded. Used only to log the chain; the
     * result is never trusted or used. */
    static int probed;
    if (!probed && url) {
        probed = 1;
        HttpInfo pi;
        http_tls_probe(url, 0, &pi);
        fp = nh_log_fopen("errors.log","ab");
        if (fp) {
            fprintf(fp, "-- presented leaf cert (unverified probe, curl=%d) --\nSubject: %s\nIssuer: %s\nStart: %s\nExpire: %s\n",
                    (int)pi.curl_code, pi.cert_subject[0] ? pi.cert_subject : "(n/a)",
                    pi.cert_issuer[0] ? pi.cert_issuer : "(n/a)",
                    pi.cert_start[0] ? pi.cert_start : "(n/a)",
                    pi.cert_expire[0] ? pi.cert_expire : "(n/a)");
            fclose(fp);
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

    /* Keep a curl trace on the Memory Stick. It is invaluable on real PSP hardware. */
    FILE *trace = nh_log_fopen("cache/curl-trace.log","ab");

    curl_easy_reset(g_curl);
    progress_begin(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url, fallback_now());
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

    if (trace) {
        curl_easy_setopt(g_curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(g_curl, CURLOPT_STDERR, trace);
    }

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

    if (trace) fclose(trace);
    fclose(fp);

    if (rc != CURLE_OK) {
        const char *e = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        char tls_sum[200];
        log_http_error(url, rc, code, os_errno, e, primary);
        if (is_tls_error(rc)) {
            tls_report(g_curl, url, rc, errbuf, "cache/curl-trace.log", tls_sum, sizeof(tls_sum));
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
    FILE *trace = nh_log_fopen("cache/tls-probe.log","ab");

    curl_easy_reset(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url, fallback_now());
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
    if (trace) {
        curl_easy_setopt(g_curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(g_curl, CURLOPT_STDERR, trace);
    }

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
    if (trace) fclose(trace);
    if (rc != CURLE_OK) {
        if (errbuf[0]) set_error(errbuf); else set_error(curl_easy_strerror(rc));
        return 0;
    }
    g_error[0] = 0;
    return 1;
}

static int get_to_memory_once(const char *url, unsigned char **data, size_t *len, size_t max_bytes, long *status, int fallback) {
    g_last_rc = CURLE_OK;
    g_chunks = 0; g_maxgap_ms = 0; g_last_chunk_ms = 0; g_first_chunk_ms = 0;
    unsigned int t_start = nh_ms();
    nh_diag("HTTP try  mode=%s url=%s max_bytes=%lu signal=%d%%", fallback ? "pinned-ip" : "system-dns", url ? url : "", (unsigned long)max_bytes, net_signal_percent());
    g_current_download_kbps = 0.0; g_current_bytes = 0; g_speed_last_ms = 0; g_speed_last_bytes = 0;
    if (data) *data = NULL;
    if (len) *len = 0;
    if (status) *status = 0;
    if (!g_curl || !data || !len) { set_error("HTTP is not initialized"); return 0; }

    MemSink sink; memset(&sink, 0, sizeof(sink)); sink.max_bytes = max_bytes;
    char errbuf[CURL_ERROR_SIZE]; memset(errbuf, 0, sizeof(errbuf));

    curl_easy_reset(g_curl);
    progress_begin(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url, fallback);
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
    curl_easy_setopt(g_curl, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(g_curl, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(g_curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, write_mem);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(g_curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(g_curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(g_curl, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(g_curl, CURLOPT_CAINFO, g_ca_path);
    /* Verbose trace of the most recent request only (overwritten each time),
     * so a failure can be inspected without the log growing forever. */
    FILE *trace = nh_log_fopen("cache/curl-last.log","wb");
    if (trace) {
        curl_easy_setopt(g_curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(g_curl, CURLOPT_STDERR, trace);
    }

    CURLcode rc = curl_easy_perform(g_curl);
    g_last_rc = rc;
    if (trace) fclose(trace);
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
                fallback ? "pinned-ip" : "system-dns", url ? url : "", (int)rc, curl_easy_strerror(rc), code, (unsigned long)sink.bytes, wall);
        nh_diag("HTTP timing  dns=%.0fms tcp_connect_done=%.0fms tls_done=%.0fms request_sent=%.0fms first_byte=%.0fms total=%.0fms  (cumulative from start; transfer=%.0fms)",
                t_dns * 1000, t_conn * 1000, t_tls * 1000, t_pre * 1000, t_ttfb * 1000, t_tot * 1000, (t_tot - t_ttfb) * 1000);
        nh_diag("HTTP detail  ip=%s chunks=%u longest_gap_between_chunks=%ums avg=%.1fKB/s redirects=%ld os_errno=%ld signal=%d%% err=%s",
                primary ? primary : "", g_chunks, g_maxgap_ms, t_tot > 0 ? (double)sink.bytes / 1024.0 / t_tot : 0.0, redirects, os_errno, net_signal_percent(), errbuf[0] ? errbuf : "none");
        if (rc == CURLE_OPERATION_TIMEDOUT) nh_diag("HTTP note  timed out: connect timeout is 15s, whole-transfer timeout 45s");
        if (rc != CURLE_OK && t_conn <= 0.0) nh_diag("HTTP note  never reached TCP connect (DNS failed, blocked, or no route) after %ums", wall);
        else if (rc != CURLE_OK && t_tls <= 0.0) nh_diag("HTTP note  TCP connected but TLS handshake did not complete");
    }
    if (psp_resolve) curl_slist_free_all(psp_resolve);
    if (status) *status = code;
    {
        FILE *fp=nh_log_fopen("errors.log","ab");
        if(fp){fprintf(fp,"TRACE: HTTP url=%s curl=%d http=%ld bytes=%lu ip=%s content-type=%s effective=%s redirects=%ld error=%s\n",
            url?url:"",(int)rc,code,(unsigned long)sink.bytes,primary?primary:"",ctype?ctype:"",effective?effective:"",redirects,errbuf[0]?errbuf:"none");fclose(fp);}
    }
    if (rc != CURLE_OK) {
        const char *e = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        char tls_sum[200];
        log_http_error(url, rc, code, os_errno, e, primary);
        if (is_tls_error(rc)) {
            tls_report(g_curl, url, rc, errbuf, "cache/curl-last.log", tls_sum, sizeof(tls_sum));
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
    return 1;
}

int http_get_to_memory(const char *url, unsigned char **data, size_t *len, size_t max_bytes, long *status) {
    int fb = fallback_now();
    unsigned int t0 = nh_ms();
    nh_diag("FETCH begin url=%s first_attempt=%s (force=%d session_prefers_fallback=%d)", url ? url : "", fb ? "pinned-ip" : "system-dns", settings_force_fallback(), g_prefer_fallback);
    int ok = get_to_memory_once(url, data, len, max_bytes, status, fb);
    if (ok || fb || fallback_host(url) < 0 || !is_connect_failure(g_last_rc)) {
        if (!ok && !fb) nh_diag("FETCH no fallback retry: %s", fallback_host(url) < 0 ? "host has no pinned IP" : "error type is not a connection failure");
        nh_diag("FETCH %s total=%ums url=%s", ok ? "done" : "FAILED", nh_ms() - t0, url ? url : "");
        return ok;
    }
    /* Normal DNS path failed: retry once with the pinned IP. */
    nh_diag("FETCH system-dns attempt failed after %ums (curl=%d %s); retrying with pinned IP", nh_ms() - t0, (int)g_last_rc, curl_easy_strerror(g_last_rc));
    http_set_activity("Retrying with fallback IP");
    ok = get_to_memory_once(url, data, len, max_bytes, status, 1);
    if (ok) { g_prefer_fallback = 1; nh_diag("FETCH fallback worked; pinned IPs will be used for the rest of this session"); }
    nh_diag("FETCH %s total=%ums (includes failed system-dns attempt) url=%s", ok ? "done" : "FAILED", nh_ms() - t0, url ? url : "");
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
} ParallelMemSink;

static size_t write_parallel_mem(void *ptr, size_t size, size_t nmemb, void *userdata) {
    ParallelMemSink *sink = (ParallelMemSink *)userdata;
    size_t n = size * nmemb;
    if (n > sink->max_bytes || sink->bytes > sink->max_bytes - n) return 0;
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

static int parallel_get_once(const char *url, unsigned char **data, size_t *len,
                             size_t max_bytes, long *status, int fallback,
                             int *curl_code, char *error, size_t error_cap) {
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

    easy = curl_easy_init();
    if (!easy) {
        if (error && error_cap) snprintf(error, error_cap, "curl_easy_init failed");
        return 0;
    }

    psp_resolve = add_psp_resolve(url, fallback);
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
    curl_easy_setopt(easy, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(easy, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(easy, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_parallel_mem);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(easy, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(easy, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(easy, CURLOPT_CAINFO, g_ca_path);

    rc = curl_easy_perform(easy);
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
    if (status) *status = code;
    if (curl_code) *curl_code = (int)rc;
    curl_easy_cleanup(easy);
    if (psp_resolve) curl_slist_free_all(psp_resolve);

    if (rc != CURLE_OK) {
        if (error && error_cap)
            snprintf(error, error_cap, "%s", errbuf[0] ? errbuf : curl_easy_strerror(rc));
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
                                int *curl_code, char *error, size_t error_cap) {
    int fallback = fallback_now();
    int ok;
    int local_code = (int)CURLE_FAILED_INIT;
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

    ok = parallel_get_once(url, data, len, max_bytes, status, fallback,
                           &local_code, error, error_cap);
    if (curl_code) *curl_code = local_code;
    if (ok) {
        if (fallback && fallback_worked) *fallback_worked = 1;
        return 1;
    }

    if (!fallback && fallback_host(url) >= 0 && is_connect_failure((CURLcode)local_code)) {
        ok = parallel_get_once(url, data, len, max_bytes, status, 1,
                               &local_code, error, error_cap);
        if (curl_code) *curl_code = local_code;
        if (ok && fallback_worked) *fallback_worked = 1;
    }
    return ok;
}

void http_note_fallback_success(void) {
    g_prefer_fallback = 1;
}

int http_get_to_file(const char *url, const char *path, long *status) {
    HttpInfo info;
    int ok = http_get_to_file_ex(url, path, 14u * 1024u * 1024u, 15L, &info);
    if (status) *status = info.http_status;
    return ok;
}
