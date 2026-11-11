/* Runtime data directory.
 *
 * The data directory is the folder the app was launched from, taken from
 * argv[0]. That covers every case without a hardcoded device name:
 *   - XMB launch:  "ms0:/PSP/GAME/<folder>/EBOOT.PBP"  (or ef0: on a PSP Go)
 *   - PSPLink:     "host0:/nhpsp-psplink.prx"           (data lands on the PC)
 * If argv[0] is missing or has no device prefix we fall back to "." and let
 * the PSP's current directory resolve it. */
#include <string.h>
#include <stdio.h>
#include "app.h"

static char g_dir[192] = ".";

void nh_paths_init(const char *argv0) {
    if (!argv0) return;
    const char *colon = strchr(argv0, ':');
    if (!colon) return;                       /* no "dev:" prefix, keep "." */
    const char *slash = strrchr(argv0, '/');
    /* Directory of the module, or just "dev:" if it sits at the device root. */
    size_t n = (slash && slash > colon) ? (size_t)(slash - argv0)
                                        : (size_t)(colon - argv0 + 1);
    if (n >= sizeof(g_dir)) return;
    memcpy(g_dir, argv0, n);
    g_dir[n] = 0;
}

const char *nh_path(const char *rel) {
    static char ring[4][256];
    static unsigned next;
    char *b = ring[next++ & 3];
    snprintf(b, sizeof(ring[0]), "%s/%s", g_dir, rel);
    return b;
}

void nh_make_dirs(void) {
    /* The app folder already exists (we were launched from it). */
    sceIoMkdir(nh_path("cache"), 0777);
}
