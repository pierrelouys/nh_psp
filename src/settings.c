/* User settings, stored as key=value lines in <data dir>/settings.txt. */
#include "app.h"

static const char *HOST[3] = {"nhentai.net", "i.nhentai.net", "t.nhentai.net"};
static const char *DEF[3]  = {"104.26.5.188", "213.152.165.54", "213.152.165.53"};

static struct { int force, logging, show_free_memory, tate_mode; int load_thumbnails, search_input, reader_scroll_speed; char ip[3][16]; } S;
static int g_loaded;

static void defaults(void) {
    S.force = 0; S.logging = 1; S.show_free_memory = 1; S.tate_mode = 0;
    S.load_thumbnails = 1; S.search_input = 0; S.reader_scroll_speed = 5;
    for (int i = 0; i < 3; i++) snprintf(S.ip[i], sizeof(S.ip[i]), "%s", DEF[i]);
}
int settings_valid_ip(const char *s) {
    int parts = 0, val = 0, digits = 0;
    if (!s || !*s) return 0;
    for (;; s++) {
        if (*s >= '0' && *s <= '9') { val = val * 10 + (*s - '0'); if (++digits > 3 || val > 255) return 0; }
        else if (*s == '.' || *s == 0) {
            if (!digits) return 0;
            parts++; val = 0; digits = 0;
            if (!*s) break;
        } else return 0;
    }
    return parts == 4;
}
static void save(void) {
    FILE *fp;
    nh_make_dirs();
    fp = fopen(nh_path("settings.txt"), "wb");
    if (!fp) return;
    fprintf(fp, "settings_version=1\nforce_fallback=%d\nlogging=%d\nshow_free_memory=%d\ntate_mode=%d\nload_thumbnails=%d\nsearch_input=%d\nreader_scroll_speed=%d\n", S.force, S.logging, S.show_free_memory, S.tate_mode, S.load_thumbnails, S.search_input, S.reader_scroll_speed);
    for (int i = 0; i < 3; i++) fprintf(fp, "ip%d=%s\n", i, S.ip[i]);
    fclose(fp);
}
static void load(void) {
    if (g_loaded) return;
    g_loaded = 1;
    defaults();
    FILE *fp = fopen(nh_path("settings.txt"), "rb");
    if (!fp) return;
    char line[64];
    int settings_version = 0;
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "settings_version")) settings_version = atoi(v);
        else if (!strcmp(k, "force_fallback")) S.force = atoi(v) != 0;
        else if (!strcmp(k, "logging")) S.logging = atoi(v) != 0;
        else if (!strcmp(k, "show_free_memory")) S.show_free_memory = atoi(v) != 0;
        else if (!strcmp(k, "tate_mode")) S.tate_mode = atoi(v) != 0;
        else if (!strcmp(k, "load_thumbnails")) S.load_thumbnails = atoi(v) != 0;
        else if (!strcmp(k, "search_input")) { int n=atoi(v); S.search_input = (n==1) ? 1 : 0; }   /* 1 = Sony OSK; anything else = Danzeff */
        else if (!strcmp(k, "reader_scroll_speed")) { int n=atoi(v); if(n>=1&&n<=10) S.reader_scroll_speed=n; }
        else if (k[0] == 'i' && k[1] == 'p' && k[2] >= '0' && k[2] <= '2' && !k[3] && settings_valid_ip(v))
            snprintf(S.ip[k[2] - '0'], sizeof(S.ip[0]), "%s", v);
    }
    fclose(fp);
    /* Prior releases persisted the old OFF-by-default thumbnail value. Bump
     * those existing installs to the new ON default once; later user choices
     * are retained because save() writes settings_version=1. */
    if (settings_version < 1) {
        S.load_thumbnails = 1;
        save();
    }
}

int settings_force_fallback(void) { load(); return S.force; }
int settings_logging(void) { load(); return S.logging; }
int settings_show_free_memory(void) { load(); return S.show_free_memory; }
int settings_tate_mode(void) { load(); return S.tate_mode; }
int settings_load_thumbnails(void) { load(); return S.load_thumbnails; }
int settings_search_input(void) { load(); return S.search_input; }
int settings_reader_scroll_speed(void) { load(); return S.reader_scroll_speed; }
void settings_set_force_fallback(int on) { load(); S.force = on != 0; save(); }
void settings_set_logging(int on) { load(); S.logging = on != 0; save(); }
void settings_set_show_free_memory(int on) { load(); S.show_free_memory = on != 0; save(); }
void settings_set_tate_mode(int on) { load(); S.tate_mode = on != 0; save(); }
void settings_set_load_thumbnails(int on) { load(); S.load_thumbnails = on != 0; save(); }
void settings_set_search_input(int mode) { load(); if(mode==0||mode==1){S.search_input=mode;save();} }
void settings_set_reader_scroll_speed(int speed) { load(); if(speed<1)speed=1;
if(speed>10)speed=10;S.reader_scroll_speed=speed;save(); }
const char *settings_host(int i) { return HOST[i]; }
const char *settings_ip(int i) { load(); return S.ip[i]; }
const char *settings_default_ip(int i) { return DEF[i]; }
int settings_set_ip(int i, const char *ip) {
    load();
    if (i < 0 || i > 2 || !settings_valid_ip(ip)) return 0;
    snprintf(S.ip[i], sizeof(S.ip[i]), "%s", ip);
    save();
    return 1;
}
void settings_reset_ips(void) {
    load();
    for (int i = 0; i < 3; i++) snprintf(S.ip[i], sizeof(S.ip[i]), "%s", DEF[i]);
    save();
}

/* Keep the dedicated error log available even when optional diagnostics are off. */
FILE *nh_log_fopen(const char *rel, const char *mode) {
    if (!rel) return NULL;
    if (strcmp(rel, "errors.log") != 0 && !settings_logging()) return NULL;
    return fopen(nh_path(rel), mode);
}
