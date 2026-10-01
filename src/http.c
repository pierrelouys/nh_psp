#include "app.h"
#include "http.h"

static CURL *g_curl;
static char g_error[256];
static size_t g_last_download_bytes;
static double g_last_download_seconds;
static double g_current_download_kbps;
static size_t g_current_bytes;
static unsigned int g_speed_last_ms;
static size_t g_speed_last_bytes;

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
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        set_error("curl_global_init failed");
        return 0;
    }
    g_curl = curl_easy_init();
    if (!g_curl) {
        set_error("curl_easy_init failed");
        curl_global_cleanup();
        return 0;
    }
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

static struct curl_slist *add_psp_resolve(const char *url) {
    struct curl_slist *resolve = NULL;
    if (!url) return NULL;

    /*
     * The PSP resolver is returning a non-public/stale address for nhentai.net
     * and cannot resolve i.nhentai.net on the affected connection.  Do not
     * disable TLS verification and do not change the Host/SNI name: CURLOPT_RESOLVE
     * only supplies the TCP destination while curl still verifies the requested
     * hostname against the certificate.
     *
     * These are current public IPv4 records observed for the service.  Keeping
     * this table local also gives us a deterministic first-image proof on PSP
     * hardware; normal DNS can be restored later once the resolver issue is fixed.
     */
    if (strstr(url, "https://nhentai.net/") == url) {
        resolve = curl_slist_append(resolve, "nhentai.net:443:104.26.5.188");
    } else if (strstr(url, "https://i.nhentai.net/") == url) {
        resolve = curl_slist_append(resolve, "i.nhentai.net:443:213.152.165.54");
    } else if (strstr(url, "https://i1.nhentai.net/") == url) {
        /* i1 is deliberately left to normal DNS. The diagnostic build uses the
           exact hostname requested by the user rather than substituting i.nhentai.net. */
    } else if (strstr(url, "https://t.nhentai.net/") == url) {
        resolve = curl_slist_append(resolve, "t.nhentai.net:443:213.152.165.53");
    }
    return resolve;
}

static void log_http_error(const char *url, CURLcode rc, long code, long os_errno,
                           const char *err, const char *primary_ip) {
    FILE *fp = fopen("ms0:/PSP/GAME/NHPSP/errors.log", "ab");
    if (!fp) return;
    fprintf(fp, "\n=== HTTP ERROR ===\nURL: %s\nCURL: %d (%s)\nHTTP: %ld\nOSERRNO: %ld\nIP: %s\nERROR: %s\n",
            url ? url : "", (int)rc, curl_easy_strerror(rc), code, os_errno,
            primary_ip ? primary_ip : "", err && *err ? err : "(none)");
    fclose(fp);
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
    FILE *trace = fopen(CACHE_DIR "/curl-trace.log", "ab");

    curl_easy_reset(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url);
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
    curl_easy_setopt(g_curl, CURLOPT_CAINFO, "ms0:/PSP/GAME/NHPSP/cacert.pem");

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
        set_error(e);
        log_http_error(url, rc, code, os_errno, e, primary);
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
    FILE *trace = fopen(CACHE_DIR "/tls-probe.log", "ab");

    curl_easy_reset(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url);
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
    curl_easy_setopt(g_curl, CURLOPT_CAINFO, "ms0:/PSP/GAME/NHPSP/cacert.pem");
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

int http_get_to_memory_ex(const char *url, unsigned char **data, size_t *len, size_t max_bytes,
                           long timeout_sec, HttpInfo *info) {
    clear_info(info);
    g_current_download_kbps = 0.0; g_current_bytes = 0; g_speed_last_ms = 0; g_speed_last_bytes = 0;
    if (data) *data = NULL;
    if (len) *len = 0;
    if (!g_curl || !data || !len) { set_error("HTTP is not initialized"); return 0; }

    MemSink sink; memset(&sink, 0, sizeof(sink)); sink.max_bytes = max_bytes;
    char errbuf[CURL_ERROR_SIZE]; memset(errbuf, 0, sizeof(errbuf));
    FILE *trace = fopen(CACHE_DIR "/curl-trace.log", "ab");

    curl_easy_reset(g_curl);
    struct curl_slist *psp_resolve = add_psp_resolve(url);
    if (psp_resolve) curl_easy_setopt(g_curl, CURLOPT_RESOLVE, psp_resolve);
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(g_curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(g_curl, CURLOPT_USERAGENT, "NHPSP/0.4-direct-webp-diagnostic");
    curl_easy_setopt(g_curl, CURLOPT_ACCEPT_ENCODING, "gzip");
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, timeout_sec);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, timeout_sec + 30L);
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
    curl_easy_setopt(g_curl, CURLOPT_CAINFO, "ms0:/PSP/GAME/NHPSP/cacert.pem");
    if (trace) {
        curl_easy_setopt(g_curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(g_curl, CURLOPT_STDERR, trace);
    }

    CURLcode rc = curl_easy_perform(g_curl);
    long code = 0, os_errno = 0; char *primary = NULL, *local = NULL, *effective = NULL, *ctype = NULL;
    double total_seconds = 0.0;
    curl_easy_getinfo(g_curl, CURLINFO_TOTAL_TIME, &total_seconds);
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(g_curl, CURLINFO_OS_ERRNO, &os_errno);
    curl_easy_getinfo(g_curl, CURLINFO_PRIMARY_IP, &primary);
    curl_easy_getinfo(g_curl, CURLINFO_LOCAL_IP, &local);
    curl_easy_getinfo(g_curl, CURLINFO_EFFECTIVE_URL, &effective);
    curl_easy_getinfo(g_curl, CURLINFO_CONTENT_TYPE, &ctype);
    g_last_download_bytes=sink.bytes; g_last_download_seconds=total_seconds;
    if (total_seconds > 0.0) g_current_download_kbps=((double)sink.bytes/1024.0)/total_seconds;
    if (psp_resolve) curl_slist_free_all(psp_resolve);
    if (trace) fclose(trace);

    if (info) {
        info->curl_code = rc; info->http_status = code; info->os_errno = os_errno;
        info->total_seconds = total_seconds; info->downloaded_bytes = sink.bytes;
        if (primary) snprintf(info->primary_ip, sizeof(info->primary_ip), "%s", primary);
        if (local) snprintf(info->local_ip, sizeof(info->local_ip), "%s", local);
        if (effective) snprintf(info->effective_url, sizeof(info->effective_url), "%s", effective);
        if (ctype) snprintf(info->content_type, sizeof(info->content_type), "%s", ctype);
        if (errbuf[0]) snprintf(info->error, sizeof(info->error), "%s", errbuf);
    }
    if (status) *status = code;

    if (rc != CURLE_OK) {
        const char *e = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        set_error(e); log_http_error(url, rc, code, os_errno, e, primary);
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
    return http_get_to_memory_ex(url, data, len, max_bytes, 15L, NULL);
}

int http_get_to_file(const char *url, const char *path, long *status) {
    HttpInfo info;
    int ok = http_get_to_file_ex(url, path, 14u * 1024u * 1024u, 15L, &info);
    if (status) *status = info.http_status;
    return ok;
}
