/* Persistent most-recently-used search queries. */
#include "app.h"

#define SEARCH_QUERY_MAX 96
#define SEARCH_HISTORY_FILE "search_history.txt"
static char g_history[SEARCH_HISTORY_MAX][SEARCH_QUERY_MAX];
static int g_count, g_loaded;

static void clean_query(char *out, size_t cap, const char *query) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)(query ? query : "");
    if (!cap) return;
    while (*p && n + 1 < cap) {
        unsigned char c = *p++;
        if (c == '\r' || c == '\n') break;
        if (c == '\t') c = ' ';
        if (c < 0x20) continue;
        out[n++] = (char)c;
    }
    while (n && out[n - 1] == ' ') --n;
    out[n] = 0;
}

static int history_find(const char *query) {
    int i;
    for (i = 0; i < g_count; ++i)
        if (!strcmp(g_history[i], query)) return i;
    return -1;
}

static void history_save(void) {
    FILE *fp;
    int i;
    nh_make_dirs();
    fp = fopen(nh_path(SEARCH_HISTORY_FILE), "wb");
    if (!fp) return;
    for (i = 0; i < g_count; ++i) {
        if (g_history[i][0]) fprintf(fp, "%s\n", g_history[i]);
    }
    fflush(fp);
    fclose(fp);
}

static void history_load(void) {
    FILE *fp;
    char line[SEARCH_QUERY_MAX * 2];
    if (g_loaded) return;
    g_loaded = 1;
    g_count = 0;
    fp = fopen(nh_path(SEARCH_HISTORY_FILE), "rb");
    if (!fp) return;
    while (g_count < SEARCH_HISTORY_MAX && fgets(line, sizeof(line), fp)) {
        char query[SEARCH_QUERY_MAX];
        size_t n = strlen(line);
        /* Drain overlong/corrupt lines so their tail is not treated as a query. */
        if (n && line[n - 1] != '\n' && !feof(fp)) {
            int ch;
            while ((ch = fgetc(fp)) != '\n' && ch != EOF) { }
        }
        clean_query(query, sizeof(query), line);
        if (query[0] && history_find(query) < 0)
            snprintf(g_history[g_count++], SEARCH_QUERY_MAX, "%s", query);
    }
    fclose(fp);
}

int search_history_count(void) {
    history_load();
    return g_count;
}

const char *search_history_get(int index) {
    history_load();
    return (index >= 0 && index < g_count) ? g_history[index] : "";
}

void search_history_add(const char *query) {
    char clean[SEARCH_QUERY_MAX];
    int found;
    clean_query(clean, sizeof(clean), query);
    if (!clean[0]) return;
    history_load();
    found = history_find(clean);
    if (found >= 0) {
        memmove(&g_history[found], &g_history[found + 1],
                (size_t)(g_count - found - 1) * sizeof(g_history[0]));
        --g_count;
    }
    if (g_count >= SEARCH_HISTORY_MAX) --g_count;
    if (g_count > 0)
        memmove(&g_history[1], &g_history[0], (size_t)g_count * sizeof(g_history[0]));
    snprintf(g_history[0], SEARCH_QUERY_MAX, "%s", clean);
    ++g_count;
    history_save();
}

void search_history_clear(void) {
    history_load();
    memset(g_history, 0, sizeof(g_history));
    g_count = 0;
    history_save();
}
