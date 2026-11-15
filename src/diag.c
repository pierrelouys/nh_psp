/* Timeline diagnostics: <data dir>/diag.log, rewritten each run.
 * One line per event, stamped with ms since app start, so slow loads can be
 * attributed to DNS / connect / TLS / first byte / transfer / decode.
 * Controlled by the Logging setting. Written line-by-line and flushed, so it
 * survives a crash or a hang. */
#include "app.h"
#include <stdarg.h>
#include <time.h>
#include <psppower.h>

static SceInt64 g_t0;
static FILE *g_fp;

unsigned int nh_ms(void) {
    return (unsigned int)((sceKernelGetSystemTimeWide() - g_t0) / 1000);
}

static void vdiag(const char *fmt, va_list ap) {
    if (!settings_logging()) {
        if (g_fp) { fclose(g_fp); g_fp = NULL; }
        return;
    }
    if (!g_fp) g_fp = fopen(nh_path("diag.log"), "ab");
    if (!g_fp) return;
    fprintf(g_fp, "[%8u ms] ", nh_ms());
    vfprintf(g_fp, fmt, ap);
    fputc('\n', g_fp);
    fflush(g_fp);
}

void nh_diag(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vdiag(fmt, ap);
    va_end(ap);
}

void nh_fatal(const char *fmt, ...) {
    va_list ap;
    FILE *fp;
    if (g_fp) { fclose(g_fp); g_fp = NULL; }
    fp = fopen(nh_path("diag.log"), "ab");      /* always, whatever the Logging setting says */
    if (fp) {
        fprintf(fp, "[%8u ms] FATAL: ", nh_ms());
        va_start(ap, fmt);
        vfprintf(fp, fmt, ap);
        va_end(ap);
        fputc('\n', fp);
        fflush(fp);
        fclose(fp);
    }
    for (;;) __builtin_trap();                  /* MIPS `break`: exception / crash screen / PSPLink register dump */
}

void nh_diag_mem(const char *tag) {
    uint32_t free_bytes = 0;
    if (ui_free_memory_get(&free_bytes))
        nh_diag("MEM %s malloc_free=%.2fMiB (sampled)", tag ? tag : "", (double)free_bytes / 1048576.0);
    else
        nh_diag("MEM %s malloc_free=unavailable", tag ? tag : "");
}

void nh_diag_begin(void) {
    g_t0 = sceKernelGetSystemTimeWide();
    if (g_fp) { fclose(g_fp); g_fp = NULL; }
    if (settings_logging()) {            /* new run, new file */
        FILE *fp = fopen(nh_path("diag.log"), "wb");
        if (fp) fclose(fp);
    }
    time_t now = time(NULL);
    struct tm *tmv = gmtime(&now);
    char when[40] = "unknown";
    if (tmv) strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S UTC", tmv);
    nh_diag("=== NHPSP diagnostics. Times are ms since app start. Run started %s ===", when);
    nh_diag("SYS firmware=0x%08X cpu=%dMHz bus=%dMHz", (unsigned)sceKernelDevkitVersion(),
            scePowerGetCpuClockFrequency(), scePowerGetBusClockFrequency());
    nh_diag("CFG force_fallback=%d logging=%d ip[nhentai.net]=%s ip[i.]=%s ip[t.]=%s",
            settings_force_fallback(), settings_logging(), settings_ip(0), settings_ip(1), settings_ip(2));
    nh_diag("CFG http connect_timeout=15s total_timeout=45s (get_to_memory)");
}
