#include "app.h"


static void direct_diag_log(const char *stage, const char *detail) {
    FILE *fp = fopen("ms0:/PSP/GAME/NHPSP/errors.log", "ab");
    if (!fp) return;
    fprintf(fp, "\n=== DIRECT FULL IMAGE DIAGNOSTIC ===\nSTAGE: %s\n%s\n",
            stage ? stage : "", detail ? detail : "");
    fclose(fp);
}

int diagnostics_direct_full_image(void) {
    const char *url = "https://i1.nhentai.net/galleries/4218837/1.webp";
    const char *path = CACHE_DIR "/direct-full-4218837-1.webp";
    HttpInfo info;
    uint32_t *pix = NULL;
    int w = 0, h = 0, sw = 0, sh = 0, lossless = 0, alpha = 0;
    size_t file_len = 0;
    char logbuf[700];

    direct_diag_log("START", "URL=https://i1.nhentai.net/galleries/4218837/1.webp\nThis test bypasses gallery/API URL construction and opens this exact URL.");
    ui_message("FULL IMAGE TEST", "DIRECT TEST\n\nhttps://i1.nhentai.net/galleries/4218837/1.webp\n\nDownloading exact URL...");

    int ok = http_get_to_file_ex(url, path, 32u * 1024u * 1024u, 30L, &info);
    snprintf(logbuf, sizeof(logbuf),
             "URL=%s\nOK=%d CURL=%d HTTP=%ld OSERR=%ld IP=%s\nBYTES=%lu TIME=%.2f ERROR=%s\nTRACE=ms0:/PSP/GAME/NHPSP/cache/curl-trace.log",
             url, ok, (int)info.curl_code, info.http_status, info.os_errno,
             info.primary_ip[0] ? info.primary_ip : "-", (unsigned long)file_len,
             info.total_seconds, info.error[0] ? info.error : "-");
    direct_diag_log("HTTP", logbuf);

    if (!ok) {
        char msg[850];
        snprintf(msg, sizeof(msg),
                 "HTTP FAILED\n\nCURL: %d\nHTTP: %ld\nOSERR: %ld\nIP: %s\n\n%s\n\nTRACE: cache/curl-trace.log\n\nTriangle = continue",
                 (int)info.curl_code, info.http_status, info.os_errno,
                 info.primary_ip[0] ? info.primary_ip : "-",
                 info.error[0] ? info.error : "(no curl error)");
        ui_message("FULL IMAGE TEST", msg);
        ui_wait_exit();
        return 0;
    }

    /* Get the exact file length before decode for diagnostics. */
    FILE *fp = fopen(path, "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long n = ftell(fp);
        fclose(fp);
        if (n > 0) file_len = (size_t)n;
    }
    snprintf(logbuf, sizeof(logbuf), "PATH=%s\nFILE_BYTES=%lu\nHTTP=%ld\nIP=%s",
             path, (unsigned long)file_len, info.http_status,
             info.primary_ip[0] ? info.primary_ip : "-");
    direct_diag_log("DOWNLOAD_OK", logbuf);

    ui_message("FULL IMAGE TEST", "HTTP SUCCESS\n\nDecoding exact downloaded WebP...\n\nNormal 2.4MP/lossless restrictions are NOT used by this test.");
    ok = image_load_webp_diagnostic_file(path, &pix, &w, &h, &sw, &sh, &lossless, &alpha, &file_len);
    snprintf(logbuf, sizeof(logbuf),
             "FILE_BYTES=%lu\nHEADER_DIMS=%dx%d\nDECODE_DIMS=%dx%d\nLOSSLESS=%d ALPHA=%d\nDECODE_OK=%d",
             (unsigned long)file_len, sw, sh, w, h, lossless, alpha, ok);
    direct_diag_log("DECODE", logbuf);

    if (!ok) {
        ui_message("FULL IMAGE TEST", "HTTP SUCCESS\n\nWEBP DECODE FAILED.\n\nSee errors.log for dimensions, lossless/alpha flags, and curl-trace.log for the transfer.\n\nTriangle = continue");
        ui_wait_exit();
        return 0;
    }

    ui_clear(0xFF000000);
    int dw = w, dh = h;
    if ((long)dw * SCREEN_H > (long)dh * SCREEN_W) {
        dw = SCREEN_W;
        dh = (int)((long)h * dw / w);
    } else if (dh > SCREEN_H) {
        dh = SCREEN_H;
        dw = (int)((long)w * dh / h);
    }
    ui_draw_bitmap(pix, w, h, (SCREEN_W - dw) / 2, (SCREEN_H - dh) / 2, dw, dh);
    font_draw(5, 5, 1, "DIRECT 4218837/1.webp", 0xFFFFFFFF);
    font_draw(5, 263, 1, "TRIANGLE = CONTINUE", 0xFFFFFFFF);
    ui_present();
    direct_diag_log("DISPLAY", "SUCCESS: decoded pixels were submitted to the PSP framebuffer.");
    ui_wait_exit();
    image_free(pix);
    return 1;
}

static const char *test_name(int n) {
    switch (n) {
        case 0: return "HTTP  example.org";
        case 1: return "HTTPS example.org (TLS 1.2+)";
        case 2: return "HTTPS JPEG + decoder";
        case 3: return "nH gallery 336479 metadata";
        case 4: return "nH gallery 336479 page 6";
        case 5: return "READ nH 336479 (all pages)";
        case 6: return "nH latest API + thumbnails";
        case 7: return "nH TLS cert: verify vs bypass";
        case 8: return "DIRECT IMAGE CDN proof";
        default: return "RUN ALL NETWORK TESTS";
    }
}

static void show_http_result(const char *title, const char *url, const HttpInfo *i, int ok) {
    char msg[900];
    snprintf(msg, sizeof(msg),
             "%s\n%s\n\n%s\nCURL: %d\nHTTP: %ld\nOSERR: %ld\nTIME: %.1fs\nIP: %s\nLOCAL: %s\n\nTriangle = back",
             ok ? "PASS" : "FAIL", title, url,
             (int)i->curl_code, i->http_status, i->os_errno, i->total_seconds,
             i->primary_ip[0] ? i->primary_ip : "-",
             i->local_ip[0] ? i->local_ip : "-", i->error[0] ? i->error : "-" );
    ui_message("NETWORK TEST", msg);
}


static int test_url(const char *title, const char *url, const char *path) {
    HttpInfo info;
    int ok = http_get_to_file_ex(url, path, 2u * 1024u * 1024u, 12L, &info);
    show_http_result(title, url, &info, ok);
    ui_wait_exit();
    return ok;
}

static int show_file(const char *title, const char *path) {
    uint32_t *pix = NULL;
    int w = 0, h = 0;
    if (!image_load_fit(path, &pix, &w, &h)) {
        ui_message("IMAGE TEST", "DOWNLOAD SUCCEEDED, BUT IMAGE DECODER FAILED.\n\nTriangle = back");
        ui_wait_exit();
        return 0;
    }
    ui_clear(0xFF000000);
    int dw = w, dh = h;
    if ((long)dw * SCREEN_H > (long)dh * SCREEN_W) {
        dw = SCREEN_W;
        dh = (int)((long)h * dw / w);
    } else if (dh > SCREEN_H) {
        dh = SCREEN_H;
        dw = (int)((long)w * dh / h);
    }
    ui_draw_bitmap(pix, w, h, (SCREEN_W-dw)/2, (SCREEN_H-dh)/2, dw, dh);
    font_draw(5, 5, 1, title, 0xFFFFFFFF);
    font_draw(5, 263, 1, "TRIANGLE = BACK", 0xFFFFFFFF);
    ui_present();
    image_free(pix);
    ui_wait_exit();
    return 1;
}

static void cert_probe_result(char *out, size_t outsz, const char *label, const HttpInfo *i, int ok) {
    snprintf(out, outsz,
             "%s: %s\nIP: %s\nCURL: %d\nHTTP: %ld\n\nSUBJECT:\n%s\n\nISSUER:\n%s\n\nSTART:\n%s\nEXPIRES:\n%s\n\nVERIFY RESULT:\n%s\n\nERROR:\n%s",
             label, ok ? "TLS/HTTP REACHED" : "FAILED",
             i->primary_ip[0] ? i->primary_ip : "-", (int)i->curl_code, i->http_status,
             i->cert_subject[0] ? i->cert_subject : "(not reported)",
             i->cert_issuer[0] ? i->cert_issuer : "(not reported)",
             i->cert_start[0] ? i->cert_start : "(not reported)",
             i->cert_expire[0] ? i->cert_expire : "(not reported)",
             i->cert_verify[0] ? i->cert_verify : "(not reported)",
             i->error[0] ? i->error : "-");
}

static void show_cert_probe(const char *label, const char *url, int verify, const HttpInfo *i, int ok) {
    char msg[1200];
    snprintf(msg, sizeof(msg),
             "%s\n%s\nMODE: %s\nIP: %s\nCURL: %d  HTTP: %ld\n\n"
             "SUBJECT: %s\nISSUER: %s\nSTART: %s\nEXPIRES: %s\n"
             "VERIFY: %s\nERROR: %s\n\n"
             "VERIFY-OFF IS DIAGNOSTIC ONLY.\nTriangle = next",
             label, url, verify ? "VERIFY ON" : "VERIFY OFF",
             i->primary_ip[0] ? i->primary_ip : "-", (int)i->curl_code, i->http_status,
             i->cert_subject[0] ? i->cert_subject : "(none)",
             i->cert_issuer[0] ? i->cert_issuer : "(none)",
             i->cert_start[0] ? i->cert_start : "(none)",
             i->cert_expire[0] ? i->cert_expire : "(none)",
             i->cert_verify[0] ? i->cert_verify : "(none)",
             i->error[0] ? i->error : (ok ? "-" : "curl failed"));
    ui_message("nH TLS CERT", msg);
    ui_wait_exit();
}

static int test_nh_tls_cert(void) {
    HttpInfo v, b, cv, cb;
    int vok = http_tls_probe("https://nhentai.net/", 1, &v);
    int bok = http_tls_probe("https://nhentai.net/", 0, &b);
    int cvok = http_tls_probe("https://i.nhentai.net/", 1, &cv);
    int cbok = http_tls_probe("https://i.nhentai.net/", 0, &cb);

    show_cert_probe("NHENTAI", "https://nhentai.net/", 1, &v, vok);
    show_cert_probe("NHENTAI", "https://nhentai.net/", 0, &b, bok);
    show_cert_probe("IMAGE CDN", "https://i.nhentai.net/", 1, &cv, cvok);
    show_cert_probe("IMAGE CDN", "https://i.nhentai.net/", 0, &cb, cbok);

    FILE *fp = fopen(CACHE_DIR "/tls-probe-summary.txt", "wb");
    if (fp) {
        fprintf(fp, "NHENTAI VERIFY ON\nIP=%s\nSUBJECT=%s\nISSUER=%s\nSTART=%s\nEXPIRES=%s\nVERIFY=%s\nCURL=%d HTTP=%ld ERROR=%s\n\n",
                v.primary_ip, v.cert_subject, v.cert_issuer, v.cert_start, v.cert_expire, v.cert_verify, (int)v.curl_code, v.http_status, v.error);
        fprintf(fp, "NHENTAI VERIFY OFF\nIP=%s\nSUBJECT=%s\nISSUER=%s\nSTART=%s\nEXPIRES=%s\nVERIFY=%s\nCURL=%d HTTP=%ld ERROR=%s\n\n",
                b.primary_ip, b.cert_subject, b.cert_issuer, b.cert_start, b.cert_expire, b.cert_verify, (int)b.curl_code, b.http_status, b.error);
        fprintf(fp, "IMAGE CDN VERIFY ON\nIP=%s\nSUBJECT=%s\nISSUER=%s\nSTART=%s\nEXPIRES=%s\nVERIFY=%s\nCURL=%d HTTP=%ld ERROR=%s\n\n",
                cv.primary_ip, cv.cert_subject, cv.cert_issuer, cv.cert_start, cv.cert_expire, cv.cert_verify, (int)cv.curl_code, cv.http_status, cv.error);
        fprintf(fp, "IMAGE CDN VERIFY OFF\nIP=%s\nSUBJECT=%s\nISSUER=%s\nSTART=%s\nEXPIRES=%s\nVERIFY=%s\nCURL=%d HTTP=%ld ERROR=%s\n",
                cb.primary_ip, cb.cert_subject, cb.cert_issuer, cb.cert_start, cb.cert_expire, cb.cert_verify, (int)cb.curl_code, cb.http_status, cb.error);
        fclose(fp);
    }
    ui_message("nH TLS CERT", "DONE.\n\nRead: ms0:/PSP/GAME/NHPSP/tls-probe-summary.txt\n\nIf VERIFY OFF reaches HTTP and VERIFY ON gives BADCERT_EXPIRED, we have isolated certificate validation as the blocker.\n\nTriangle = back");
    ui_wait_exit();
    return vok && bok && cvok && cbok;
}

static int test_nh_gallery(void) {
    GalleryInfo info;
    ui_message("NH 336479", "GETTING GALLERY METADATA...\n\nThis isolates HTTPS/API from image CDN.");
    if (!nh_fetch_gallery(336479, &info)) {
        char msg[500];
        snprintf(msg, sizeof(msg), "FAILED\n\n%s\n\nTriangle = back", nh_last_error());
        ui_message("NH 336479", msg);
        ui_wait_exit();
        return 0;
    }
    char msg[500];
    snprintf(msg, sizeof(msg), "PASS\n\nGALLERY: 336479\nMEDIA: %d\nPAGES: %d\nPAGE TYPES: %.80s\n\nTriangle = back",
             info.media_id, info.num_pages, info.page_exts);
    ui_message("NH 336479", msg);
    ui_wait_exit();
    return 1;
}

static int test_nh_page6(void) {
    GalleryInfo info;
    ui_message("NH PAGE 6", "GETTING 336479 METADATA...");
    if (!nh_fetch_gallery(336479, &info)) {
        ui_message("NH PAGE 6", nh_last_error());
        ui_wait_exit();
        return 0;
    }
    if (info.num_pages < 6) {
        ui_message("NH PAGE 6", "Gallery has fewer than 6 pages.");
        ui_wait_exit();
        return 0;
    }
    ui_message("NH PAGE 6", "DOWNLOADING PAGE 6...\n\nThis isolates the image CDN from the API.");
    if (!nh_download_page(&info, 5, 6)) {
        char msg[400];
        snprintf(msg, sizeof(msg), "DOWNLOAD FAILED\n\n%s\n\nTriangle = back", nh_last_error());
        ui_message("NH PAGE 6", msg);
        ui_wait_exit();
        return 0;
    }
    const char *ext = info.page_exts[5];
    char path[128];
    snprintf(path, sizeof(path), CACHE_DIR "/page_6.%s", ext);
    return show_file("NH 336479 PAGE 6", path);
}

static int test_latest(void) {
    Gallery g[MAX_GALLERIES];
    ui_message("LATEST API", "GETTING LATEST GALLERIES + THUMBNAILS...");
    int n = nh_fetch_latest(1, g, MAX_GALLERIES);
    if (n <= 0) {
        char msg[450];
        snprintf(msg, sizeof(msg), "FAILED\n\n%s\n\nTriangle = back", nh_last_error());
        ui_message("LATEST API", msg);
        ui_wait_exit();
        return 0;
    }
    ui_home(g, n, 0, 1);
    ui_message("LATEST API", "PASS\n\nLatest galleries and thumbnails were retrieved.\n\nTriangle = back");
    ui_wait_exit();
    return 1;
}

static int test_direct_image(void) {
    /* Do not hard-code a media_id.  Fetch the same gallery metadata used by the
       reader, because nHentai's media_id is the CDN directory and is distinct
       from the gallery id. */
    GalleryInfo info;
    ui_message("DIRECT IMAGE", "GETTING GALLERY 336479 METADATA...\n\nThen downloading page 1 directly from i.nhentai.net.");
    if (!nh_fetch_gallery(336479, &info)) {
        char msg[500];
        snprintf(msg, sizeof(msg), "METADATA FAILED\n\n%s\n\nTriangle = back", nh_last_error());
        ui_message("DIRECT IMAGE", msg);
        ui_wait_exit();
        return 0;
    }

    char path[128];
    const char *ext = info.page_exts[0];
    snprintf(path, sizeof(path), CACHE_DIR "/page_0.%s", ext);
    ui_message("DIRECT IMAGE", "DOWNLOADING PAGE 1...\n\nUses the media_id and page type returned by the API.\nTLS verification remains ON.");
    if (!nh_download_page(&info, 0, 0)) {
        char msg[700];
        snprintf(msg, sizeof(msg), "FAILED\n\nGALLERY ID: 336479\nMEDIA ID: %d\nPAGE TYPE: %c\n\n%s\n\nTRACE: ms0:/PSP/GAME/NHPSP/cache/curl-trace.log\n\nTriangle = back",
                 info.media_id, info.page_exts[0][0] ? info.page_exts[0] : "?", nh_last_error());
        ui_message("DIRECT IMAGE", msg);
        ui_wait_exit();
        return 0;
    }
    return show_file("DIRECT IMAGE", path);
}

static int run_all(void) {
    int pass = 0, total = 0;
    if (test_url("HTTP example.org", "http://example.org/", CACHE_DIR "/test_http.txt")) pass++;
    total++;
    if (test_url("HTTPS example.org", "https://example.org/", CACHE_DIR "/test_https.txt")) pass++;
    total++;
    if (test_url("HTTPS JPEG", "https://httpbin.org/image/jpeg", CACHE_DIR "/test.jpg")) {
        pass++;
        show_file("HTTPS JPEG", CACHE_DIR "/test.jpg");
    }
    total++;
    if (test_nh_gallery()) pass++;
    total++;
    if (test_nh_page6()) pass++;
    total++;
    if (test_latest()) pass++;
    total++;
    char msg[220];
    snprintf(msg, sizeof(msg), "TESTS COMPLETE\n\n%d / %d passed.\n\nCheck ms0:/PSP/GAME/NHPSP/curl-trace.log for the full curl trace.\n\nTriangle = back", pass, total);
    ui_message("DIAGNOSTICS", msg);
    ui_wait_exit();
    return pass == total;
}

int diagnostics_run(void) {
    int selected = 0;
    const int count = 10;
    for (;;) {
        ui_clear(0xFF101216);
        font_draw(10, 8, 2, "NHPSP DIAGNOSTICS", 0xFFFFFFFF);
        font_draw(10, 29, 1, "NETWORK + TLS + IMAGE + NHENTAI", 0xFFAAAAAA);
        for (int i=0; i<count; ++i) {
            int y = 45 + i*21;
            if (i == selected) ui_fill_rect(6, y-2, 468, 20, 0xFF305070);
            char line[120];
            snprintf(line, sizeof(line), "%d  %s", i+1, test_name(i));
            font_draw(12, y, 1, line, 0xFFFFFFFF);
        }
        font_draw(10, 260, 1, "X RUN   TRI NORMAL APP   D-PAD SELECT", 0xFFBBBBBB);
        ui_present();

        int b = ui_poll();
        if (b & PSP_CTRL_TRIANGLE) return 1;
        if (b & PSP_CTRL_UP) { if (selected > 0) selected--; }
        else if (b & PSP_CTRL_DOWN) { if (selected < count-1) selected++; }
        else if (b & PSP_CTRL_CROSS) {
            switch (selected) {
                case 0: test_url("HTTP example.org", "http://example.org/", CACHE_DIR "/test_http.txt"); break;
                case 1: test_url("HTTPS example.org", "https://example.org/", CACHE_DIR "/test_https.txt"); break;
                case 2:
                    if (test_url("HTTPS JPEG", "https://httpbin.org/image/jpeg", CACHE_DIR "/test.jpg"))
                        show_file("HTTPS JPEG", CACHE_DIR "/test.jpg");
                    break;
                case 3: test_nh_gallery(); break;
                case 4: test_nh_page6(); break;
                case 5: {
                    Gallery g = {0};
                    g.id = 336479;
                    reader_run(&g);
                    break;
                }
                case 6: test_latest(); break;
                case 7: test_nh_tls_cert(); break;
                case 8: test_direct_image(); break;
                case 9: run_all(); break;
            }
        }
    }
}
