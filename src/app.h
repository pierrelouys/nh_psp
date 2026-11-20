#pragma once

#include <pspkernel.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspdebug.h>
#include <pspnet.h>
#include <pspnet_inet.h>
#include <pspnet_apctl.h>
#include <pspsdk.h>
#include <sys/select.h>
#include <psputility.h>
#include <psputility_osk.h>
#include <psputility_netparam.h>
#include <pspiofilemgr.h>
#include <curl/curl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include "ui_theme.h"

/* PSP button glyphs use Naga10 where present; octal escapes keep UTF-8 exact. */
#define SYM_CROSS    "\303\227"          /* U+00D7 */
#define SYM_CIRCLE   "\342\227\213"      /* U+25CB */
#define SYM_SQUARE   "\342\226\241"      /* U+25A1 */
#define SYM_TRIANGLE "\342\226\263"      /* U+25B3 */

#define SCREEN_W 480
#define SCREEN_H 272
#define FB_W 512
#define MAX_GALLERIES 4
#define TITLE_MAX 160
#define PATH_MAX_NH 128

typedef struct {
    int id;
    int media_id;
    char title[TITLE_MAX];
    char thumb_path[PATH_MAX_NH];
    char thumb_url[256];
    char thumb_type;
    char thumb_ext[5];
    uint32_t *thumb_pixels;
    int thumb_w, thumb_h;
} Gallery;

typedef struct {
    int num_pages;
    int media_id;
    char title[TITLE_MAX];
    char page_exts[512][5];
    char cover_ext[5];
} GalleryInfo;

/* paths.c: data directory is the folder the app was launched from (from argv[0]). */
void nh_paths_init(const char *argv0);
const char *nh_path(const char *rel);   /* "nhpsp.log" -> full path; 4-slot ring buffer */
void nh_make_dirs(void);

int ui_init(void);
void ui_shutdown(void);
void ui_message(const char *title, const char *message);
/* Live loading info. bytes/total/kbps/secs < 0 mean "unknown". */
typedef struct { const char *activity; long bytes, total; int kbps; long secs; } LoadInfo;
/* Redraws the last ui_message screen with live info: a panel (progress bar,
 * speed, size, time, Wi-Fi signal) when the screen has room, otherwise a
 * scrolling status bar. No-op unless a ui_message screen is showing. */
void ui_loading_tick(const LoadInfo *li);
void ui_loading_note(const char *text);   /* activity text only (e.g. while decoding) */
void http_set_activity(const char *what);   /* shown in the bar while a transfer runs */
int ui_error_choice(const char *message);
/* Network failure menu: 0 back, 1 retry request, 2 reconnect Wi-Fi. */
int ui_network_error_choice(const char *message);
int ui_main_menu(void);
/* page is zero-based; 0 is the first page and hides the page badge. */
void ui_home(const Gallery *g, int count, int selected, int page, const char *title);
/* On-screen keyboard. buf holds the initial text and receives the result. Returns 1 on OK, 0 on cancel. */
int ui_text_input(const char *title, char *buf, size_t cap);
/* Scrollable list; returns the chosen index, or -1 on Triangle. */
int ui_pick_list(const char *title, const char *hint, const char *const *labels, int count);
int ui_pick_list_at(const char *title, const char *hint, const char *const *labels, int count, int start);
int ui_pick_list_adjust(const char *title, const char *hint, const char *const *labels, int count, int start, int *dir);
void ui_wait_buttons_released(void);
int ui_poll(void);
void ui_read_input(uint32_t *pressed, uint32_t *held, int *analog_x, int *analog_y);
void ui_wait_exit(void);
void ui_clear(uint32_t color);
void ui_fill_rect(int x, int y, int w, int h, uint32_t color);
void ui_fill_rect_alpha(int x, int y, int w, int h, uint32_t color);
void ui_draw_bitmap(const uint32_t *pixels, int pw, int ph, int x, int y, int w, int h);
void ui_draw_bitmap_crop(const uint32_t *pixels, int pw, int ph, int sx, int sy, int sw, int sh, int x, int y, int w, int h);
/* Low-cost temporary nearest-sample path used only while the reader is actively panning. */
void ui_draw_bitmap_crop_fast(const uint32_t *pixels, int pw, int ph, int sx, int sy, int sw, int sh, int x, int y, int w, int h);
void ui_draw_bitmap_crop_tate(const uint32_t *pixels, int pw, int ph, int sx, int sy, int sw, int sh, int x, int y, int w, int h, int fast);
void ui_bitmap_scale_cache_invalidate(void);
void ui_present(void);
void font_draw(int x, int y, int scale, const char *s, uint32_t color);
void ui_draw_marquee(int x,int y,int w,int scale,const char *s,uint32_t color);
void ui_connect_status(const char *name,const char *status,int pct,long secs);
void font_draw_box(int x, int y, int w, int scale, const char *s, uint32_t color, int scroll_px);
int font_width(int scale, const char *s);

int image_load_fit(const char *path, uint32_t **pixels, int *w, int *h);
int image_load_memory(const unsigned char *data, size_t len, uint32_t **pixels, int *w, int *h, int max_w, int max_h);
/* Media Engine offload: start decoding on the ME (returns NULL when this is not an ME format, see
 * image_me_wanted(); the caller must not start a second job while one is in flight). `data` must
 * stay valid until image_async_poll() returns non-zero. poll: 0 pending,
 * 1 ok (pixels malloc'd), -1 failed (image_last_error()). */
int me_start(void);   /* Media Engine decode offload; 1 = running (see me_host.h) */
int me_busy(void);    /* a Media Engine job is in flight */
typedef struct ImageAsync ImageAsync;
/* 1 when the Media Engine decodes this image (lossy WebP / baseline JPEG within the pixel limit). Such an
 * image is never decoded on the CPU: the caller waits for the ME. 0 means a format the ME has no decoder
 * for (PNG, progressive JPEG, ...), which the CPU decoders handle. */
/* Header-only source dimensions (JPEG, PNG, WebP). 1 = known. */
int image_source_size(const unsigned char *data, size_t len, int *w, int *h);
/* Same decoder as a full-size load, output at scale_permille/1000 of the source's linear size. */
int image_load_memory_scaled(const unsigned char *data, size_t len, uint32_t **pixels, int *w, int *h,
                             int scale_permille);
int image_me_wanted(const unsigned char *data, size_t len, int max_w, int max_h);
ImageAsync *image_async_begin(const unsigned char *data, size_t len, int max_w, int max_h);
int image_async_poll(ImageAsync *a, uint32_t **pixels, int *w, int *h);
const char *image_detect_type(const unsigned char *data, size_t len);
const char *image_last_error(void);
void image_shutdown(void);
void image_free(uint32_t *pixels);

typedef struct {
    CURLcode curl_code;
    long http_status;
    long os_errno;
    double total_seconds;
    char primary_ip[64];
    char local_ip[64];
    char error[CURL_ERROR_SIZE];
    char cert_subject[192];
    char cert_issuer[192];
    char cert_start[96];
    char cert_expire[96];
    char cert_verify[192];
} HttpInfo;

int http_init(void);
void http_shutdown(void);
void http_drop_connections(void);   /* close kept-alive connections; call before tearing the net stack down */
void http_warmup_start(void);        /* main thread, after http_init(): prime TLS sessions for all three hosts in the background */
void http_warmup_reap(void);                  /* main thread: delete the warm-up thread as soon as it has ended, freeing its stack */
void http_warmup_stop(int abort_transfers);   /* main thread: wait for (or, with abort_transfers, cancel) the warm-up thread */
int http_get_to_file_ex(const char *url, const char *path, size_t max_bytes, long timeout_sec, HttpInfo *info);
int http_get_to_file(const char *url, const char *path, long *status);
/* Largest list/cover thumbnail response accepted. Covers are sometimes served as large PNGs (one was
 * just over 512 KiB); they are decoded by streaming, so the cap only bounds the compressed download. */
#define NH_THUMB_MAX_BYTES (2u * 1024u * 1024u)
int http_get_to_memory(const char *url, unsigned char **data, size_t *len, size_t max_bytes, long *status);
int http_get_to_memory_threaded(const char *url, unsigned char **data, size_t *len,
                                 size_t max_bytes, long *status, int *fallback_worked,
                                 int *curl_code, char *error, size_t error_cap, int slot);
void http_note_fallback_success(void);
void http_prepare_route(const char *url);   /* main thread: settle route for a host before worker threads start */
int http_tls_probe(const char *url, int verify, HttpInfo *info);
double http_last_download_kbps(void);
double http_current_download_kbps(void);
const char *http_last_error(void);

/* ---- Triangle = cancel the current loading screen ---------------------------
 * ui_message() starts every loading screen and calls http_cancel_reset().
 * While a transfer runs, libcurl's progress callback (and the thumbnail wait
 * loop) polls the controller latch; a Triangle press sets the flag and aborts
 * the in-flight request. The flag stays set (so the remaining requests of the
 * same screen, e.g. other thumbnails, fail instantly) until the next screen.
 * net_request_failure_choice() treats a cancel as "Back" without a menu. */
void http_cancel_reset(void);     /* new screen: clear the flag, drop stale presses */
int  http_cancel_poll(void);      /* MAIN THREAD ONLY: reads the pad; 1 = cancelled */
int  http_cancelled(void);        /* flag only, any thread */
int  http_cancel_xferinfo_main(void *cp, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un);
int  http_cancel_xferinfo_flag(void *cp, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un); /* worker-safe */
void net_log_state(const char *why);      /* apctl state / IP / gateway into nhpsp.log */
int  net_full_reset(void);                /* tear down and re-init the whole PSP inet stack */
void route_reset_session(void);           /* forget per-session reachability after a stack reset */
const char *nh_last_error(void);
void nh_log_page_error(const GalleryInfo *info, int page, const char *stage, const char *detail);
void nh_log_page_step(const GalleryInfo *info, int page, const char *stage, const char *detail);

int nh_fetch_latest(int page, Gallery *out, int max);
int nh_fetch_popular(Gallery *out, int max);   /* fixed list, no paging */
#define NH_SEARCH_MAX 32   /* >= results per API page (currently 25) */
/* One API page of search results, metadata only (no thumbnails). Search pages
 * are fixed-size; num_pages/per_page/total come from the response. Returns the
 * count, 0 if empty, -1 on request failure. */
int nh_fetch_search(const char *query, int page, Gallery *out, int max, int *num_pages, int *per_page, int *total);
void nh_load_thumbs(Gallery *g, int count);
int nh_fetch_gallery(int id, GalleryInfo *info);
int nh_download_thumb(const Gallery *g, int slot);
int nh_download_page_memory(const GalleryInfo *info, int page, unsigned char **data, size_t *len);
int nh_download_page_thumb_memory(const GalleryInfo *info, int page, unsigned char **data, size_t *len);
int nh_download_cover_memory(const GalleryInfo *info, unsigned char **data, size_t *len);
void nh_free_galleries(Gallery *g, int count);

/* net.c */
#define NET_MAX_PROFILES 100
#define NET_NAME_MAX 64
typedef struct { int id; char name[NET_NAME_MAX]; } NetProfile;
int net_start(void);                                   /* load modules + init stack */
int net_list_profiles(NetProfile *out, int max);       /* saved connections, 1-based ids */
int net_connect_profile(int id);
int net_reconnect_last_profile(void);                       /* 1 on success */
/* Request failure menu: returns 1 to retry (after reconnect if selected), 0 to go back. */
int net_request_failure_choice(const char *message);
extern void (*net_progress_cb)(int state, long secs);  /* called ~10x/s while connecting */
void net_stop(void);
int net_signal_percent(void);                          /* 0-100, or -1 if unknown; cached ~1 s */
const char *net_last_error(void);
extern volatile int g_running;                         /* main.c: cleared by the HOME exit callback */
/* main.c: clean shutdown + sceKernelExitGame(), run on the main thread. Every input poll calls this
 * when g_running is clear (HOME > Exit Game); the exit callback forces the exit itself if the main
 * thread is stuck somewhere that does not poll input (a decode, a download). */
void nh_exit_app(void) __attribute__((noreturn));
#define NH_EXIT_IF_REQUESTED() do { if (!g_running) nh_exit_app(); } while (0)

/* favorites.c: local list of gallery ids (favorites.txt next to the app). */
int fav_has(int id);
int fav_count(void);
int fav_get(int index);
int fav_toggle(int id);   /* returns 1 if now a favorite */
int nh_fetch_favorite(int id, Gallery *out);   /* metadata + thumbnail; 1 on success */

/* settings.c: settings.txt next to the app. */
int settings_force_fallback(void);
int settings_logging(void);
int settings_show_free_memory(void);
int settings_tate_mode(void);
int settings_load_thumbnails(void);
int settings_search_input(void);
int settings_reader_scroll_speed(void);
void settings_set_force_fallback(int on);
void settings_set_logging(int on);
void settings_set_show_free_memory(int on);
void settings_set_tate_mode(int on);
void settings_set_load_thumbnails(int on);
void settings_set_search_input(int mode);
void settings_set_reader_scroll_speed(int speed);
const char *settings_host(int i);          /* i: 0 nhentai.net, 1 i., 2 t. */
const char *settings_ip(int i);
const char *settings_default_ip(int i);
int settings_valid_ip(const char *s);
int settings_set_ip(int i, const char *ip);
void settings_reset_ips(void);
FILE *nh_log_open(void);                    /* the single log (nhpsp.log), shared handle: never fclose() it */
#define nh_log_done(fp) ((void)fflush(fp))  /* ... end a write with this instead */
int fav_toggle_confirm(int id);

/* diag.c: timeline log (nhpsp.log). nh_ms() is ms since app start. */
unsigned int nh_ms(void);
void nh_diag(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Unrecoverable error: written to nhpsp.log (even with Logging off), then the app is crashed with a
 * break exception so it cannot go unnoticed. Every Media Engine failure ends here; there is no fallback. */
void nh_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void nh_diag_mem(const char *tag);
void nh_diag_part(const char *tag);   /* user-partition free memory (outside the malloc heap): thread stacks and sceNet come from here */
void nh_diag_begin(void);   /* asks before removing; returns 1 if now a favorite */

int reader_run(const Gallery *g);

/* search_history.c */
#define SEARCH_HISTORY_MAX 12
int search_history_count(void);
const char *search_history_get(int index);
void search_history_add(const char *query);
void search_history_clear(void);
int diagnostics_run(void);

extern const unsigned char nh_ca_bundle[];     /* full Mozilla bundle, fallback only */
extern const unsigned int nh_ca_bundle_len;
extern const unsigned char nh_ca_core[];       /* small core store, loaded on every connection */
extern const unsigned int nh_ca_core_len;

/* route.c: resilient IP / CA-store selection (docs/NETWORK-RESILIENCE.md). */
#define ROUTE_MAX_TRIED 8
typedef struct {
    char ip[16];          /* pinned IP to connect to; after a system-DNS success, the IP that worked */
    int  system_dns;      /* 1: let the PSP resolver choose (no CURLOPT_RESOLVE) */
    int  full_trust;      /* 1: verify against the full CA bundle instead of the core store */
} Route;
typedef struct {
    int h, stage, k, main_thread, ntried;
    char tried[ROUTE_MAX_TRIED][16];
} RouteIter;
void route_init(void);
void route_flush(void);                        /* main thread only */
void route_prepare(int h);                     /* main thread only */
int  route_host_index(const char *url);        /* 0 nhentai.net, 1 i., 2 t., -1 other */
void route_iter_begin(RouteIter *it, int h, int main_thread);
int  route_iter_next(RouteIter *it, Route *out);
void route_report(int h, const Route *r, int ok);
const char *route_ca_path(int full);
const char *route_peek_ip(int h);
