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
#include <pspiofilemgr.h>
#include <curl/curl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>

#define SCREEN_W 480
#define SCREEN_H 272
#define FB_W 512
#define MAX_GALLERIES 4
#define TITLE_MAX 160
#define PATH_MAX_NH 128
#define CACHE_DIR "ms0:/PSP/GAME/NHPSP/cache"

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

int ui_init(void);
void ui_shutdown(void);
void ui_message(const char *title, const char *message);
int ui_error_choice(const char *message);
int ui_main_menu(void);
void ui_home(const Gallery *g, int count, int selected, int page, const char *title);
int ui_gallery_number(int initial);
void ui_wait_buttons_released(void);
int ui_poll(void);
void ui_read_input(uint32_t *pressed, uint32_t *held, int *analog_x, int *analog_y);
void ui_wait_exit(void);
void ui_clear(uint32_t color);
void ui_fill_rect(int x, int y, int w, int h, uint32_t color);
void ui_draw_bitmap(const uint32_t *pixels, int pw, int ph, int x, int y, int w, int h);
void ui_draw_bitmap_crop(const uint32_t *pixels, int pw, int ph, int sx, int sy, int sw, int sh, int x, int y, int w, int h);
void ui_present(void);
void font_draw(int x, int y, int scale, const char *s, uint32_t color);
void font_draw_box(int x, int y, int w, int scale, const char *s, uint32_t color, int scroll_px);
int font_width(int scale, const char *s);

int image_load_fit(const char *path, uint32_t **pixels, int *w, int *h);
int image_load_memory(const unsigned char *data, size_t len, uint32_t **pixels, int *w, int *h, int max_w, int max_h);
const char *image_detect_type(const unsigned char *data, size_t len);
const char *image_last_error(void);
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
int http_get_to_file_ex(const char *url, const char *path, size_t max_bytes, long timeout_sec, HttpInfo *info);
int http_get_to_file(const char *url, const char *path, long *status);
int http_get_to_memory(const char *url, unsigned char **data, size_t *len, size_t max_bytes, long *status);
int http_tls_probe(const char *url, int verify, HttpInfo *info);
double http_last_download_kbps(void);
double http_current_download_kbps(void);
const char *http_last_error(void);
const char *nh_last_error(void);
void nh_log_page_error(const GalleryInfo *info, int page, const char *stage, const char *detail);
void nh_log_page_step(const GalleryInfo *info, int page, const char *stage, const char *detail);

int nh_fetch_latest(int page, Gallery *out, int max);
int nh_fetch_popular(int page, Gallery *out, int max);
int nh_fetch_gallery(int id, GalleryInfo *info);
int nh_download_thumb(const Gallery *g, int slot);
int nh_download_page_memory(const GalleryInfo *info, int page, unsigned char **data, size_t *len);
int nh_download_page_thumb_memory(const GalleryInfo *info, int page, unsigned char **data, size_t *len);
int nh_download_cover_memory(const GalleryInfo *info, unsigned char **data, size_t *len);
void nh_free_galleries(Gallery *g, int count);

int reader_run(const Gallery *g);
int diagnostics_run(void);

extern const unsigned char nh_ca_bundle[];
extern const size_t nh_ca_bundle_len;
