/* The one log file: <data dir>/nhpsp.log, rewritten each run. Its first line is the build date, time and
 * timezone. Everything the app records goes here: the timeline (one line per event, stamped with ms since
 * app start, so slow loads can be attributed to DNS / connect / TLS / first byte / transfer / decode),
 * error blocks, allocation-profile stages, curl traces of failed requests and TLS probe results.
 * Timeline and profile lines obey the Logging setting; error blocks are always written. Written
 * line-by-line and flushed, so it survives a crash or a hang. */
#include "app.h"
#include "memory.h"
#include "build_stamp.h"
#include <stdarg.h>
#include <time.h>
#include <psppower.h>

static SceInt64 g_t0;
static FILE *g_fp;

unsigned int nh_ms(void) {
    return (unsigned int)((sceKernelGetSystemTimeWide() - g_t0) / 1000);
}

/* Shared append handle to the single log. Callers must not fclose() it: finish a write with
 * nh_log_done(). Only the main thread logs (worker threads stay silent). */
FILE *nh_log_open(void) {
    if (!g_fp) g_fp = fopen(nh_path("nhpsp.log"), "ab");
    return g_fp;
}

static void vdiag(const char *fmt, va_list ap) {
    if (!settings_logging()) return;
    if (!nh_log_open()) return;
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
    FILE *fp = nh_log_open();                   /* always, whatever the Logging setting says */
    if (fp) {
        fprintf(fp, "[%8u ms] FATAL: ", nh_ms());
        va_start(ap, fmt);
        vfprintf(fp, fmt, ap);
        va_end(ap);
        fputc('\n', fp);
        fflush(fp);
    }
    for (;;) __builtin_trap();                  /* MIPS `break`: exception / crash screen / PSPLink register dump */
}

void nh_diag_mem(const char *tag) {
    NhMemStatus st;
    if (nh_memory_sample(&st))
        nh_diag("MEM %s malloc_free=%.2fMiB top_block=%.2fMiB in_use=%.2fMiB", tag ? tag : "",
                (double)st.total_available / 1048576.0, (double)st.top_block / 1048576.0, (double)st.in_use / 1048576.0);
    else
        nh_diag("MEM %s malloc_free=unavailable", tag ? tag : "");
}

/* Free memory in the user partition, i.e. what is left outside the malloc heap block (the SDK sizes the
 * heap as max-free minus 512 KB unless told otherwise). Thread stacks are carved from here, so a failing
 * sceKernelCreateThread(0x80020190 = NO_MEMORY) shows up as a small max_block. Logged at worker launch,
 * on a create failure and around the warm-up thread. Syscall-only: no allocation. */
void nh_diag_part(const char *tag) {
    nh_diag("PART %s total_free=%uKiB max_block=%uKiB", tag ? tag : "",
            (unsigned)(sceKernelTotalFreeMemSize() / 1024u), (unsigned)(sceKernelMaxFreeMemSize() / 1024u));
}

void nh_diag_begin(void) {
    g_t0 = sceKernelGetSystemTimeWide();
    if (g_fp) { fclose(g_fp); g_fp = NULL; }
    {                                    /* new run, new file */
        FILE *fp = fopen(nh_path("nhpsp.log"), "wb");
        if (fp) {
            fprintf(fp, "=== NHPSP build %s ===\n", NH_BUILD_STAMP);   /* before any other output */
            fclose(fp);
        }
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
